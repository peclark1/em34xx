// SPDX-License-Identifier: GPL-3.0-or-later
#include "tn3270/client.hpp"

#include "telnet/telnet.hpp"
#include "util/log.hpp"
#include "util/strings.hpp"

#include <chrono>
#include <exception>

namespace em34xx {
namespace tn3270 {

namespace {

telnet::TelnetSettings settings_for(const TelnetConfig& cfg) {
    telnet::TelnetSettings settings;
    settings.terminal_type = cfg.terminal_type.empty() ? Client::kDefaultTerminalType : cfg.terminal_type;
    // TN3270E when the server offers it, asking for the configured device
    // name as the LU (the same setting as a TN5250 session's DEVNAME).
    settings.tn3270e = true;
    settings.device_name = cfg.device_name;
    return settings;
}

telnet::Connection::Options session_options() {
    telnet::Connection::Options o;
    o.log_category = "tn3270";
    return o;
}

} // namespace

Client::Client(TelnetConfig cfg, TransportFactory factory, int alt_rows, int alt_cols)
    : conn_(cfg, settings_for(cfg), session_options(), std::move(factory)), engine_(alt_rows, alt_cols) {
    telnet::Connection::Hooks hooks;
    hooks.on_transparent = [this](const telnet::TelnetCodec& codec) { return transparent(codec); };
    hooks.on_record = [this](std::vector<uint8_t>& rec) { return record(rec); };
    conn_.set_hooks(std::move(hooks));
}

Client::~Client() { stop(); }

bool Client::start(std::string& error) {
    const TelnetConfig& cfg = conn_.config();
    if (!cfg.configured()) {
        error = "tn3270 host is not configured";
        return false;
    }
    error = cfg.validate();
    if (!error.empty()) return false;
    tn3270e_ = false;
    {
        std::lock_guard<std::mutex> g(mu_);
        lu_.clear();
    }
    return conn_.start(error);
}

std::string Client::lu_name() const {
    std::lock_guard<std::mutex> g(mu_);
    return lu_;
}

bool Client::transparent(const telnet::TelnetCodec& codec) {
    tn3270e_ = codec.tn3270e_active();
    {
        std::lock_guard<std::mutex> g(mu_);
        lu_ = codec.tn3270e_lu();
    }
    if (tn3270e_)
        conn_.log("TN3270E mode, device type " + codec.tn3270e_device_type() +
                  (codec.tn3270e_lu().empty() ? std::string() : ", LU " + codec.tn3270e_lu()));
    else
        conn_.log("3270 mode (BINARY + EOR both ways, terminal type sent)");
    return true;
}

bool Client::record(std::vector<uint8_t>& rec) {
    if (tn3270e_) {
        // Strip the TN3270E header; 3270-DATA and SSCP-LU-DATA (a USS
        // screen before a BIND) carry a 3270 data stream.
        if (rec.size() < 5) return false;
        const uint8_t type = rec[0];
        if (type != 0 && type != 7) {
            conn_.log(format("recv TN3270E data type %02X, %zu bytes (ignored)", type, rec.size()));
            return false;
        }
        rec.erase(rec.begin(), rec.begin() + 5);
    }
    conn_.log(format("recv record, %zu bytes, command %02X", rec.size(), rec.empty() ? 0 : rec[0]));
    return true;
}

bool Client::queue_outbound(const std::vector<uint8_t>& record) {
    conn_.log(format("send record, %zu bytes, AID %02X", record.size(), record.empty() ? 0 : record[0]));
    if (tn3270e_) {
        // TN3270E header: 3270-DATA, no request or response flags, sequence
        // number 0 (no RESPONSES function) [RFC 2355 section 8].
        std::vector<uint8_t> r = {0, 0, 0, 0, 0};
        r.insert(r.end(), record.begin(), record.end());
        return conn_.send_record(r);
    }
    return conn_.send_record(record);
}

void Client::send_command(uint8_t command, const char* what) {
    if (conn_.state() != ConnState::Ready) return;
    conn_.log(format("send %s (IAC %u)", what, unsigned(command)));
    conn_.send_command(command);
}

void Client::pump() {
    std::vector<std::vector<uint8_t>> out;
    for (const auto& rec : conn_.take_records()) engine_.process(rec, out);
    for (const auto& r : out) queue_outbound(r);
}

bool Client::aid(uint8_t a) {
    std::vector<std::vector<uint8_t>> out;
    engine_.aid(a, out);
    // One operator AID produces one read-modified record.
    return !out.empty() && queue_outbound(out.front());
}

} // namespace tn3270
} // namespace em34xx
