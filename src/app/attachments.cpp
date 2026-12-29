// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/attachments.hpp"

#include "app/host_link.hpp"
#include "config/config.hpp"
#include "host/coax/cut_controller.hpp"
#include "host/remote/remote_host.hpp"
#include "host/twinax/twinax_link.hpp"
#include "host/twinax/wsc/idle_host.hpp"
#include "host/twinax/wsc/tn5250_bridge.hpp"
#include "util/strings.hpp"

namespace em34xx {

namespace {

constexpr unsigned kSessionFields = kFieldHost | kFieldPort | kFieldTls | kFieldDeviceName;

// The local controller without a station list polls the terminal's
// sessions as a profile does: session N at twinax address N - 1, a session
// that can be either a display or the printer as whatever the terminal
// answers (the address its Offline Setup gives the printer).
TwinaxConfig local_controller_stations(TwinaxConfig twinax, const ModelInfo& info) {
    if (!twinax.stations.empty() || twinax.station_address != 0) return twinax;
    for (size_t i = 0; i < info.sessions.size(); ++i) {
        StationConfig st;
        st.address = unsigned(i);
        switch (info.sessions[i]) {
        case SessionKind::Display: st.type = StationType::Display; break;
        case SessionKind::Printer: st.type = StationType::Printer; break;
        case SessionKind::DisplayOrPrinter: st.type = StationType::Auto; break;
        }
        twinax.stations.push_back(st);
    }
    return twinax;
}

std::unique_ptr<LineHost> make_none(const AppConfig&, const ModelInfo& info, const AttachmentContext&, std::string&) {
    return make_null_line_host(info.line);
}

std::unique_ptr<LineHost> make_script(const AppConfig&, const ModelInfo&, const AttachmentContext&, std::string&) {
    return std::make_unique<ScriptTwinaxHost>();
}

std::unique_ptr<LineHost> make_wsc(const AppConfig& cfg, const ModelInfo& info, const AttachmentContext& ctx,
                                   std::string& error) {
    const TwinaxConfig twinax = local_controller_stations(cfg.twinax, info);
    error = twinax.validate(info.max_sessions(), int(info.max_printer_sessions()));
    if (!error.empty()) return nullptr;
    return wsc::make_local_controller(twinax, error, ctx.print_job_end);
}

std::unique_ptr<LineHost> make_tn5250(const AppConfig& cfg, const ModelInfo& info, const AttachmentContext& ctx,
                                      std::string& error) {
    error = cfg.twinax.validate(info.max_sessions(), int(info.max_printer_sessions()));
    if (error.empty()) error = cfg.tn5250.validate();
    if (!error.empty()) return nullptr;
    if (!cfg.tn5250.configured()) {
        error = "TN5250 needs a host name";
        return nullptr;
    }
    wsc::BridgeOptions bo;
    if (ctx.variant) bo.terminal_type = ctx.variant()->tn5250_type;
    if (ctx.trust) bo.tls_trust = ctx.trust->for_new_bridge();
    bo.print_job_end = ctx.print_job_end;
    return wsc::make_tn5250_bridge(cfg.twinax, cfg.tn5250, std::move(bo), error);
}

std::unique_ptr<LineHost> make_twx1(const AppConfig& cfg, const ModelInfo&, const AttachmentContext&,
                                    std::string& error) {
    return make_remote_twinax_host(cfg.twinax.remote_host, cfg.twinax.remote_port, error);
}

std::unique_ptr<LineHost> make_tn3270(const AppConfig& cfg, const ModelInfo&, const AttachmentContext& ctx,
                                      std::string& error) {
    const TelnetConfig& tn = cfg.tn5250;
    error = tn.validate();
    if (!error.empty()) return nullptr;
    if (!tn.configured()) {
        error = "TN3270 needs a host name";
        return nullptr;
    }
    auto ask = ctx.trust ? ctx.trust->for_new_bridge() : telnet::TlsTrustHandler();
    // The controller identifies the terminal before creating a session.
    CutController::ClientFactory make = [ask](const TelnetConfig& c, int rows, int cols) {
        auto session = std::make_unique<tn3270::Client>(c, nullptr, rows, cols);
        if (ask) session->set_tls_trust_handler(ask);
        return session;
    };
    // The variant's type (a monochrome 3472 is a 3278, a colour 3483 a 3279)
    // unless the configuration names one.
    return std::make_unique<CutController>(std::move(make), tn, SessionCycleOptions(),
                                           ctx.variant ? ctx.variant()->tn5250_type : std::string());
}

} // namespace

// A line's default kind comes first among its kinds for profiles.
const std::vector<Attachment>& attachments() {
    static const std::vector<Attachment> list = {
        {"tn5250", "TN5250", LineKind::Twinax, AttachmentScope::Session, kSessionFields, 23, 992, true, make_tn5250},
        {"twx1", "TWX1", LineKind::Twinax, AttachmentScope::Cable, kFieldHost | kFieldPort, 5251, 0, true, make_twx1},
        {"tn3270", "TN3270", LineKind::Coax, AttachmentScope::Session, kSessionFields, 23, 992, true, make_tn3270},
        // Developer kinds: command line and configuration file only.
        {"none", "None", LineKind::Twinax, AttachmentScope::Cable, 0, 0, 0, false, make_none},
        {"script", "Script", LineKind::Twinax, AttachmentScope::Cable, 0, 0, 0, false, make_script},
        {"wsc", "Local controller", LineKind::Twinax, AttachmentScope::Cable, 0, 0, 0, false, make_wsc},
    };
    return list;
}

const Attachment* find_attachment(const std::string& id) {
    const std::string t = to_lower(trim(id));
    for (const Attachment& a : attachments())
        if (t == a.id) return &a;
    return nullptr;
}

const Attachment& default_attachment(LineKind line) {
    return *profile_attachments(line).front();
}

std::vector<const Attachment*> profile_attachments(LineKind line) {
    std::vector<const Attachment*> out;
    for (const Attachment& a : attachments())
        if (a.in_profiles && a.line == line) out.push_back(&a);
    return out;
}

std::string attachment_ids() {
    std::string out;
    for (const Attachment& a : attachments()) out += (out.empty() ? "" : ", ") + std::string(a.id);
    return out;
}

const Attachment* resolve_attachment(const std::string& id, LineKind line, std::string& error) {
    const Attachment* a = find_attachment(id);
    if (!a) {
        error = "unknown attachment '" + id + "' (" + attachment_ids() + ")";
        return nullptr;
    }
    if (a->line == line) return a;
    if (std::string(a->id) == "none") return a;   // nothing on the line, whichever line
    if (a->scope == AttachmentScope::Session) return &default_attachment(line);
    error = std::string(a->label) + " is not for " + line_kind_name(line) + " terminals";
    return nullptr;
}

} // namespace em34xx
