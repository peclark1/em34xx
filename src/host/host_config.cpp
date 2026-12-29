// SPDX-License-Identifier: GPL-3.0-or-later
#include "host/host_config.hpp"

#include "util/fingerprint.hpp"
#include "util/strings.hpp"

namespace em34xx {

std::string station_terminal_type(const TelnetConfig& tn5250, const StationConfig& station,
                                  const std::string& unit_type) {
    if (!station.profile.empty()) return station.profile;
    if (!tn5250.terminal_type.empty()) return tn5250.terminal_type;
    return unit_type;
}

void apply_station_tls(TelnetConfig& cfg, const StationConfig& station) {
    if (station.tls >= 0) cfg.tls = station.tls != 0;
    if (station.tls == 0) {   // plain telnet: nothing of [tn5250]'s TLS applies
        cfg.tls_cert_sha256.clear();
        cfg.ca_file.clear();
    }
    TlsVersion v;
    if (!station.tls_min_version.empty() && parse_tls_version(station.tls_min_version, v)) cfg.tls_min_version = v;
    if (!station.tls_max_version.empty() && parse_tls_version(station.tls_max_version, v)) cfg.tls_max_version = v;
    TlsVerify verify;
    if (!station.tls_verify.empty() && parse_tls_verify(station.tls_verify, verify)) {
        cfg.tls_verify = verify;
        cfg.tls_cert_sha256.clear();
    }
    if (!station.tls_cert_sha256.empty()) {
        cfg.tls_cert_sha256 = station.tls_cert_sha256;
        cfg.tls_verify = TlsVerify::System;   // a pin decides alone
    }
}

const char* station_type_name(StationType type) {
    switch (type) {
    case StationType::Display: return "display";
    case StationType::Printer: return "printer";
    case StationType::Auto: return "auto";
    }
    return "?";
}

bool parse_station_type(const std::string& text, StationType& out) {
    const std::string t = to_lower(text);
    if (t == "display") out = StationType::Display;
    else if (t == "printer") out = StationType::Printer;
    else if (t == "auto") out = StationType::Auto;
    else return false;
    return true;
}

bool parse_station_spec(const std::string& text, StationConfig& out, std::string& error) {
    StationConfig st;
    const auto c1 = text.find(':');
    const std::string addr = text.substr(0, c1);
    uint64_t n;
    if (!parse_uint(addr, n) || n > 6) {
        error = "station address must be 0..6 in '" + text + "'";
        return false;
    }
    st.address = unsigned(n);
    if (c1 != std::string::npos) {
        const auto c2 = text.find(':', c1 + 1);
        const std::string type = text.substr(c1 + 1, c2 == std::string::npos ? std::string::npos : c2 - c1 - 1);
        if (!parse_station_type(type, st.type)) {
            error = "station type must be display, printer or auto in '" + text + "'";
            return false;
        }
        if (c2 != std::string::npos) st.device_name = text.substr(c2 + 1);
    }
    out = st;
    return true;
}

std::vector<StationConfig> TwinaxConfig::effective_stations() const {
    if (!stations.empty()) return stations;
    StationConfig st;
    st.address = station_address;
    return {st};
}

std::string TwinaxConfig::validate(unsigned max_sessions, int max_printers) const {
    if (station_address > 6) return "twinax station address must be 0..6";
    if (!stations.empty() && station_address != 0)
        return "use either a station list or the single station address, not both";
    const std::vector<StationConfig> list = effective_stations();
    unsigned seen = 0;
    for (const StationConfig& st : list) {
        if (st.address > 6) return format("twinax station address %u is out of range 0..6", st.address);
        if (seen & (1u << st.address)) return format("twinax station address %u is configured twice", st.address);
        seen |= 1u << st.address;
        if (st.device_name.size() > 10)
            return format("station %u: tn5250 device name is longer than 10 characters", st.address);
        TlsVersion v;
        if (!st.tls_min_version.empty() && (!parse_tls_version(st.tls_min_version, v) || v == TlsVersion::Any))
            return format("station %u: tls_min_version must be ssl3, 1.0, 1.1, 1.2 or 1.3", st.address);
        if (!st.tls_max_version.empty() && !parse_tls_version(st.tls_max_version, v))
            return format("station %u: tls_max_version must be ssl3, 1.0, 1.1, 1.2, 1.3 or any", st.address);
        TlsVerify verify;
        if (!st.tls_verify.empty() && !parse_tls_verify(st.tls_verify, verify))
            return format("station %u: tls_verify must be system or none", st.address);
        Sha256Digest d;
        if (!st.tls_cert_sha256.empty() && !parse_sha256_fingerprint(st.tls_cert_sha256, d))
            return format("station %u: tls_cert_sha256 is not a SHA-256 fingerprint", st.address);
        if (st.type == StationType::Printer && (!st.host.empty() || st.port || !st.tls_cert_sha256.empty()))
            return format("station %u: host, port and tls_cert_sha256 apply to display stations only", st.address);
    }
    if (list.size() > kMaxStationsPerBus)
        return format("%zu twinax stations configured, but a cable carries at most %u",
                      list.size(), kMaxStationsPerBus);
    if (max_sessions && list.size() > max_sessions)
        return format("%zu twinax stations configured, but this terminal supports at most %u session(s)",
                      list.size(), max_sessions);
    unsigned printers = 0;
    for (const StationConfig& st : list) printers += st.type == StationType::Printer ? 1u : 0u;
    if (max_printers >= 0 && printers > unsigned(max_printers))
        return max_printers == 0 ? std::string("this terminal has no printer session")
                                 : format("%u printer stations configured, but this terminal supports at most %d",
                                          printers, max_printers);
    return {};
}

} // namespace em34xx
