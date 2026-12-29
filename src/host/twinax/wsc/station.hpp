// SPDX-License-Identifier: GPL-3.0-or-later
// One station address on the cable: the per-station state machine of the
// virtual workstation controller (layer c, driven by the link scheduler,
// layer d). See docs/twinax-bridge.md.
//
//   Absent --response--> PowerOn --Set Mode--> Identify --reads--> Init --> Online
//      ^                                                                     |
//      +------ no response / busy timeout ------- Recover <-- exception/LPE -+
//
// A station runs one operation at a time: a message out, then the matching
// response (poll, Activate Read) or the link device's no_response() (queue
// loads and Activate Write, which the station does not answer).
#pragma once

#include "host/host_config.hpp"
#include "host/twinax/twinax_link.hpp"
#include "host/twinax/wsc/keyboard_map.hpp"
#include "host/twinax/wsc/screen_writer.hpp"
#include "host/twinax/wsc/session_port.hpp"

#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <vector>

namespace em34xx {
namespace wsc {

enum class StationState { Absent, PowerOn, Identify, Init, Online, Recover };
const char* station_state_name(StationState s);

// All in emulated nanoseconds.
struct WscTiming {
    uint64_t idle_poll_ns = 25'000'000;      // per online station
    uint64_t absent_probe_ns = 500'000'000;  // per absent address
    uint64_t busy_repoll_ns = 200'000;       // while waiting for not busy
    // Busy this long, the station is treated as failed. A printer may stay
    // busy up to 8.16 s after a command [doc PAI 3.8]; a 3486/3487's
    // display, which shares the terminal's processor with its printer port,
    // stays busy past 50 ms while the terminal formats print data
    // [observed: lost every few seconds while printing with 50 ms].
    uint64_t busy_timeout_ns = 8'160'000'000ULL;
    unsigned no_response_limit = 3;          // consecutive misses before Absent
    size_t printer_chunk = 256;              // SCS bytes per Activate Write [hyp]
    // After a chunk, the printer's status is not trusted for this long: a
    // 3487 raises "receive buffers full" about 47 ms after the chunk that
    // fills its buffers, and a chunk sent before then is lost [observed].
    uint64_t printer_settle_ns = 100'000'000;
    // Between the pointer record's read command and its Activate Read: time
    // for the terminal to take the command, without a poll [obs: an
    // Activate Read sent at once is not answered].
    uint64_t pointer_read_ns = 2'000'000;
};

struct StationCounters {
    uint64_t polls = 0;
    uint64_t messages = 0;
    uint64_t no_responses = 0;
    uint64_t keys = 0;
    uint64_t pointer_events = 0;
    uint64_t exceptions = 0;
    uint64_t parity_errors = 0;
    uint64_t discoveries = 0;
    uint64_t steps = 0;
};

class Station {
public:
    Station(const StationConfig& cfg, const WscTiming& timing);

    void attach_display(DisplaySessionPort* port) { display_ = port; }
    void attach_printer(PrinterSessionPort* port) { printer_ = port; }

    // The controller end of this station's cable. Unplugged, the station is
    // never polled and nothing is sent to it, as if no controller were on
    // the line; plugging it in starts from Absent, so the terminal goes
    // through the full power-on/discovery handshake again. Plugged by
    // default; the TN5250 bridge plugs a station only while its TN5250
    // session is connected.
    void set_plugged(bool on, uint64_t now);
    bool plugged() const { return plugged_; }

    // Scheduler side.
    void pump() { if (display_) display_->pump(); }
    bool due(uint64_t now) const;
    void next_message(uint64_t now, TwinaxMessage& out);
    void on_response(const TwinaxMessage& msg, uint64_t now);
    void on_no_response(uint64_t now);

    uint8_t address() const { return uint8_t(cfg_.address); }
    StationType configured_type() const { return cfg_.type; }
    StationState state() const { return state_; }
    const StationIdentity& identity() const { return id_; }
    const DeviceMirror& mirror() const { return mirror_; }
    const StationCounters& counters() const { return counters_; }
    bool paste_modifiers_clear() const {
        return !keymap_.shift() && !keymap_.alt() && !keymap_.caps_lock() && !keymap_.cmd_pending();
    }
    bool type_mismatch() const { return type_mismatch_; }
    std::string describe() const;

private:
    enum class OpKind { Load, WaitReady, ActivateRead, ActivateWrite, Call };
    enum class Expect { Nothing, PollStatus, ReadData };
    struct Op {
        OpKind kind = OpKind::Call;
        std::vector<uint8_t> bytes;   // Load bytes / Activate Write payload
        std::function<void(const std::vector<uint8_t>&)> on_data;   // ActivateRead
        std::function<void()> call;
        int group = 0;                // optional group: an exception skips it
        uint64_t pause_ns = 0;        // Load: wait this long before the next operation
    };

    void enter(StationState s, uint64_t now);
    void lose(uint64_t now, const char* why);
    void begin_discovery(uint8_t first_status, bool two_frames, uint64_t now);
    void queue_identify();
    void queue_init();
    void queue_read(std::vector<uint8_t> load, std::function<void(const std::vector<uint8_t>&)> cb,
                    int group);
    void queue_step(Step step);
    void plan_online_work(uint64_t now);
    void recover(uint8_t status, uint64_t now);
    bool handle_status(uint8_t status, bool two_frames, uint8_t byte2, uint64_t now);
    void handle_byte2(uint8_t level, uint8_t byte2);
    void queue_pointer_read();
    void handle_pointer_record(const std::vector<uint8_t>& d);
    void op_done(uint64_t now);
    FlushOptions flush_options() const;
    bool poll_soon() { const bool p = poll_soon_; poll_soon_ = false; return p; }

    StationConfig cfg_;
    WscTiming timing_;
    DisplaySessionPort* display_ = nullptr;
    PrinterSessionPort* printer_ = nullptr;

    bool plugged_ = true;
    StationState state_ = StationState::Absent;
    StationIdentity id_;
    bool type_mismatch_ = false;
    DeviceMirror mirror_;
    KeyboardMap keymap_;
    StationCounters counters_;

    std::deque<Op> ops_;
    Expect expect_ = Expect::Nothing;
    uint64_t ready_at_ = 0;          // earliest time for the next message
    uint64_t wait_started_ = 0;      // WaitReady start
    bool waiting_ = false;
    bool reset_lpe_ = false;         // next poll resets the line parity error
    bool ack_ = true;                // next poll acknowledges the last response: off after one thrown away
    unsigned misses_ = 0;            // consecutive no-responses
    int level_ = -1;                 // last response level (-1 = none yet)
    int printer_status_ = -1;
    std::vector<uint8_t> print_data_;   // SCS being sent to the printer
    size_t print_pos_ = 0;
    uint64_t print_sent_ns_ = 0;   // when the last chunk was queued
    bool print_sent_ = false;
    uint64_t print_gen_ = 0;       // bumped when unsent data is dropped
    bool print_error_ = false;     // the printer reports invalid SCS or Cancel
    bool print_clear_ = false;     // a Clear command is to go
    uint64_t flushed_generation_ = ~uint64_t(0);
    bool announced_ = false;         // device_ready() was sent to the session
    bool poll_soon_ = false;         // a key arrived: poll again without waiting
    bool pointer_enabled_ = false;   // pointer reporting was switched on at Init
    bool pointer_pending_ = false;   // outstanding status seen: read the pointer record
    StationState resume_state_ = StationState::Online;   // after Recover
};

} // namespace wsc
} // namespace em34xx
