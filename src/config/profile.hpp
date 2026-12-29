// SPDX-License-Identifier: GPL-3.0-or-later
// Connection profiles: what em34xxw saves as a `.em34xx` file (TOML) and
// connects with. A profile names the terminal model and its display, and one
// host session per session of the terminal (ModelInfo::sessions; session N
// is station address N - 1), each with or without TLS. It never holds a password. Format
// (docs/frontend-win32.md):
//
//   format = 3
//   model = "3477-FG"              terminal type: a model's variant
//                                  (ModelVariant::id). A bare model name
//                                  ("3477") is its first variant
//
//   [display]
//   phosphor = "green"             tube of a monochrome variant (Phosphor::id);
//                                  absent = the variant's first
//   crt = true                     CRT scan-line rendering
//
//   pointing_device = "mouse"      optional, before the tables: a PS/2 mouse
//                                  on the terminal's pointing-device port
//                                  (ModelInfo::pointing_devices: the 3486
//                                  and 3487); absent = none
//
// Formats 1 and 2 had `model = "3477"` and `display.subtype` (green, amber,
// paperwhite, color), which are read as the model's monochrome variant
// with that phosphor, or its colour variant (select_legacy_display).
//
//   [tls]                          for the sessions with tls = true that do
//                                  not name their own (below)
//   verify = "system"              "system" (verify normally), "none" (accept
//                                  any certificate) or "fingerprint" (accept
//                                  exactly the certificate below)
//   cert_sha256 = "AB:CD:..."      for "fingerprint"
//   min_version = "1.2"            optional; absent = the application default
//
//   [[session]]                    session 1 (station 0); host required
//   protocol = "tn5250"            how the session reaches its host: an
//                                  attachment kind for profiles
//                                  (app/attachments.hpp); absent = the
//                                  line's default, TN5250 or TN3270 (every
//                                  profile before format 4)
//   host = "pub400.com"
//   port = 992
//   tls = true                     only for a kind that has TLS
//   device_name = ""               optional DEVNAME (TN5250) or LU name (TN3270E)
//
//   [[session]]                    session 2 (station 1), and so on up to
//   host = ""                      the terminal's sessions; optional.
//   port = 23                      empty host = not used; an unused session
//   tls = false                    before a used one is written with host = ""
//   cert_sha256 = ""               optional: accept exactly this certificate
//                                  for this session
//   tls_verify = "system"          optional: this session's own check, as
//                                  tls.verify; its cert_sha256 then goes with it
//   tls_min_version = "1.2"        optional, with tls_verify; "" = the
//                                  application default
//
//   [session.printer]              optional, for a session that prints: how
//   paper = "green"                the output tray shows its printouts.
//                                  "plain" (default), "green" or "blue": the
//                                  paper under Proprinter output
//                                  (docs/output-tray.md, "Paper")
//   courier = "Courier New"        host font families standing in for the
//   line_printer = ""              LaserJet III's internal fonts; absent or
//   cg_times = ""                  "" = the platform's default
//   univers = ""                   (docs/output-tray.md, "Fonts")
//
// Every used session has the same protocol. A kind that carries the whole
// cable (TWX1) is session 1's alone: the terminal's other sessions go over
// that connection, and no other session may be used.
//
// The TLS settings belong to each session. [tls] has those of the first
// session with TLS, and the others name theirs only where they differ.
//
// Format 5 is written when a session names its own tls_verify (an older
// em34xx would connect it with [tls]'s); else 4 when a session names a
// protocol other than the line's default (an older one would connect it as
// TN5250); else 3.
//
// Whether a session that can be a display or the printer is one or the
// other is the terminal's own setup: the profile does not say, and the
// controller takes what the device reports (StationType::Auto).
//
// Format 1 (em34xx 0.1) had one `tls.enabled` for both sessions and no
// [display]; it still loads (a session without `tls` takes tls.enabled).
#pragma once

#include "app/attachments.hpp"
#include "config/config.hpp"
#include "machine/display_subtype.hpp"
#include "machine/model_info.hpp"
#include "util/fingerprint.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace em34xx {

enum class ProfileTlsMode {
    System,        // verify against the certificate store and the host name
    AcceptAll,     // accept any certificate (insecure)
    Fingerprint,   // accept exactly the certificate with cert_sha256
};

const char* profile_tls_mode_name(ProfileTlsMode m);
bool parse_profile_tls_mode(const std::string& text, ProfileTlsMode& out);

// How the output tray shows a session's printouts.
struct ProfilePrinter {
    std::string paper;          // "" (= "plain"), "plain", "green", "blue"
    std::string courier;        // host font families; "" = the default
    std::string line_printer;
    std::string cg_times;
    std::string univers;
    bool is_default() const {
        return (paper.empty() || paper == "plain") && courier.empty() && line_printer.empty() && cg_times.empty() &&
               univers.empty();
    }
    bool operator==(const ProfilePrinter& o) const {
        return (paper.empty() ? "plain" : paper) == (o.paper.empty() ? "plain" : o.paper) && courier == o.courier &&
               line_printer == o.line_printer && cg_times == o.cg_times && univers == o.univers;
    }
    bool operator!=(const ProfilePrinter& o) const { return !(*this == o); }
};

