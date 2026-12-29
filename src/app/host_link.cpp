// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/host_link.hpp"

#include "config/connect_args.hpp"
#include "machine/emulator.hpp"
#include "util/strings.hpp"

#include <set>

namespace em34xx {

void TlsTrustBroker::set_handler(telnet::TlsTrustHandler fn) {
    std::lock_guard<std::mutex> g(mu_);
    handler_ = std::move(fn);
}

bool TlsTrustBroker::has_handler() const {
    std::lock_guard<std::mutex> g(mu_);
    return static_cast<bool>(handler_);
}

telnet::TlsTrustHandler TlsTrustBroker::for_new_bridge() {
    telnet::TlsTrustHandler fn;
    {
        std::lock_guard<std::mutex> g(mu_);
        fn = handler_;
    }
    if (!fn) return nullptr;
    struct Accepted {
        std::mutex mu;
        std::set<std::string> fingerprints;   // host:port fingerprint
    };
    auto accepted = std::make_shared<Accepted>();
    return [fn, accepted](const telnet::TlsTrustRequest& req) {
        // An expired, not yet valid or revoked certificate is asked about
        // every time: neither answered from the memory nor added to it.
        if (req.problem == telnet::TlsTrustProblem::Invalid) return fn(req);
        const std::string key =
            format("%s:%u %s", req.host.c_str(), req.port, format_sha256_fingerprint(req.peer.sha256).c_str());
        {
            std::lock_guard<std::mutex> g(accepted->mu);
            if (accepted->fingerprints.count(key)) return telnet::TlsTrustDecision::AcceptOnce;
        }
        const telnet::TlsTrustDecision d = fn(req);
        if (d != telnet::TlsTrustDecision::Reject) {
            std::lock_guard<std::mutex> g(accepted->mu);
            accepted->fingerprints.insert(key);
        }
        return d;
    };
}

HostLink::HostLink(Emulator& emu, AppConfig base, const ModelInfo& info, AttachmentContext ctx)
    : emu_(emu), base_(std::move(base)), info_(&info), ctx_(std::move(ctx)) {
    if (!ctx_.trust) ctx_.trust = std::make_shared<TlsTrustBroker>();
    // Started with a host connection on the line (--attachment tn5250, ...):
    // that is the connection to come back to.
    std::string ignored;
    const Attachment* a = resolve_attachment(base_.attachment, info.line, ignored);
    if (a && a->in_profiles) {
        last_ = base_;
        has_last_ = true;
    }
}

bool HostLink::connect(const AppConfig& cfg, std::string& message, std::string& error) {
    const Attachment* a = resolve_attachment(cfg.attachment, info_->line, error);
    std::unique_ptr<LineHost> host = a ? a->make(cfg, *info_, ctx_, error) : nullptr;
    if (!host) {
        error = "connect: " + error;
        return false;
    }
    // Swap under the machine lock; the link device looks the host up on
    // every use, so the next poll comes from the new controller. The old
    // one (and its sessions' threads) goes away outside the lock.
    std::unique_ptr<LineHost> old = emu_.with_machine([&](Machine& m) { return m.swap_line_host(std::move(host)); });
    const bool replaced = old && old->bridges_sessions();
    old.reset();
    last_ = cfg;
    has_last_ = true;
    message = replaced ? "previous session closed; " : "";
    if (a->scope == AttachmentScope::Cable) {
        message += format("%s: connecting to the controller at %s:%u; it drives the whole cable\n", a->label,
                          cfg.twinax.remote_host.c_str(), cfg.twinax.remote_port);
        return true;
    }
    std::string stations;
    if (a->line == LineKind::Twinax)
        for (const StationConfig& st : cfg.twinax.effective_stations())
            stations += format(" %u (%s)", st.address, station_type_name(st.type));
    message += format("%s: connecting to %s:%u%s%s%s\n", a->label, cfg.tn5250.host.c_str(), cfg.tn5250.port,
                      cfg.tn5250.tls ? " (TLS)" : "", stations.empty() ? "" : ", station(s)", stations.c_str());
    return true;
}

bool HostLink::connect(const std::vector<std::string>& args, std::string& message, std::string& error) {
    AppConfig cfg;
    if (!parse_connect_args(args, base_, cfg, error)) return false;
    return connect(cfg, message, error);
}

bool HostLink::disconnect(std::string& error) {
    std::unique_ptr<LineHost> old = emu_.with_machine([](Machine& m) {
        if (!m.line_host() || !m.line_host()->bridges_sessions()) return std::unique_ptr<LineHost>();
        return m.swap_line_host(make_null_line_host(m.line()));
    });
    if (!old) {
        error = "disconnect: not connected";
        return false;
    }
    old.reset();
    return true;
}

bool HostLink::reconnect(std::string& message, std::string& error) {
    if (bridging()) return true;
    if (!has_last_) return false;
    return connect(last_, message, error);
}

bool HostLink::disconnect_station(unsigned address, std::string& error) {
    const bool ok = emu_.with_machine(
        [&](Machine& m) { return m.line_host() && m.line_host()->disconnect_station(address); });
    if (!ok) error = format("disconnect: no TN5250 session on station %u", address);
    return ok;
}

bool HostLink::bridging() const {
    return emu_.with_machine([](Machine& m) { return m.line_host() && m.line_host()->bridges_sessions(); });
}

std::string HostLink::controller_kind() const {
    return emu_.with_machine([](Machine& m) { return std::string(m.line_host() ? m.line_host()->kind() : "none"); });
}

std::string HostLink::status() const {
    return emu_.with_machine([](Machine& m) { return m.line_host() ? m.line_host()->describe() : std::string(); });
}

} // namespace em34xx

namespace em34xx {

std::vector<TwinaxSessionStatus> HostLink::sessions() const {
    return emu_.with_machine([](Machine& m) {
        return m.line_host() ? m.line_host()->session_status() : std::vector<LineSessionStatus>();
    });
}

} // namespace em34xx
