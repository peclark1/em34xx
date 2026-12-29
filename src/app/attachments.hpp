// SPDX-License-Identifier: GPL-3.0-or-later
// Attachments: how the terminal's line reaches a host. One list holds every
// kind this build has (TN5250, TWX1, TN3270, and the developer's none,
// script and wsc). The command line, the configuration file, connection
// profiles and the front ends' Protocol drop-downs take the kinds and their
// names from it, and the application builds the controller through it
// (docs/architecture.md, "Adding an attachment").
#pragma once

#include "machine/line_port.hpp"
#include "machine/model_info.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace em34xx {

struct AppConfig;
struct ModelVariant;
class TlsTrustBroker;

// What one connection serves.
enum class AttachmentScope {
    Session,   // one host session per station; the sessions of a terminal
               // are set up one by one (TN5250, TN3270)
    Cable,     // the whole line: every station address of the terminal goes
               // over this one connection (TWX1)
};

// The settings a kind uses, of a profile session (config/profile.hpp) and
// the configuration. An editor shows these fields and no others.
enum AttachmentField : unsigned {
    kFieldHost = 1u << 0,         // host name or address
    kFieldPort = 1u << 1,
    kFieldTls = 1u << 2,          // TLS on/off and the profile's TLS settings
    kFieldDeviceName = 1u << 3,   // DEVNAME (TN5250) or LU name (TN3270E)
};

// What the application gives every kind's factory.
struct AttachmentContext {
    std::function<const ModelVariant*()> variant;   // the unit's variant now
    std::shared_ptr<TlsTrustBroker> trust;          // the front end's TLS questions
    std::function<void(unsigned station)> print_job_end;   // a printer station printed a host job
};

struct Attachment {
    const char* id;          // name in the configuration, on the command line and in profiles
    const char* label;       // what the drop-down shows
    LineKind line;
    AttachmentScope scope;
    unsigned fields;         // AttachmentField bits
    uint16_t port;           // conventional port; 0 = none, the user gives one
    uint16_t tls_port;       // the same with TLS
    bool in_profiles;        // offered in profiles; else command line and configuration only
    // Build the controller for `cfg`, checking what this kind needs of it.
    std::function<std::unique_ptr<LineHost>(const AppConfig& cfg, const ModelInfo& info,
                                            const AttachmentContext& ctx, std::string& error)>
        make;
    bool uses(AttachmentField f) const { return (fields & f) != 0; }
};

const std::vector<Attachment>& attachments();
const Attachment* find_attachment(const std::string& id);
// The kind for `line` that profiles use when they name none (TN5250 on
// Twinax, TN3270 on coax): what every profile saved before kinds had. It is
// the line's first kind for profiles in the list.
const Attachment& default_attachment(LineKind line);
// The kinds the profile editor offers for `line`, the default first.
std::vector<const Attachment*> profile_attachments(LineKind line);
// "none, script, tn5250, ...": every id, for help and error messages.
std::string attachment_ids();

// The kind `id` stands for on `line`, or null with `error` set. A per-session
// kind for the other line's host sessions stands for this line's default
// (so "tn5250" on a 3270 is TN3270, as before kinds existed); "none" fits
// every line.
const Attachment* resolve_attachment(const std::string& id, LineKind line, std::string& error);

} // namespace em34xx
