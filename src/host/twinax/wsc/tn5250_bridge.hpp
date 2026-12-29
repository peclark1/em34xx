// SPDX-License-Identifier: GPL-3.0-or-later
// The TN5250 bridge: the virtual workstation controller (LinkScheduler and
// one Station per configured address) with a TN5250 session behind each
// display station. This is the TwinaxHost behind `--twinax-host tn5250` and
// the monitor's `connect` command.
//
//   IBM i <-> tn5250::Client (I/O thread) <-> engine (pump) <-> DisplayStationPort
//         <-> Station <-> LinkScheduler <-> TwinaxHost <-> terminal link device
//
// Threading. Every TwinaxHost call arrives on the emulation thread. The
// client's socket and telnet negotiation run on the client's own I/O
// thread; records cross on the client's queues and are applied to the
// engine only in pump(), which advance() calls. The controller and the
// engine therefore run on the emulation thread only, in emulated time.
//
// The TN5250 session is the cable (docs/twinax-bridge.md):
//   - A display station's controller end is plugged in only while its
//     TN5250 session is connected (negotiation done). Session up: the
//     station is plugged and the terminal goes through its power-on /
//     discovery handshake and comes on line; the sign-on screen follows.
//   - Session down (host close, connection lost, failed connect,
//     `disconnect`): the station is unplugged. Nothing polls it, so the
//     terminal sees no controller, exactly as with a pulled cable.
//   - Reconnecting repeats the full plug-in sequence. The bridge reconnects
//     after a wall-clock back-off (the host is a real network peer),
//     doubling from `reconnect_min_ms` to `reconnect_max_ms`.
//   - A session belongs to one run of the terminal. When a terminal that
//     was on line leaves the line (reset, power-off, Offline Setup, a
//     firmware restart; noticed on the line or told by the machine,
//     LineHost::terminal_reset()), its session is closed and a new one is
//     opened: the terminal comes back to a new sign-on, as on a real host,
//     and nothing of the old screen or keyboard state is restored.
//   - These rules are host/session_cycle.hpp, which is not Twinax-specific;
//     this file only connects it to a station and a tn5250::Client.
//
// Printer stations are discovered, identified and polled while at least
// one display session of the bridge is connected (the cable is shared).
// Once a station has identified itself as a printer it gets a TN5250
// printer session (tn5250/printer_client.hpp; docs/printing.md).
#pragma once

#include "host/host_config.hpp"
#include "host/session_cycle.hpp"
#include "host/twinax/twinax_link.hpp"
#include "host/twinax/wsc/link_scheduler.hpp"
#include "host/twinax/wsc/session_port.hpp"
#include "host/twinax/wsc/tn5250_adapter.hpp"
#include "tn5250/client.hpp"
#include "tn5250/printer_client.hpp"
#include "tn5250/session_api.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <deque>
#include <memory>
#include <string>
#include <vector>

namespace em34xx {
namespace wsc {

struct BridgeOptions {
    // The emulated unit's own TN5250 terminal type (ModelVariant::tn5250_type),
    // for stations that name none.
    std::string terminal_type = "IBM-3477-FC";
    WscTiming timing;
    bool reconnect = true;                          // reconnect after the session ends
    unsigned reconnect_min_ms = 2000;               // wall clock
    unsigned reconnect_max_ms = 60000;
    // Asked when a session's TLS certificate is refused by the configuration
    // (telnet/tls_trust.hpp); the request carries the station address.
    // Called on the session's I/O thread. Unset: the configuration decides.
    telnet::TlsTrustHandler tls_trust;
    // A spooled file has been printed: its last record reached the printer
    // and the printer reported it printed. Called on the emulation thread
    // with the station's address.
    std::function<void(unsigned station)> print_job_end;
    // Tests replace the network: one transport per session start.
    std::function<std::unique_ptr<telnet::Transport>(const StationConfig&, std::string& error)> transport;
};

// The TelnetConfig one display station's session uses: the shared settings
// (host, port, TLS, code page, environment) with the station's own device
// name (the first display falls back to tn5250.device_name), terminal
// type (station_terminal_type), and its host / port / pinned certificate
// when it overrides them (a session to another system).
TelnetConfig station_session_config(const TelnetConfig& tn5250, const StationConfig& station, bool first_display,
                                    const std::string& unit_type);

// A display station's DisplaySessionPort: owns the tn5250::Client (a fresh
// one per connection) and forwards to it through a Tn5250DisplayAdapter. It
// plugs and unplugs its Station with the session. On an auto station the
// terminal says first what the device is (see tick()); the display session
// opens only for a display.
class DisplayStationPort : public DisplaySessionPort {
public:
    DisplayStationPort(StationConfig station, TelnetConfig cfg, const BridgeOptions& opt, Station& link);
    ~DisplayStationPort() override;