struct ProfileSession {
    std::string host;              // empty = session not used
    uint16_t port = 23;
    std::string device_name;
    std::string cert_sha256;       // the certificate for ProfileTlsMode::Fingerprint
    bool tls = false;              // TLS for this session, with the tls_* settings
    ProfilePrinter printer;
    std::string protocol{};        // attachment id; "" = the line's default
    ProfileTlsMode tls_mode = ProfileTlsMode::System;
    std::string tls_min_version{}; // "" = application default; else as parse_tls_version
    // Whether both connect with the same TLS settings: on or off alike, and
    // when on, the same check and minimum version.
    bool same_tls(const ProfileSession& o) const;
    bool used() const { return !host.empty(); }
};

struct Profile {
    static constexpr int kFormat = 5;
    static constexpr size_t kMaxSessions = 7;   // a cable's station addresses

    std::string model = "3477";    // model name, without the variant
    std::string variant;           // ModelVariant::id; "" = the model's first
    std::string phosphor;          // Phosphor::id; "" = the variant's first
    bool crt = true;               // CRT scan-line rendering
    std::string pointing_device;   // "" = none, "mouse" (ModelInfo::pointing_devices)
    // Session 1 first; never empty. May be shorter or longer than the
    // terminal's sessions (validate() says when a used one is too many).
    std::vector<ProfileSession> sessions = std::vector<ProfileSession>(1);

    // Session `i` (0-based); an unused one past the end of `sessions`.
    const ProfileSession& session(size_t i) const;
    // Session `i`, added (with the unused ones before it) when missing.
    ProfileSession& session(size_t i);
    // How many sessions an editor shows: the terminal's (ModelInfo::sessions),
    // or more while a session past them is used; at least 1.
    size_t session_slots() const;
    // What the terminal's session `i` can be; Display for a model this build
    // does not know or a session past the terminal's.
    SessionKind session_kind(size_t i) const;

    // The printer settings for a printout from `source` ("Session N", as
    // the output tray records it): that session's; for no or another
    // source, the first session's whose settings are not the defaults, else
    // the defaults.
    const ProfilePrinter& printer_for(const std::string& source) const;

    // The terminal's line (Twinax for a model this build does not know).
    LineKind line() const;
    // The kind session `i` names (its protocol, else the line's default);
    // null for an id this build does not know.
    const Attachment* session_attachment(size_t i) const;
    // The kind the profile connects with: session 1's.
    const Attachment* attachment() const { return session_attachment(0); }
    // Set every session's protocol to `a`, the way the editor does: all
    // sessions share one; a kind for the whole cable leaves only session 1
    // used (the others are cleared), and TLS goes off where a kind has none.
    // Session 1's port follows when it is the old kind's conventional one,
    // and the printer settings move to where the new kind keeps them.
    void set_attachment(const Attachment& a);
    // After the terminal type changed: a protocol the line has no use for
    // becomes the line's default.
    void fit_attachment();
    // Whether one connection carries the whole cable (session 1's host and
    // port): an editor then shows no sessions to set up one by one.
    bool whole_cable() const;
    // Whether printer settings apply to session `i`: it can be the printer,
    // or for the whole cable, any of the terminal's sessions can.
    bool can_print(size_t i) const;

    // Fill in `variant` and `phosphor` with what "" stands for (and drop a
    // phosphor the variant does not have), so that two profiles for the same
    // unit compare equal. Nothing changes for a model this build does not
    // know.
    void normalize();
    // Whether any used session connects with TLS.
    bool any_tls() const;
    // Empty when the profile can be connected; else what is wrong.
    std::string validate() const;
    bool operator==(const Profile& o) const;
    bool operator!=(const Profile& o) const { return !(*this == o); }
};

bool parse_profile(const std::string& text, const std::string& origin, Profile& out, std::string& error);
std::string profile_to_toml(const Profile& p);
bool load_profile(const std::string& path, Profile& out, std::string& error);
bool save_profile(const std::string& path, const Profile& p, std::string& error);

// The configuration HostLink::connect() takes for a profile: `base` (the
// running application's settings) with the profile's attachment. For a
// per-session kind, one station per used session (at address session - 1;
// display, printer or auto as the terminal's session can be) and the
// sessions' TLS settings; for a cable kind, session 1's host and port as
// the controller's (TwinaxConfig::remote_host).
// default_tls_min: the application default when the profile sets none.
bool profile_connect_config(const Profile& p, const AppConfig& base, TlsVersion default_tls_min, AppConfig& out,
                            std::string& error);

// "Trust permanently" for the certificate a session (station address)
// presented: that session trusts exactly that certificate from now on, and so
// do the other TLS sessions on the same host and port, unless one accepts any
// certificate.
void profile_trust_certificate(Profile& p, unsigned station, const Sha256Digest& sha256);

} // namespace em34xx
