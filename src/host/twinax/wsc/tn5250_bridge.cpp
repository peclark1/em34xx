// SPDX-License-Identifier: GPL-3.0-or-later
#include "host/twinax/wsc/tn5250_bridge.hpp"
#include "tn5250/qcmd_screen_decode.hpp"

#include "util/log.hpp"
#include "util/strings.hpp"

#include <algorithm>

namespace em34xx {
namespace wsc {

TelnetConfig station_session_config(const TelnetConfig& tn5250, const StationConfig& station, bool first_display,
                                    const std::string& unit_type) {
    TelnetConfig c = tn5250;   // host, port, TLS settings, code page, environment
    c.device_name = !station.device_name.empty() ? station.device_name
                    : first_display              ? tn5250.device_name
                                                 : std::string();
    c.terminal_type = station_terminal_type(tn5250, station, unit_type);
    apply_station_tls(c, station);   // per-station TLS versions and pinned certificate
    if (!station.host.empty()) c.host = station.host;
    if (station.port) c.port = station.port;
    return c;
}

// ---------------------------------------------------------------------------
// DisplayStationPort

namespace {
tn5250::Client::TransportFactory transport_for(const BridgeOptions& opt, const StationConfig& st) {
    if (!opt.transport) return nullptr;
    auto make = opt.transport;
    return [make, st](std::string& error) { return make(st, error); };
}
} // namespace

DisplayStationPort::DisplayStationPort(StationConfig station, TelnetConfig cfg, const BridgeOptions& opt,
                                       Station& link)
    : station_(std::move(station)), cfg_(std::move(cfg)), opt_(opt), link_(link),
      cycle_(SessionCycle::Hooks{[this] { return phase(); }, [this] { open_session(); }, [this] { close_session(); },
                                 [this] { return client_->last_error(); }, format("station %u", station_.address)},
             SessionCycleOptions{opt.reconnect, opt.reconnect_min_ms, opt.reconnect_max_ms}) {
    new_client();
    link_.set_plugged(false, 0);   // no cable until the session is up
    // Connect now, not on the first advance(): the link device only calls
    // in once the firmware runs its Twinax receiver. An auto station waits
    // until the terminal says it is a display.
    if (station_.type != StationType::Auto) cycle_.tick();
}

DisplayStationPort::~DisplayStationPort() {
    if (client_) client_->stop();
}

void DisplayStationPort::pump() {
    if (client_) client_->pump();
}

void DisplayStationPort::device_ready(const StationIdentity& id) {
    if (station_.type == StationType::Auto && found_ == Found::Nothing) {
        // A display on an auto station: its session opens at the next tick,
        // and the terminal meets it when it comes on line on that session.
        LOG_INFO("tn5250", "station %u: a display", station_.address);
        found_ = Found::Display;
        return;
    }
    online_ = true;
    adapter_->device_ready(id);
    client_->set_device_ready(true);   // the session's screen goes to the terminal
    cycle_.terminal_on_line();
}

void DisplayStationPort::device_lost() {
    online_ = false;
    adapter_->device_lost();
    client_->set_device_ready(false);
    // The session the terminal was using is over (at the next tick: this is
    // called from inside the station's own handling of the line).
    cycle_.terminal_off_line();
}

void DisplayStationPort::terminal_reset() {
    found_ = Found::Nothing;   // the terminal decides again
    cycle_.terminal_reset();
    if (station_.type == StationType::Auto && phase() != SessionPhase::Idle) close_session();
    // The station starts from "absent" whatever it was doing; tick() plugs
    // it again while a session is up.
    online_ = false;
    link_.set_plugged(false, 0);
}

uint64_t DisplayStationPort::screen_generation() const { return generation_base_ + client_->generation(); }

void DisplayStationPort::screen_snapshot(ScreenState& out) const { adapter_->screen_snapshot(out); }

bool DisplayStationPort::take_alarm() { return adapter_->take_alarm(); }

void DisplayStationPort::operator_action(const OperatorAction& action) { adapter_->operator_action(action); }
void DisplayStationPort::pointer_action(const PointerAction& action) { adapter_->pointer_action(action); }

PasteFeedback DisplayStationPort::paste_feedback() const {
    PasteFeedback f = adapter_->paste_feedback();
    f.supported = true;
    f.online = online_ && connected() && link_.state() == StationState::Online;
    f.modifiers_clear = link_.paste_modifiers_clear();
    f.session = (uint64_t(sessions_started()) << 32) | uint32_t(link_.counters().discoveries);
    return f;
}

bool DisplayStationPort::qcmd_panel(QcmdPanel& out) const {
    const auto f = paste_feedback();
    if (!f.online) return false;
    const auto* cp = client_->engine().options().codepage;
    if (!cp) return false;
    tn5250::ScreenSnapshot snap;
    client_->snapshot(snap);
    out = recognize_qcmd(snap, f, *cp);
    return true;
}

bool DisplayStationPort::connected() const { return client_->state() == tn5250::ConnState::Ready; }

SessionPhase DisplayStationPort::phase() const {
    switch (client_->state()) {
    case tn5250::ConnState::Idle: return SessionPhase::Idle;
    case tn5250::ConnState::Ready: return SessionPhase::Ready;
    case tn5250::ConnState::Closed:
    case tn5250::ConnState::Failed: return SessionPhase::Down;
    default: return SessionPhase::Connecting;
    }
}

void DisplayStationPort::new_client() {
    // The generation base keeps screen_generation() moving forward across
    // sessions.
    if (client_) generation_base_ += client_->generation() + 1;
    client_ = std::make_unique<tn5250::Client>(cfg_, transport_for(opt_, station_));
    if (opt_.tls_trust) {
        const telnet::TlsTrustHandler ask = opt_.tls_trust;
        const unsigned address = station_.address;
        client_->set_tls_trust_handler([ask, address](const telnet::TlsTrustRequest& req) {
            telnet::TlsTrustRequest r = req;
            r.station = address;
            return ask(r);
        });
    }
    adapter_ = std::make_unique<Tn5250DisplayAdapter>(*client_);
}

// A used client cannot be restarted: every session gets a new one.
void DisplayStationPort::close_session() {
    client_->stop();
    new_client();
    online_ = false;
}

void DisplayStationPort::open_session() {
    if (client_->state() != tn5250::ConnState::Idle) close_session();
    LOG_INFO("tn5250", "station %u: connecting to %s:%u%s, terminal type %s, device %s", station_.address,
             cfg_.host.c_str(), cfg_.port, cfg_.tls ? " (TLS)" : "", cfg_.terminal_type.c_str(),
             cfg_.device_name.empty() ? "(host assigned)" : cfg_.device_name.c_str());
    std::string error;
    if (!client_->start(error)) LOG_ERROR("tn5250", "station %u: %s", station_.address, error.c_str());
}

void DisplayStationPort::hold() { cycle_.stop(); }

void DisplayStationPort::tick(uint64_t now_ns, bool other_session_up) {
    if (station_.type == StationType::Auto) {
        // The terminal says what the device is before any session opens
        // for it. A display session asking for a printer's device name is
        // ended by the host (observed: OS/400 V4R4 at once after a reset,
        // while the printer session that had the device was ending), and a
        // display session that is the cable would then never let the
        // terminal report its printer. Until then the cable is plugged like
        // a printer's: while another display session is up.
        if (found_ == Found::Nothing && link_.identity().type == StationType::Printer &&
            link_.state() == StationState::Online) {
            LOG_INFO("tn5250", "station %u: a printer", station_.address);
            found_ = Found::Printer;
        }
        // A printer stays plugged until the terminal is reset, also while it
        // is briefly off the line, so the controller finds it again.
        if (found_ == Found::Printer) {
            link_.set_plugged(true, now_ns);
            return;
        }
        if (found_ == Found::Nothing) {
            link_.set_plugged(other_session_up, now_ns);
            return;
        }
    }
    // The session is the cable.
    link_.set_plugged(cycle_.tick(), now_ns);
}

std::string DisplayStationPort::describe() const {
    std::string out = format("station %u display: cable %s, session %s%s to %s:%u, TLS %s, type %s, device %s, "
                             "terminal %s, %u connection(s)",
                             station_.address, link_.plugged() ? "plugged" : "unplugged",
                             tn5250::conn_state_name(client_->state()), held() ? " (closed until reset)" : "",
                             cfg_.host.c_str(), cfg_.port, cfg_.tls ? "yes" : "no", cfg_.terminal_type.c_str(),
                             cfg_.device_name.empty() ? "(host assigned)" : cfg_.device_name.c_str(),
                             online_ ? "on line" : "not on line", sessions_started());
    const std::string err = client_->last_error();
    if (!err.empty()) out += ", last error: " + err;
    return out + "\n";
}

// ---------------------------------------------------------------------------
// PrinterStationPort

PrinterStationPort::PrinterStationPort(StationConfig station, TelnetConfig cfg, const BridgeOptions& opt)
    : station_(std::move(station)), cfg_(std::move(cfg)), opt_(opt),
      cycle_(SessionCycle::Hooks{[this] { return phase(); },
                                 [this] {
                                     new_client();
                                     LOG_INFO("tn5250", "station %u: printer session to %s:%u%s, device %s",
                                              station_.address, cfg_.host.c_str(), cfg_.port,
                                              cfg_.tls ? " (TLS)" : "",
                                              cfg_.device_name.empty() ? "(host assigned)"
                                                                       : cfg_.device_name.c_str());
                                     std::string error;
                                     if (!client_->start(error))
                                         LOG_ERROR("tn5250", "station %u: %s", station_.address, error.c_str());
                                 },
                                 [this] {
                                     client_.reset();
                                     reset_stream();
                                 },
                                 [this] { return client_ ? client_->last_error() : std::string(); },
                                 format("station %u printer", station_.address)},
             SessionCycleOptions{opt.reconnect, opt.reconnect_min_ms, opt.reconnect_max_ms}) {}

PrinterStationPort::~PrinterStationPort() = default;

void PrinterStationPort::new_client() {
    client_ = std::make_unique<tn5250::PrinterClient>(cfg_, transport_for(opt_, station_));
    reset_stream();
    if (opt_.tls_trust) {
        const telnet::TlsTrustHandler ask = opt_.tls_trust;
        const unsigned address = station_.address;
        client_->set_tls_trust_handler([ask, address](const telnet::TlsTrustRequest& req) {
            telnet::TlsTrustRequest r = req;
            r.station = address;
            return ask(r);
        });
    }
}

SessionPhase PrinterStationPort::phase() const {
    if (!client_) return SessionPhase::Idle;
    switch (client_->state()) {
    case tn5250::ConnState::Idle: return SessionPhase::Idle;
    case tn5250::ConnState::Connecting:
    case tn5250::ConnState::Negotiating: return SessionPhase::Connecting;
    case tn5250::ConnState::Ready: return SessionPhase::Ready;
    case tn5250::ConnState::Closed:
    case tn5250::ConnState::Failed: return SessionPhase::Down;
    }
    return SessionPhase::Down;
}

bool PrinterStationPort::connected() const { return phase() == SessionPhase::Ready; }

void PrinterStationPort::device_ready(const StationIdentity& id) {
    ready_ = true;
    LOG_INFO("wsc", "station %u: printer type %s", id.address, printer_type_name(id.device_id));
    cycle_.terminal_on_line();
}

void PrinterStationPort::device_lost() {
    ready_ = false;
    status_ = -1;
    cycle_.terminal_off_line();
}

void PrinterStationPort::terminal_reset() {
    ready_ = false;
    status_ = -1;
    cycle_.terminal_reset();
}

void PrinterStationPort::reset_stream() {
    buffer_.clear();
    job_ends_.clear();
    received_ = given_ = 0;
    in_flight_ = 0;
    job_printing_ = false;
    watch_.reset();
    held_ = reject_next_ = discarding_ = file_open_ = false;
    intervention_ = 0;   // a new session hears of a printer still waiting
}

void PrinterStationPort::pump(uint64_t now_ns) {
    now_ns_ = now_ns;
    if (!client_) return;
    client_->pump();
    tn5250::PrintRecord rec;
    while (!held_ && buffer_.size() < kMaxBuffered && client_->take(rec)) {
        ++records_;
        last_record_ns_ = now_ns;
        const bool file_end = rec.ends_spooled_file();
        // A chain of one record (setup, alignment) is not a spooled file.
        if (file_end) file_open_ = false;
        else if (!(rec.first_of_chain && rec.last_of_chain)) file_open_ = true;
        if (reject_next_) {   // the printer rejected this spooled file
            reject_next_ = false;
            client_->reject(error_);
            discarding_ = !file_end;
            continue;
        }
        if (discarding_) {
            discarding_ = !file_end;
            client_->complete();
            continue;
        }
        buffer_.insert(buffer_.end(), rec.scs.begin(), rec.scs.end());
        received_ += rec.scs.size();
        if (file_end) {
            job_ends_.push_back(received_);
            held_ = true;   // answered once printed
            continue;
        }
        client_->complete();
    }
}

void PrinterStationPort::tick() {
    // The session is opened for a printer the controller has found, and
    // closed when it goes.
    if (ready_ || phase() != SessionPhase::Idle) cycle_.tick();
}

bool PrinterStationPort::next_print_data(std::vector<uint8_t>& scs) {
    if (in_flight_ || job_printing_ || buffer_.empty()) return false;
    // Up to the end of the next spooled file.
    size_t n = buffer_.size();
    const bool to_job_end = !job_ends_.empty() && job_ends_.front() - given_ <= n;
    if (to_job_end) n = size_t(job_ends_.front() - given_);
    const bool quiet = now_ns_ - last_record_ns_ >= kQuietNs;
    if (!to_job_end && !quiet) {   // more may come: whole chunks only
        const size_t chunk = opt_.timing.printer_chunk;
        n -= n % chunk;
        if (n == 0) return false;
    }
    scs.assign(buffer_.begin(), buffer_.begin() + long(n));
    buffer_.erase(buffer_.begin(), buffer_.begin() + long(n));
    in_flight_ = n;
    return n != 0;
}

void PrinterStationPort::data_delivered() {
    given_ += in_flight_;
    in_flight_ = 0;
    if (!job_ends_.empty() && job_ends_.front() <= given_) {
        job_ends_.pop_front();
        job_printing_ = true;
        watch_.delivered();
    }
}

namespace {

constexpr uint8_t kInterventionBits =
    printer_status::NotReady | printer_status::EndOfForms | printer_status::GraphicCheck;

// The printer status a 5494 reports for the printer's poll byte 2, the
// low byte of C9 00 03 02 xx: graphics check 26, end of forms 50, not ready
// 51, as RFC 4777 section 11 lists them for a 3812 [doc]; 0 when the printer
// needs nothing. One state at a time, the one that most needs the operator
// first [hypothesis].
uint8_t intervention_code(uint8_t byte2) {
    if (byte2 & printer_status::GraphicCheck) return 0x26;
    if (byte2 & printer_status::EndOfForms) return 0x50;
    if (byte2 & printer_status::NotReady) return 0x51;
    return 0;
}

} // namespace

void PrinterStationPort::printer_status(uint8_t byte2) {
    namespace ps = printer_status;
    const uint8_t notable = ps::InvalidCode | ps::InvalidParameter | ps::CancelRequest | ps::NotReady |
                            ps::EndOfForms | ps::GraphicCheck;
    if (status_ < 0 || ((uint8_t(status_) ^ byte2) & notable))
        if (byte2 & notable) LOG_WARN("wsc", "station %u: printer status %02X", station_.address, byte2);
    status_ = byte2;
    const uint8_t code = intervention_code(byte2);
    if (code != intervention_ && client_ && connected()) {
        client_->intervention(code);
        intervention_ = code;
    }
    if (!watch_.status(byte2)) return;
    job_printing_ = false;
    if (held_ && client_) client_->complete();
    held_ = false;
    ++jobs_;
    LOG_INFO("wsc", "station %u: spooled file printed", station_.address);
    if (opt_.print_job_end) opt_.print_job_end(station_.address);
}

// The controller has dropped the data it had not sent and clears the
// printer: it rejected the data, or its operator pressed Cancel. The rest of
// the spooled file is dropped too, the host is told (the error answers the
// file's last record, or the next record if that has not come yet), and the
// job ends once the cleared printer reports print complete.
//
// A Cancel with no spooled file under way has no record to answer: the
// controller still clears the printer, and drops what it holds of a chain
// of one record, which the host has had answered. OS/400 sends such chains
// as setup data of 13 to 134 bytes, never a spooled file (observed,
// docs/printing.md). A Cancel while the rest of a file is already being
// dropped, or its negative response is still to go, is not answered again.
void PrinterStationPort::print_error(uint8_t byte2) {
    using PE = tn5250::PrinterSession::PrintError;
    namespace ps = printer_status;
    const bool invalid = (byte2 & (ps::InvalidCode | ps::InvalidParameter)) != 0;
    if (!invalid && !file_open_ && !held_ && !job_printing_ && job_ends_.empty()) {
        given_ += in_flight_ + buffer_.size();
        in_flight_ = 0;
        LOG_INFO("wsc", "station %u: Cancel on the printer with no spooled file to cancel%s", station_.address,
                 buffer_.empty() ? "" : "; the rest of a setup chain dropped");
        buffer_.clear();
        return;
    }
    // This file is answered already: its rest is being dropped, its reject
    // waits for a record, or the reject went out and print complete has not
    // come yet (a held end is only released by a reject or by completion).
    if (discarding_ || reject_next_ || (job_printing_ && !held_)) {
        given_ += in_flight_;
        in_flight_ = 0;
        LOG_INFO("wsc", "station %u: Cancel on the printer, its spooled file already ended", station_.address);
        return;
    }
    ++errors_;
    if (byte2 & ps::InvalidCode) error_ = PE::InvalidCommand;
    else if (byte2 & ps::InvalidParameter) error_ = PE::InvalidParameter;
    // In an error state: as it shows now, or as it last reported it (a
    // printer may drop its end of forms as its operator presses Cancel).
    else error_ = ((byte2 & kInterventionBits) || intervention_) ? PE::CancelInError : PE::Cancel;
    given_ += in_flight_;
    in_flight_ = 0;
    if (!job_printing_) {   // the file's end is not at the printer yet
        if (!job_ends_.empty()) {
            const size_t n = size_t(job_ends_.front() - given_);
            buffer_.erase(buffer_.begin(), buffer_.begin() + long(n));
            given_ += n;
            job_ends_.pop_front();
        } else {
            given_ += buffer_.size();
            buffer_.clear();
            discarding_ = true;
        }
        job_printing_ = true;
    }
    watch_.delivered();
    if (held_) {
        if (client_) client_->reject(error_);
        held_ = false;
    } else {
        reject_next_ = true;
    }
}

std::string PrinterStationPort::state_name() const {
    if (!ready_) return "not on line";
    if (cycle_.stopped()) return "disconnected";
    return client_ ? tn5250::conn_state_name(client_->state()) : "idle";
}

std::string PrinterStationPort::last_error() const { return client_ ? client_->last_error() : std::string(); }

std::string PrinterStationPort::describe() const {
    std::string out = format("station %u printer: session %s to %s:%u, device %s, status %s, %llu record(s), "
                             "%llu spooled file(s), %llu rejected by the printer%s",
                             station_.address, state_name().c_str(), cfg_.host.c_str(), cfg_.port,
                             client_ && !client_->device().empty() ? client_->device().c_str()
                             : cfg_.device_name.empty()            ? "(host assigned)"
                                                                   : cfg_.device_name.c_str(),
                             status_ < 0 ? "-" : format("%02X", status_).c_str(), (unsigned long long)records_,
                             (unsigned long long)jobs_, (unsigned long long)errors_, job_printing_ ? ", printing a spooled file" : "");
    const std::string err = last_error();
    if (!err.empty()) out += ", last error: " + err;
    return out + "\n";
}

// ---------------------------------------------------------------------------
// Tn5250Bridge

Tn5250Bridge::Tn5250Bridge(const TwinaxConfig& twinax, const TelnetConfig& tn5250, BridgeOptions opt)
    : opt_(std::move(opt)), tn5250_(tn5250), sched_(twinax.effective_stations(), opt_.timing) {
    bool first_display = true;
    for (const StationConfig& sc : twinax.effective_stations()) {
        Station* s = sched_.station(uint8_t(sc.address));
        // An auto station gets both ports; the one for what the device
        // reports is used. Its display session plugs the cable, so a
        // printer found there is polled as soon as the terminal is.
        if (sc.type != StationType::Printer) {
            auto port = std::make_unique<DisplayStationPort>(
                sc, station_session_config(tn5250, sc, first_display, opt_.terminal_type), opt_, *s);
            first_display = false;
            s->attach_display(port.get());
            displays_.push_back(std::move(port));
        }
        if (sc.type != StationType::Display) {
            auto port = std::make_unique<PrinterStationPort>(
                sc, station_session_config(tn5250, sc, false, opt_.terminal_type), opt_);
            s->attach_printer(port.get());
            if (sc.type == StationType::Printer) s->set_plugged(false, 0);
            printers_.emplace_back(uint8_t(sc.address), std::move(port));
        }
    }
}

Tn5250Bridge::~Tn5250Bridge() {
    // Stations hold raw pointers to the ports; detach before the ports go.
    for (auto& d : displays_) sched_.station(uint8_t(d->station().address))->attach_display(nullptr);
    for (auto& p : printers_) sched_.station(p.first)->attach_printer(nullptr);
}

PasteFeedback Tn5250Bridge::paste_feedback() const {
    // Dual-display mode can change the destination in firmware. Until the
    // active station can be determined, leave its paste on the legacy path.
    if (displays_.size() != 1) return {};
    return displays_.front()->paste_feedback();
}

bool Tn5250Bridge::qcmd_panel(QcmdPanel& out) const {
    return displays_.size() == 1 && displays_.front()->qcmd_panel(out);
}

void Tn5250Bridge::advance(uint64_t emu_ns) {
    sched_.advance(emu_ns);   // pumps every display session
    // An auto station not identified yet has no session of its own, so for
    // it any display session up is another station's.
    const bool was_connected = any_display_connected();
    for (auto& d : displays_) d->tick(sched_.now(), was_connected);
    const bool any_connected = any_display_connected();
    // Printers share the cable: polled while any display session is up.
    for (auto& p : printers_) {
        Station* s = sched_.station(p.first);
        if (s->configured_type() == StationType::Printer) s->set_plugged(any_connected, sched_.now());
        p.second->tick();
        p.second->pump(sched_.now());
    }
}

bool Tn5250Bridge::any_display_connected() const {
    for (const auto& d : displays_)
        if (d->connected()) return true;
    return false;
}

void Tn5250Bridge::terminal_reset() {
    // Every station leaves the line with the terminal; sessions it used end
    // and new ones start when the machine runs again.
    for (auto& d : displays_) d->terminal_reset();
    for (auto& p : printers_) {
        p.second->terminal_reset();
        if (sched_.station(p.first)->configured_type() == StationType::Printer)
            sched_.station(p.first)->set_plugged(false, sched_.now());
    }
}

bool Tn5250Bridge::hold(uint8_t address) {
    DisplayStationPort* d = display(address);
    if (!d) return false;
    d->hold();
    d->tick(sched_.now(), any_display_connected());
    return true;
}

DisplayStationPort* Tn5250Bridge::display(uint8_t address) {
    for (auto& d : displays_)
        if (d->station().address == address) return d.get();
    return nullptr;
}

PrinterStationPort* Tn5250Bridge::printer(uint8_t address) {
    for (auto& p : printers_)
        if (p.first == address) return p.second.get();
    return nullptr;
}

std::string Tn5250Bridge::describe() const {
    std::string out = "twinax: TN5250 bridge\n";
    out += sched_.describe();
    for (const auto& d : displays_) out += "  " + d->describe();
    for (const auto& p : printers_) out += "  " + p.second->describe();
    return out;
}

std::vector<TwinaxSessionStatus> Tn5250Bridge::session_status() const {
    std::vector<TwinaxSessionStatus> out;
    // An auto station reports as what its device turned out to be.
    auto found_printer = [this](uint8_t address) {
        const Station* s = sched_.station(address);
        return s->identity().type == StationType::Printer;
    };
    for (const auto& d : displays_) {
        if (found_printer(uint8_t(d->station().address))) continue;
        TwinaxSessionStatus st;
        st.address = d->station().address;
        const tn5250::Client* c = d->client();
        st.connected = d->connected();
        st.held = d->held();
        st.state = d->held() ? "disconnected" : tn5250::conn_state_name(c->state());
        st.peer = format("%s:%u", d->config().host.c_str(), d->config().port);
        st.tls = d->config().tls;
        st.error = c->last_error();
        out.push_back(st);
    }
    for (const auto& p : printers_) {
        if (sched_.station(p.first)->configured_type() == StationType::Auto && !found_printer(p.first)) continue;
        TwinaxSessionStatus st;
        st.address = p.first;
        st.printer = true;
        st.connected = p.second->connected();
        st.state = p.second->state_name();
        st.peer = format("%s:%u", p.second->config().host.c_str(), p.second->config().port);
        st.tls = p.second->config().tls;
        st.error = p.second->last_error();
        out.push_back(st);
    }
    return out;
}

std::unique_ptr<TwinaxHost> make_tn5250_bridge(const TwinaxConfig& twinax, const TelnetConfig& tn5250,
                                               BridgeOptions opt, std::string& error) {
    error = twinax.validate();
    if (!error.empty()) return nullptr;
    error = tn5250.validate();
    if (!error.empty()) return nullptr;
    if (!tn5250.configured()) {
        error = "twinax host 'tn5250' needs a tn5250 host name";
        return nullptr;
    }
    return std::make_unique<Tn5250Bridge>(twinax, tn5250, std::move(opt));
}

} // namespace wsc
} // namespace em34xx