    // DisplaySessionPort.
    void pump() override;
    void device_ready(const StationIdentity& id) override;
    void device_lost() override;
    uint64_t screen_generation() const override;
    void screen_snapshot(ScreenState& out) const override;
    bool take_alarm() override;
    void operator_action(const OperatorAction& action) override;
    void pointer_action(const PointerAction& action) override;

    // Lifecycle (host/session_cycle.hpp), driven by Tn5250Bridge::advance()
    // on the emulation thread.
    // `other_session_up`: another station's display session is up, so the
    // controller is on the cable for an auto station not identified yet.
    void tick(uint64_t now_ns, bool other_session_up);
    // The terminal was reset or switched off: a session it used is over.
    void terminal_reset();
    // Close the session and keep it closed until the terminal is reset.
    void hold();
    bool held() const { return cycle_.stopped(); }

    const StationConfig& station() const { return station_; }
    const TelnetConfig& config() const { return cfg_; }
    tn5250::Client* client() { return client_.get(); }
    const tn5250::Client* client() const { return client_.get(); }
    bool connected() const;       // session negotiated: the cable is plugged
    bool online() const { return online_; }
    PasteFeedback paste_feedback() const;
    bool qcmd_panel(QcmdPanel& out) const;
    unsigned sessions_started() const { return cycle_.sessions_started(); }
    std::string describe() const;

private:
    void open_session();
    void close_session();
    void new_client();
    SessionPhase phase() const;

    StationConfig station_;
    TelnetConfig cfg_;
    const BridgeOptions& opt_;
    Station& link_;
    std::unique_ptr<tn5250::Client> client_;
    std::unique_ptr<Tn5250DisplayAdapter> adapter_;
    uint64_t generation_base_ = 0;    // keeps the generation monotonic across sessions
    bool online_ = false;
    SessionCycle cycle_;
    // An auto station until the terminal says what it is (reset: again).
    enum class Found { Nothing, Display, Printer };
    Found found_ = Found::Nothing;
};

// A printer station's PrinterSessionPort: owns the TN5250 printer session
// (tn5250::PrinterClient, a fresh one per connection), opened once the
// station has identified itself as a printer.
//
// Like a real controller it buffers what the host sends: a print record
// is acknowledged (Print Complete) once it is in the buffer (up to
// kMaxBuffered bytes), and the printer gets the stream in full chunks, not
// record by record. Record boundaries mean nothing to the printer, and a
// short transfer of its own can upset it (observed: a 3487 stops after the
// host's 13-byte setup record sent alone). A short chunk goes only at the
// end of a spooled file or when the host has sent nothing for
// kQuietNs. Nothing beyond the end of a spooled file goes to the printer
// before the printer has printed it, so jobs stay apart
// (PrintCompleteWatch, BridgeOptions::print_job_end).
class PrinterStationPort : public PrinterSessionPort {
public:
    PrinterStationPort(StationConfig station, TelnetConfig cfg, const BridgeOptions& opt);
    ~PrinterStationPort() override;

    // PrinterSessionPort.
    void device_ready(const StationIdentity& id) override;
    void device_lost() override;
    bool next_print_data(std::vector<uint8_t>& scs) override;
    void data_delivered() override;
    void printer_status(uint8_t byte2) override;
    void print_error(uint8_t byte2) override;

