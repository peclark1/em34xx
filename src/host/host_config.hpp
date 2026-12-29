// SPDX-License-Identifier: GPL-3.0-or-later
// Configuration of the controller side of the emulated terminal's line:
// the station addresses the controller on the Twinax line serves. Which
// controller that is, is the attachment (app/attachments.hpp).
// The session settings each station's host session starts from
// (TelnetConfig: endpoint, TLS, terminal type, ...) are the telnet
// library's (telnet/telnet_config.hpp).
#pragma once

#include "telnet/telnet_config.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace em34xx {

// What a station address of the terminal presents to the controller.
enum class StationType {
    Display,  // a display session (keyboard + screen)
    Printer,  // a printer session (the terminal's printer port)
    Auto,     // whichever the device reports (Read Device ID): a connection
              // profile's session on a terminal that can be either
};

const char* station_type_name(StationType type);

bool parse_station_type(const std::string& text, StationType& out);

// One station address the controller drives. A terminal can answer on
// several (the 3477 and 3486 on two, the 3489 on four), each one an
// independent 5250 station with its own TN5250 session.
struct StationConfig {
    unsigned address = 0;                // 0..6; 7 is the end-of-message marker
    StationType type = StationType::Display;
    std::string device_name;             // TN5250 DEVNAME; empty = host assigned
                                         // (the first display falls back to tn5250.device_name)
    std::string profile;                 // TN5250 terminal type; empty = default for the type
    // TLS protocol bounds for this station's session; empty = the
    // [tn5250] setting. Values as parse_tls_version().
    std::string tls_min_version{};   // (initialised: keeps 4-member brace
                                     // initialisers free of -Wmissing-field-initializers)
    std::string tls_max_version{};
    // A session to another system than [tn5250]: host and port (0 = the
    // [tn5250] port), and the SHA-256 of its TLS certificate when pinned
    // (empty = the [tn5250] setting). Display stations only.
    std::string host{};
    uint16_t port = 0;
    std::string tls_cert_sha256{};
    // How this station's certificate is checked, as parse_tls_verify();
    // empty = the [tn5250] setting. When given, [tn5250]'s pinned
    // certificate does not apply, only this station's.
    std::string tls_verify{};
    // TLS for this station's session: -1 = the [tn5250] setting, 0 = off
    // (plain telnet), 1 = on. Display stations only.
    int tls = -1;
};

// Terminal type for one station: its `profile`, else tn5250.terminal_type
// (--tn5250-type), else `unit_type`: the RFC 1205 type ("IBM-tttt-mm") of
// the emulated unit (ModelVariant::tn5250_type). The 5250 engine derives
// its Query Reply (screen sizes, colour) from the type, so it follows what
// the unit supports.
std::string station_terminal_type(const TelnetConfig& tn5250, const StationConfig& station,
                                  const std::string& unit_type);

// Apply a station's TLS overrides (tls, tls_verify, tls_min_version, tls_max_version,
// tls_cert_sha256) to the session configuration built from [tn5250].
// Unparsable values are left alone; TwinaxConfig::validate() reports them.
void apply_station_tls(TelnetConfig& cfg, const StationConfig& station);

// Parses the CLI shorthand ADDR[:TYPE[:DEVNAME]], e.g. "1:printer:PRT01".
bool parse_station_spec(const std::string& text, StationConfig& out, std::string& error);

struct TwinaxConfig {
    // Legacy single-station form (--station-address, twinax.station_address):
    // used only while `stations` is empty.
    unsigned station_address = 0;
    std::vector<StationConfig> stations;
    // A controller elsewhere at the cable level (TWX1): where it listens.
    std::string remote_host;
    uint16_t remote_port = 0;

    // The configured stations, or the legacy single display station.
    std::vector<StationConfig> effective_stations() const;
    // max_sessions = the terminal model's limit (0 = do not check);
    // max_printers = how many of them may be printers (-1 = do not check).
    std::string validate(unsigned max_sessions = 0, int max_printers = -1) const;

    // A 5250 Twinax cable carries at most 7 stations: addresses 0..6, with
    // 7 reserved as the end-of-message marker.
    static constexpr unsigned kMaxStationsPerBus = 7;
};

} // namespace em34xx
