// SPDX-License-Identifier: GPL-3.0-or-later
// The terminal's connection to a host: which controller is on its line
// (none, a test controller, a bridge to host sessions) and the sessions
// behind it. The connection follows the terminal's life: the host a
// terminal was last connected to is dialled again whenever it is reset or
// powered up (reconnect()), and a reset ends the sessions it was using
// (LineHost::terminal_reset()).
// This is the programmatic API a GUI calls for connect / disconnect /
// status; the monitor's `connect` and `disconnect` commands are thin
// wrappers over it.
#pragma once

#include "app/attachments.hpp"
#include "config/config.hpp"
#include "host/twinax/twinax_link.hpp"
#include "machine/coax_port.hpp"
#include "telnet/tls_trust.hpp"

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace em34xx {

class Emulator;

// The front end's TLS trust handler, shared by HostLink (which sets it) and
// the bridge factory (which hands it to each new bridge's sessions).
// Each bridge gets its own wrapper that remembers the certificates the user
// accepted, so the bridge's automatic reconnects do not ask again; a new
// connect() asks again (unless the profile now pins the certificate).
// Requests about a certificate that is not valid (TlsTrustProblem::Invalid)
// bypass that memory in both directions: every one reaches the handler.
class TlsTrustBroker {
public:
    void set_handler(telnet::TlsTrustHandler fn);
    bool has_handler() const;
    // The handler for one new bridge, or an empty function when none is set
    // (the configuration then decides alone).
    telnet::TlsTrustHandler for_new_bridge();

private:
    mutable std::mutex mu_;
    telnet::TlsTrustHandler handler_;
};

class HostLink {
public:
    // `base` is the start-up configuration (defaults for every setting a
    // connect request does not give); `info` the terminal's model. `ctx`
    // goes to every attachment's factory; set_tls_trust_handler() stores
    // the handler in its broker (Application builds the first controller
    // with the same context).
    HostLink(Emulator& emu, AppConfig base, const ModelInfo& info, AttachmentContext ctx);

    const AppConfig& base() const { return base_; }
    // The terminal became another model (Application::set_model): its name
    // in the base configuration and its sessions, for the next connect().
    void set_model(const ModelInfo& info) {
        base_.model = info.name;
        info_ = &info;
        has_last_ = false;   // another terminal: its profile is connected anew
    }

    // Put cfg's attachment (AppConfig::attachment, for the terminal's line)
    // on the line, replacing the current controller (its sessions close).
    // On success `message` describes what happens next.
    bool connect(const AppConfig& cfg, std::string& message, std::string& error);
    // The same from monitor-style arguments: {"connect", "HOST[:PORT]",
    // options...}, see config/connect_args.hpp.
    bool connect(const std::vector<std::string>& args, std::string& message, std::string& error);

    // Take the bridge off the line (no controller afterwards), until the
    // next connect() or the terminal's next reset or power-up.
    bool disconnect(std::string& error);
    // After a reset or power-up: when no bridge is on the line and the
    // terminal was connected before, put it back with the same settings.
    // True when a bridge is (now) on the line.
    bool reconnect(std::string& message, std::string& error);
    // Close the session behind one station address and keep it closed
    // until the terminal is reset (a refused certificate).
    bool disconnect_station(unsigned address, std::string& error);

    // Ask `fn` when a TLS certificate is refused by the configuration
    // (telnet/tls_trust.hpp): it runs on a session's I/O thread and may
    // block until the user decides. Applies to the next connect(); null
    // restores the configured behaviour. Any thread.
    void set_tls_trust_handler(telnet::TlsTrustHandler fn) { ctx_.trust->set_handler(std::move(fn)); }

    // True while a controller that carries host sessions is on the line,
    // whatever its kind: what a front end's Disconnect / Reconnect follows.
    bool bridging() const;
    // The controller on the line: "none", "script", "tn5250", "wsc"... For
    // display only; ask bridging() rather than comparing names.
    std::string controller_kind() const;
    // Multi-line description of the controller and its sessions.
    std::string status() const;
    // The sessions behind the stations (empty without a TN5250 bridge).
    std::vector<TwinaxSessionStatus> sessions() const;

private:
    Emulator& emu_;
    AppConfig base_;
    const ModelInfo* info_;
    AttachmentContext ctx_;
    // What the terminal was last connected with (reconnect()).
    AppConfig last_;
    bool has_last_ = false;
};

} // namespace em34xx
