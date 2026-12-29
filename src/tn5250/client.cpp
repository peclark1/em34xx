// SPDX-License-Identifier: GPL-3.0-or-later
#include "tn5250/client.hpp"

#include "ebcdic/codepage.hpp"
#include "tn5250/record.hpp"
#include "util/log.hpp"
#include "util/strings.hpp"

#include <chrono>
#include <exception>

namespace em34xx {
namespace tn5250 {

namespace {
// The caller normally resolves the type per station (station_terminal_type);
// an empty one here means a colour 3477.
std::string effective_type(const TelnetConfig& cfg) {
    return cfg.terminal_type.empty() ? std::string("IBM-3477-FC") : cfg.terminal_type;
}
} // namespace

telnet::TelnetSettings telnet_settings_for(const TelnetConfig& cfg) {
    telnet::TelnetSettings s;
    s.terminal_type = effective_type(cfg);
    auto add = [&](const std::string& name, const std::string& value, bool user) {
        s.environment.push_back(telnet::EnvVariable{name, std::vector<uint8_t>(value.begin(), value.end()), user});
    };
    auto env = cfg.env;
    auto take = [&](const char* name, std::string fallback) {
        auto it = env.find(name);
        if (it == env.end()) return fallback;
        std::string v = it->second;
        env.erase(it);
        return v;
    };
    if (!cfg.device_name.empty()) add("DEVNAME", object_name(cfg.device_name), true);
    env.erase("DEVNAME");
    const ebcdic::CodePage* cp = ebcdic::CodePage::find(cfg.codepage);
    const std::string kbd = take("KBDTYPE", cp ? cp->kbdtype() : "");
    const std::string codepage = take("CODEPAGE", cfg.codepage);
    const std::string charset = take("CHARSET", cp ? cp->charset() : "");
    // RFC 4777 section 4: CODEPAGE and CHARSET only mean something together
    // with KBDTYPE.
    if (!kbd.empty()) {
        add("KBDTYPE", kbd, true);
        if (!codepage.empty()) add("CODEPAGE", codepage, true);
        if (!charset.empty()) add("CHARSET", charset, true);
    }
    for (const auto& kv : env) {
        const std::string& n = kv.first;
        const bool standard = n == "USER" || n == "JOB" || n == "ACCT" || n == "PRINTER" ||
                              n == "SYSTEMTYPE" || n == "DISPLAY";
        add(n, kv.second, !standard);
    }
    return s;
}

std::string object_name(std::string name) {
    for (char& c : name)
        if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
    return name;
}

std::string environment_error(const telnet::TelnetSettings& s) {
    size_t total = 0;
    for (const auto& v : s.environment) {
        total += v.name.size() + v.value.size();
        size_t limit = 0;
        const std::string& n = v.name;
        if (n == "KBDTYPE") limit = 3;
        else if (n == "CODEPAGE" || n == "CHARSET") limit = 5;
        else if (n == "DEVNAME" || n == "USER" || n == "IBMCURLIB" || n == "IBMIMENU" || n == "IBMPROGRAM" ||
                 n == "IBMMSGQNAME" || n == "IBMMSGQLIB")
            limit = 10;
        if (limit && v.value.size() > limit)
            return format("tn5250 environment variable %s is longer than %zu characters", n.c_str(), limit);
    }
    if (total > 1024)
        return format("tn5250 environment variables come to %zu bytes, more than the 1024 of RFC 2877 section 3",
                      total);
    return {};
}

namespace {
telnet::Connection::Options session_options() {
    telnet::Connection::Options o;
    o.log_category = "tn5250";
    return o;
}
} // namespace

Client::Client(TelnetConfig cfg, TransportFactory factory)
    : conn_(cfg, telnet_settings_for(cfg), session_options(), std::move(factory)),
      engine_([&cfg] {
          EngineOptions o = EngineOptions::for_terminal_type(effective_type(cfg));
          o.codepage = ebcdic::CodePage::find(cfg.codepage);
          return o;
      }()) {
    engine_.set_record_sink([this](const Record& r) { queue_outbound(r); });
    telnet::Connection::Hooks hooks;
    hooks.on_transparent = [this](const telnet::TelnetCodec&) {
        conn_.log("5250 transparent mode (BINARY + EOR both ways, terminal type sent)");
        return true;
    };
    conn_.set_hooks(std::move(hooks));
}

Client::~Client() { stop(); }

void Client::set_record_sink(RecordSink sink) {
    if (sink) engine_.set_record_sink(std::move(sink));
    else engine_.set_record_sink([this](const Record& r) { queue_outbound(r); });
}

bool Client::start(std::string& error) {
    const TelnetConfig& cfg = conn_.config();
    if (!cfg.configured()) { error = "tn5250 host is not configured"; return false; }
    error = cfg.validate();
    if (error.empty()) error = environment_error(telnet_settings_for(cfg));
    if (!error.empty()) return false;
    return conn_.start(error);
}

void Client::queue_outbound(const Record& rec) {
    const auto encoded = encode_record(rec);
    if (encoded.empty()) {  // the engine's own limits keep replies well below this
        conn_.log(format("reply of %zu data bytes does not fit a record; dropped", rec.data.size()));
        return;
    }
    conn_.log(format("send record %s flags %s, %zu data bytes", opcode_name(rec.opcode),
                     flags_text(rec.flags).c_str(), rec.data.size()));
    conn_.send_record(encoded);
}

void Client::pump() {
    std::deque<std::vector<uint8_t>> in = conn_.take_records();
    engine_.set_system_available(conn_.state() == ConnState::Ready);
    for (const auto& raw : in) {
        Record rec;
        std::string why, warn;
        if (!decode_record(raw, rec, why, &warn)) {
            conn_.log("bad record: " + why);
            continue;
        }
        if (!warn.empty()) conn_.log("record warning: " + warn);
        conn_.log(format("recv record %s flags %s, %zu data bytes", opcode_name(rec.opcode),
                         flags_text(rec.flags).c_str(), rec.data.size()));
        engine_.receive(rec);
    }
}

} // namespace tn5250
} // namespace em34xx
