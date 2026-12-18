// SPDX-License-Identifier: GPL-3.0-or-later
// A 3270 control unit in CUT mode for one terminal: the controller end of
// a coax line, with a TN3270 session behind it, as a 3174 drives a CUT
// display [documented: 3174 behaviour; the coax command set].
//
//   TN3270 host <-> tn3270::Client (3270 data stream) <-> CutController
//                                     <-> CoaxHost line <-> terminal
//
// The controller owns the 3270 presentation space (the session's engine)
// and keeps the terminal's buffer equal to it: it identifies the terminal
// (terminal ID: screen model; feature IDs: the extended attribute buffer),
// writes only what changed (Load Address Counter + Write Data, or EAB
// Write Alternate for character and extended attribute together),
// translates the host's EBCDIC into the terminal's display code, draws the
// status line (addresses 0-79) and leaves the address counter at the
// cursor, which a CUT terminal shows there. It polls for keystrokes, which
// arrive as the keyboard's scan-code set 3 bytes, and turns them into 3270
// operator actions by the 3270 legends of the 122-key keyboard (Attn,
// Clear, PA1-PA3, Erase EOF, ...; the typing keys through the workstation
// controller's character table).
//
// The session follows the terminal (SessionCycle): it is opened again with
// a growing wait when it ends at the host's side, and a terminal that is
// reset, switched off or restarted meets a new one (a new sign-on).
#pragma once

#include "host/host_config.hpp"
#include "host/session_cycle.hpp"
#include "host/twinax/wsc/keyboard_map.hpp"
#include "machine/coax_port.hpp"
#include "tn3270/client.hpp"

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace em34xx {

// One operator action from the keyboard, in 3270 terms.
struct CoaxKey {
    enum class Kind { None, Character, Key, Aid, Attn, SysReq };
    Kind kind = Kind::None;
    uint8_t ebcdic = 0;               // Character
    tn3270::Key key = tn3270::Key::Reset;   // Key
    uint8_t aid = 0;                  // Aid (tn3270::Aid or pf_aid())
    uint8_t position = 0;             // the set-3 key position, for logs
};

class CutController : public CoaxHost {
public:
    // A new, unstarted client for each session, with the identified
    // terminal type and alternate screen size.
    using ClientFactory = std::function<std::unique_ptr<tn3270::Client>(const TelnetConfig&, int, int)>;

    // `make` null runs the controller without a host (the terminal is
    // identified and shown a blank screen). `cfg` is the session's endpoint,
    // for the status.
    explicit CutController(ClientFactory make, TelnetConfig cfg = TelnetConfig(),
                           SessionCycleOptions cycle = SessionCycleOptions(),
                           std::string default_type = tn3270::Client::kDefaultTerminalType);
    ~CutController() override;

    const char* kind() const override { return "tn3270"; }
    bool bridges_sessions() const override { return bool(make_); }
    void advance(uint64_t emu_ns) override;
    void terminal_reset() override;
    bool disconnect_station(unsigned address) override;
    std::string describe() const override;
    std::vector<LineSessionStatus> session_status() const override;
    PasteFeedback paste_feedback() const override;
    bool qcmd_panel(QcmdPanel& out) const override;
    unsigned sessions_started() const { return cycle_.sessions_started(); }

    void from_terminal(const CoaxMessage& msg) override;
    bool to_terminal(CoaxMessage& out) override;
    void no_response() override;

    // The terminal as identified (tests, monitor).
    bool terminal_ready() const { return phase_ == Phase::Running; }
    int rows() const { return rows_; }
    bool has_eab() const { return eab_; }
    bool has_eab_colour() const { return eab_colour_; }

    // One key byte from a poll response -> an operator action; false when
    // the byte only changes state (a break prefix, a shift key, a break).
    // The 3483 sends its keyboard's scan-code set 3 bytes unchanged: a
    // make code, or F0 and the make code for a break [observed].
    bool decode_key(uint8_t code, CoaxKey& out);
    const wsc::KeyboardMap& keyboard() const { return keys_; }

private:
    enum class Phase { Probe, Resetting, Identify, Running };
    enum class Sent { None, Poll, PollAck, Reset, TerminalId, FeatureId, Other };

    void queue(CoaxMessage msg, Sent kind = Sent::Other) { out_.push_back({std::move(msg), kind}); }
    void start_identify();
    void on_line();
    void restart();
    SessionPhase phase() const;
    void open_session();
    void close_session();
    void keystroke(uint8_t code);
    void paint();
    void paint_status();
    int screen_address(int addr) const;
    uint8_t display_byte(int addr) const;
    uint8_t eab_byte(int addr) const;

    ClientFactory make_;
    TelnetConfig cfg_;
    std::string default_type_;
    std::unique_ptr<tn3270::Client> session_;
    SessionCycle cycle_;
    bool held_ = false;             // closed until the terminal is reset
    // Shift, Alt and Caps Lock state, and the typing keys' characters.
    wsc::KeyboardMap keys_{0x82};
    PasteFeedback paste_feedback_;
    bool break_next_ = false;       // F0 seen: the next code is a break
    Phase phase_ = Phase::Probe;
    struct Pending {
        CoaxMessage msg;
        Sent kind;
    };
    std::deque<Pending> out_;
    Sent in_flight_ = Sent::None;
    bool waiting_ = false;          // a transmission is out, its outcome not yet reported
    uint64_t now_ = 0;
    bool probe_seen_ = false;      // the terminal answered a probe poll
    uint64_t probe_since_ = 0;     // since then (emulated ns)
    uint64_t next_poll_ = 0;
    unsigned silent_ = 0;           // transmissions in a row without an answer
    int feature_addr_ = 2;          // READ FEATURE ID probe in progress
    int model_ = 2, rows_ = 24, cols_ = 80;
    bool eab_ = false, eab_colour_ = false;
    // What the terminal's buffer holds (address 0 = status line).
    std::vector<uint8_t> shown_, shown_eab_;
    uint64_t painted_gen_ = ~0ull;
    int shown_cursor_ = -1;
    std::string status_;
};

} // namespace em34xx