    static constexpr size_t kMaxBuffered = 64 * 1024;
    static constexpr uint64_t kQuietNs = 200'000'000;   // emulated

    void pump(uint64_t now_ns);
    void tick();             // session lifecycle (host/session_cycle.hpp)
    void terminal_reset();
    bool ready() const { return ready_; }
    bool connected() const;  // the host started the printer session
    std::string describe() const;
    std::string state_name() const;
    std::string last_error() const;
    const TelnetConfig& config() const { return cfg_; }

private:
    void new_client();
    SessionPhase phase() const;

    StationConfig station_;
    TelnetConfig cfg_;
    const BridgeOptions& opt_;
    std::unique_ptr<tn5250::PrinterClient> client_;
    SessionCycle cycle_;
    void reset_stream();

    bool ready_ = false;
    int status_ = -1;
    std::vector<uint8_t> buffer_;       // SCS from the host, not yet given to the printer
    std::deque<uint64_t> job_ends_;     // stream offsets where spooled files end
    uint64_t received_ = 0;             // stream bytes from the host
    uint64_t given_ = 0;                // ... handed to the controller
    size_t in_flight_ = 0;              // handed out, not yet delivered
    uint64_t last_record_ns_ = 0;
    uint64_t now_ns_ = 0;
    bool job_printing_ = false;         // a spooled file's end is delivered; waiting for print complete
    PrintCompleteWatch watch_;
    // The record that ends a spooled file is answered once the file is
    // printed, so a printer error has a record to answer.
    bool held_ = false;
    bool reject_next_ = false;          // a printer error waits for a record to answer
    tn5250::PrinterSession::PrintError error_ = tn5250::PrinterSession::PrintError::InvalidCommand;
    bool discarding_ = false;           // dropping the rest of a rejected spooled file
    bool file_open_ = false;            // a spooled file has begun and its last record has not come
    uint8_t intervention_ = 0;          // the intervention code last reported to the host (0: ready)
    uint64_t records_ = 0, jobs_ = 0, errors_ = 0;
};

class Tn5250Bridge : public TwinaxHost {
public:
    // Display sessions start connecting at once.
    Tn5250Bridge(const TwinaxConfig& twinax, const TelnetConfig& tn5250, BridgeOptions opt = BridgeOptions());
    ~Tn5250Bridge() override;

    const char* kind() const override { return "tn5250"; }
    void from_station(const TwinaxMessage& msg) override { sched_.from_station(msg); }
    bool to_station(TwinaxMessage& out) override { return sched_.to_station(out); }
    void no_response() override { sched_.no_response(); }
    void advance(uint64_t emu_ns) override;
    std::string describe() const override;
    bool bridges_sessions() const override { return true; }
    PasteFeedback paste_feedback() const override;
    bool qcmd_panel(QcmdPanel& out) const override;
    void terminal_reset() override;
    bool disconnect_station(unsigned address) override { return address < 8 && hold(uint8_t(address)); }
    std::vector<TwinaxSessionStatus> session_status() const override;

    LinkScheduler& scheduler() { return sched_; }
    DisplayStationPort* display(uint8_t address);
    PrinterStationPort* printer(uint8_t address);
    // Close one display station's session and keep it closed until the
    // terminal is reset; false if the address is not a display station of
    // this bridge.
    bool hold(uint8_t address);

private:
    bool any_display_connected() const;
    BridgeOptions opt_;
    TelnetConfig tn5250_;
    LinkScheduler sched_;
    std::vector<std::unique_ptr<DisplayStationPort>> displays_;
    std::vector<std::pair<uint8_t, std::unique_ptr<PrinterStationPort>>> printers_;
};

// Validates the configuration and builds the bridge, or returns nullptr
// with `error` set.
std::unique_ptr<TwinaxHost> make_tn5250_bridge(const TwinaxConfig& twinax, const TelnetConfig& tn5250,
                                               BridgeOptions opt, std::string& error);

} // namespace wsc
} // namespace em34xx
