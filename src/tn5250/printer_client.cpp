// SPDX-License-Identifier: GPL-3.0-or-later
#include "tn5250/printer_client.hpp"

#include "ebcdic/codepage.hpp"
#include "tn5250/record.hpp"
#include "util/log.hpp"
#include "util/strings.hpp"

#include <chrono>
#include <exception>

namespace em34xx {
namespace tn5250 {

namespace {

// RFC 4777 section 11: a record's data flow word (bytes 4-5, bit 0 the
// most significant), the pass-through header's flags and operation codes.
constexpr uint16_t kFlowStartupConfirm = 0x8000;
constexpr uint16_t kFlowPrinter = 0x0100;
constexpr uint8_t kFlagFirstOfChain = 0x10;
constexpr uint8_t kFlagLastOfChain = 0x08;
constexpr uint8_t kOpPrint = 0x01;
constexpr uint8_t kOpClearBuffers = 0x02;

std::string ebcdic_text(const std::vector<uint8_t>& b, size_t from, size_t n) {
    const ebcdic::CodePage* cp = ebcdic::CodePage::find("37");
    std::string s;
    for (size_t i = from; i < from + n && i < b.size(); ++i) {
        const char32_t c = cp->to_unicode(b[i]);
        s += (c >= 0x20 && c < 0x7F) ? char(c) : ' ';
    }
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s;
}

// Startup response codes (RFC 4777 section 10.4): I9xx started.
bool startup_ok(const std::string& code) { return code.size() == 4 && code[0] == 'I'; }

} // namespace

telnet::TelnetSettings printer_telnet_settings(const TelnetConfig& cfg) {
    telnet::TelnetSettings s;
    s.terminal_type = "IBM-3812-1";
    auto env = cfg.env;
    auto add = [&](const std::string& name, const std::string& fallback) {
        auto it = env.find(name);
        const std::string v = it == env.end() ? fallback : it->second;
        if (it != env.end()) env.erase(it);
        if (!v.empty()) s.environment.push_back(telnet::EnvVariable{name, std::vector<uint8_t>(v.begin(), v.end()), true});
    };
    add("DEVNAME", object_name(cfg.device_name));
    add("IBMMSGQNAME", "QSYSOPR");
    add("IBMMSGQLIB", "*LIBL");
    add("IBMTRANSFORM", "0");
    add("IBMFONT", "11");
    // Autocut: the printer on the terminal's port is a LaserJet with a paper
    // tray. With C (continuous) OS/400 sends Set Print Setup "tractor feed",
    // and a 3477 emulating a 5219 stops on that (manual and tractor feed both
    // stop it; automatic cut sheet does not) [observed].
    add("IBMFORMFEED", "A");
    for (const auto& e : env)
        s.environment.push_back(telnet::EnvVariable{e.first, std::vector<uint8_t>(e.second.begin(), e.second.end()), true});
    // An object name given in cfg.env goes in upper case too (RFC 2877 section 4).
    for (auto& v : s.environment)
        if (v.name == "IBMMSGQNAME" || v.name == "IBMMSGQLIB") {
            const std::string up = object_name(std::string(v.value.begin(), v.value.end()));
            v.value.assign(up.begin(), up.end());
        }
    return s;
}

namespace {

telnet::Connection::Options printer_options() {
    telnet::Connection::Options o;
    o.log_category = "tn5250";
    o.log_prefix = "printer session: ";
    o.keep_log = false;
    o.overflow_error = "the host sent print data without waiting for Print Complete";
    return o;
}

// The SCS of a print record that record() let through.
PrintRecord print_record(const std::vector<uint8_t>& raw) {
    const size_t ll = raw[6];
    const uint8_t flags = raw[7];
    PrintRecord rec;
    rec.scs.assign(raw.begin() + long(6 + ll), raw.end());
    rec.first_of_chain = (flags & kFlagFirstOfChain) != 0;
    rec.last_of_chain = (flags & kFlagLastOfChain) != 0;
    return rec;
}

} // namespace

PrinterClient::PrinterClient(TelnetConfig cfg, TransportFactory factory)
    : conn_(cfg, printer_telnet_settings(cfg), printer_options(), std::move(factory)) {
    telnet::Connection::Hooks hooks;
    // Ready is the host's to say, in its startup response.
    hooks.on_transparent = [](const telnet::TelnetCodec&) { return false; };
    hooks.on_record = [this](std::vector<uint8_t>& raw) { return record(raw); };
    conn_.set_hooks(std::move(hooks));
}

PrinterClient::~PrinterClient() { stop(); }

bool PrinterClient::start(std::string& error) {
    const TelnetConfig& cfg = conn_.config();
    error = cfg.validate();
    if (error.empty()) error = environment_error(printer_telnet_settings(cfg));
    if (!error.empty()) return false;
    return conn_.start(error);
}

std::string PrinterClient::device() const {
    std::lock_guard<std::mutex> g(mu_);
    return device_;
}

void PrinterClient::pump() {
    for (const auto& raw : conn_.take_records()) ready_.push_back(print_record(raw));
}

bool PrinterClient::take(PrintRecord& out) {
    if (outstanding_ || ready_.empty()) return false;
    out = std::move(ready_.front());
    ready_.pop_front();
    outstanding_ = true;
    return true;
}

void PrinterClient::complete() {
    if (!outstanding_) return;
    outstanding_ = false;
    send_print_complete();
}

// Print Complete with the error indicator (flags byte 7 bit 0, 80) and the
// printer negative response as diagnostic information. Invalid SCS command
// and parameter are 1005 0228 and 1005 0229, as the 5494 Functions Reference
// lists them [doc FR 13, table 13-26]; RFC 4777 section 11 gives 0811 0228
// and 0811 0229 instead, which OS/400 V5R2 does not know: it reports a
// hardware failure (CPA5201) and ends the writer, where for 1005 0229 it
// holds the file as invalid print data (CPF3475) and prints the next
// [observed, docs/printing.md]. Cancel is 0811 0200, or 0811 0201 when the
// printer was in an error state [doc FR 13; RFC 4777 lists only 0200]; OS/400 holds the
// file (CPF3377) [observed].
void PrinterClient::reject(PrintError why) {
    if (!outstanding_) return;
    outstanding_ = false;
    uint8_t category = 0x10, modifier = 0x05, code = 0x28;
    switch (why) {
    case PrintError::InvalidCommand: code = 0x28; break;
    case PrintError::InvalidParameter: code = 0x29; break;
    case PrintError::Cancel: category = 0x08, modifier = 0x11, code = 0x00; break;
    case PrintError::CancelInError: category = 0x08, modifier = 0x11, code = 0x01; break;
    }
    LOG_INFO("tn5250", "printer session: print record rejected (sense %02X%02X02%02X)", category, modifier, code);
    conn_.send_record({0x00, 0x0E, 0x12, 0xA0, 0x01, 0x02, 0x08, 0x80, 0x00, kOpPrint, category, modifier, 0x02, code});
}

// An unsolicited printer record: Intervention Required (flags byte 7 bit 1,
// 40) with C9 00 03 02 xx, or Printer now ready (bit 2, 20) with C9 00 00 00
// 02 (RFC 4777 section 11; the 5494's SIGNAL 000302xx and 00000002 [doc FR
// 13, table 13-22]). Sent on its own, not answering a print record: SIGNAL
// travels outside the normal flow [doc FR 13]. OS/400 V5R2 answers end of
// forms with CPI4020 and holds back nothing; it sends the printer data on,
// which the controller buffers until the printer is ready [observed].
void PrinterClient::intervention(uint8_t code) {
    if (code) {
        LOG_INFO("tn5250", "printer session: intervention required (C9000302%02X)", code);
        conn_.send_record({0x00, 0x0F, 0x12, 0xA0, 0x01, 0x02, 0x09, 0x40, 0x00, kOpPrint, 0xC9, 0x00, 0x03, 0x02, code});
    } else {
        LOG_INFO("tn5250", "printer session: printer ready again");
        conn_.send_record({0x00, 0x0F, 0x12, 0xA0, 0x01, 0x02, 0x09, 0x20, 0x00, kOpPrint, 0xC9, 0x00, 0x00, 0x00, 0x02});
    }
}

// Print Complete, good response: 000A 12A0 0102 04 00 00 01 (RFC 4777
// section 11.2; flow 0102 = printer record, client to server).
void PrinterClient::send_print_complete() {
    conn_.send_record({0x00, 0x0A, 0x12, 0xA0, 0x01, 0x02, 0x04, 0x00, 0x00, kOpPrint});
}

// On the I/O thread: the startup response and Clear Buffers are dealt with
// here; a print record is queued for the owner (true).
bool PrinterClient::record(const std::vector<uint8_t>& raw) {
    if (raw.size() < 10 || raw[2] != 0x12 || raw[3] != 0xA0) {
        LOG_WARN("tn5250", "printer session: malformed record of %zu bytes ignored", raw.size());
        return false;
    }
    const uint16_t flow = uint16_t((raw[4] << 8) | raw[5]);
    if ((flow & kFlowStartupConfirm) || !(flow & kFlowPrinter)) {
        // Startup response (RFC 4777 section 10): code at 16, system at 20,
        // device at 28.
        const std::string code = ebcdic_text(raw, 16, 4);
        const std::string system = ebcdic_text(raw, 20, 8);
        const std::string dev = ebcdic_text(raw, 28, 10);
        {
            std::lock_guard<std::mutex> g(mu_);
            device_ = dev;
        }
        if (!startup_ok(code)) {
            conn_.fail(format("the host refused the printer session: %s (device %s)", code.c_str(),
                              dev.empty() ? "?" : dev.c_str()));
            return false;
        }
        LOG_INFO("tn5250", "printer session %s on %s started (%s)", dev.c_str(), system.c_str(), code.c_str());
        conn_.set_ready();
        return false;
    }
    const size_t ll = raw[6];
    const uint8_t op = raw[9];
    if (ll < 4 || 6 + ll > raw.size()) {
        LOG_WARN("tn5250", "printer session: print record header length %zu is invalid", ll);
        return false;
    }
    if (op == kOpClearBuffers) {
        // The host discards what it sent; what has reached the printer is
        // printed (hypothesis: the printer cannot take data back).
        conn_.clear_records();
        conn_.send_record({0x00, 0x0A, 0x12, 0xA0, 0x01, 0x02, 0x04, 0x00, 0x00, kOpClearBuffers});
        return false;
    }
    if (op != kOpPrint) {
        LOG_WARN("tn5250", "printer session: operation %02X ignored", op);
        return false;
    }
    LOG_DEBUG("tn5250", "printer session: print record, flags %02X, %zu bytes of SCS", raw[7], raw.size() - 6 - ll);
    return true;
}

} // namespace tn5250
} // namespace em34xx
