// SPDX-License-Identifier: GPL-3.0-or-later
#include "hw/twinax_engine.hpp"

#include "bus/bus.hpp"
#include "util/log.hpp"
#include "util/strings.hpp"

#include <stdexcept>

namespace em34xx {

namespace {
// Longest wait of hold_late_command(), in the terminal's time; the firmware
// was through within 12 ms of an Activate Write in every trace.
constexpr uint64_t kHoldLimitMs = 20;
} // namespace

// ---------------------------------------------------------------------------
// Engine

TwinaxEngine::TwinaxEngine(Bus& bus, unsigned channels, uint64_t clock_hz, const TwinaxEngineLayout& layout)
    : Device("twinax"), bus_(bus), layout_(layout), ch_(channels), clock_hz_(clock_hz ? clock_hz : 8000000),
      bit_cycles_(clock_hz_ / 1000000 ? clock_hz_ / 1000000 : 1) {
    if (channels == 0) throw std::invalid_argument("twinax engine needs at least one channel");
}

uint64_t TwinaxEngine::message_cycles(size_t frames) const {
    // Bit sync and code-violation preamble (about 8 bit times), then 16 bit
    // cells per frame at 1 Mbit/s.
    return bit_cycles_ * (8 + 16 * uint64_t(frames));
}

uint8_t TwinaxEngine::ram(uint32_t a) const { return bus_.peek8(a & 0xFFFF); }
void TwinaxEngine::set_ram(uint32_t a, uint8_t v) { bus_.poke8(a & 0xFFFF, v); }

void TwinaxEngine::raise(unsigned ch, uint8_t bits) {
    if (raise_) raise_(ch, bits);
}

uint8_t TwinaxEngine::pending(unsigned ch) const { return pending_ ? uint8_t(pending_(ch) & 0x7F) : 0; }

void TwinaxEngine::write_control(unsigned ch, uint8_t v) {
    Channel& c = ch_.at(ch);
    if (v & 0x80) c.busy = c.write_open = false;
    if (v & 0x10) {
        c.new_byte2 = true;
    }
}

uint8_t TwinaxEngine::read_control(unsigned ch) const {
    // Bit 3 would show a program still running; programs run to completion
    // between CPU accesses here.
    return ch_.at(ch).busy ? 0x80 : 0x00;
}

void TwinaxEngine::reset() {
    for (Channel& c : ch_) c = Channel{};
    reg_.fill(0);
    running_ = false;
    wrap_ = false;
    latch_ = 0;
    now_ = 0;
    host_ns_base_ = host_ns_;
    line_ = LineState::Idle;
    line_until_ = 0;
    next_host_check_ = 0;
    in_flight_.clear();
    response_.clear();
}

TwinaxMessage TwinaxEngine::poll_response(unsigned ch, uint8_t cmd) {
    Channel& c = ch_[ch];
    if (cmd & 0x40) c.lpe = false;   // poll modifier: reset line parity error
    // A new response level goes out on a poll with ACK (bit 5) only. Without
    // it the former response is sent again: the old level and the old byte 2
    // [doc PAI 2.4.3.1.6]. A 5362 looks at the level on its polls with ACK:
    // two flips between those looked to it like none, and it dropped the
    // station [observed]. Loop-back flips on any poll, as the self-test's.
    if (c.new_byte2 && (wrap_ || (cmd & 0x20))) {
        c.level = !c.level;
        c.new_byte2 = false;
        c.held = true;
        c.carried = false;
        c.acked = false;
    }
    const bool busy = c.busy || pending(ch) != 0;
    // A byte the firmware posts (control bit 4) goes out until the
    // controller acknowledges a response that carried it: ACK (bit 5) in a
    // poll confirms the previous response, so a response the controller
    // threw away (line parity error, exception) or never received is not
    // acknowledged and the byte goes out again. After that the station
    // answers 00 at the same level while the register still holds that
    // byte [hypothesis]. The firmware clears the byte itself, but only some
    // 100 ms later [observed, 3487 firmware], and the 2661's code takes
    // every non-zero byte it is handed as a keystroke: polled faster than
    // that, it took one key dozens of times [observed]. A byte the firmware
    // writes without posting it, once the posted one has gone out, reads as
    // the register holds it; one written after a post but before the poll
    // that first sends it is the posted byte, since the poll program loads
    // the register only when that poll arrives. Loop-back reads the
    // register as it is. So does a printer session: the 3477 and 3487
    // firmware post its status (10, print complete) about every other poll
    // while it holds [observed], and a printer's byte 2 is a status, not a
    // keystroke [doc PAI 3.5.1.1.2]; under the rule above it read 10 and 00
    // by turns. A printer session is one whose poll loads register 5 with
    // bit 0 set: 0B for the 3477's printer on the second channel, 43 for the
    // 3487's on the third; every display session seen loads it clear (02,
    // 06, and 0A for the 3477's second display) [observed; that bit 0 means
    // "printer" is a hypothesis].
    //
    // Byte 2 from register 7 (channel 0), 8 (channel 1) or 0A (the third
    // channel: its poll program loads 2002A [observed]).
    const uint8_t byte2 = reg_[ch == 2 ? 0x0A : 7 + ch];
    const bool printer = (reg_[5] & 0x01) != 0;
    if ((cmd & 0x20) && c.carried) {
        c.held = false;
        c.acked = true;
        c.acked_byte = c.carried_byte;
    }
    c.carried = false;
    const bool former = c.new_byte2 && !printer;   // still waiting for a poll with ACK
    if (!former && c.acked && byte2 != c.acked_byte) c.acked = false;   // changed without a post
    const uint8_t sent2 = former ? (c.acked ? uint8_t(0) : c.last_byte2) : wrap_ || !c.acked ? byte2 : uint8_t(0);
    c.last_byte2 = sent2;
    // Bit 5 alternates in loop-back, where the firmware's self-test needs it
    // to. On the line it stays clear: a 2661 takes a changed status as news,
    // and with the bit flipping it found the station over and over and never
    // sent the code patch (docs/twinax-link.md) [hypothesis].
    const bool toggle = wrap_ && c.toggle;
    const uint8_t status = uint8_t((busy ? 0x80 : 0) | (c.lpe ? 0x40 : 0) | (toggle ? 0x20 : 0) |
                                   (reg_[6] & 0x1E) | (c.level ? 0x01 : 0));
    c.toggle = !c.toggle;
    ++c.polls;
    TwinaxMessage resp;
    // Two frames when register 5 (descriptor +A) has bit 2 or 3, or on a
    // three-channel board bit 6 too: the 3486 family's printer on the third
    // channel answers with 43 there [observed; the loop-back test's
    // two-frame values are 06, 0B and 42].
    const uint8_t two_frames = ch_.size() > 2 ? 0x4C : 0x0C;
    if (reg_[5] & two_frames) {
        resp.push_back(TwinaxFrame{status, c.address});
        resp.push_back(TwinaxFrame{sent2, 7});
        if (c.held && !wrap_ && !printer) {
            c.carried = true;
            c.carried_byte = sent2;
        }
    } else {
        resp.push_back(TwinaxFrame{status, 7});
    }
    // The event tells the firmware that byte 2 was taken, and it loads the
    // next one: not while the byte it posted still waits.
    if (!former) raise(ch, kEvent);
    return resp;
}

TwinaxMessage TwinaxEngine::run_program(unsigned ch, const TwinaxMessage& msg, uint8_t cls) {
    Channel& c = ch_[ch];
    const unsigned prog = cls >> 6;
    const uint32_t base =
        (ch == 2 ? layout_.third_programs : layout_.programs + layout_.program_stride * ch) + 32 * prog;
    uint8_t acc = 0;
    bool queue_mode = false;
    TwinaxMessage resp;
    for (unsigned pc = 0; pc < 32; ++pc) {
        const uint8_t op = ram(base + pc);
        const unsigned lo = op & 0x0F;
        switch (op >> 4) {
        case 0x2: reg_[lo] = acc; continue;
        case 0x3: set_ram(desc(ch, lo), acc); continue;
        case 0x4: acc = reg_[lo]; continue;
        case 0x5: acc = ram(desc(ch, lo)); continue;
        case 0x8:
        case 0x9:
            if ((op & 0x08) && acc == 0) {   // activate not armed
                raise(ch, kInvalidActivate);
                return resp;
            }
            if (op & 0x02) queue_mode = true;
            if (op & 0x10) raise(ch, kActivateDone);
            if (op & 0x04) return resp;   // end
            continue;
        case 0xA: {
            uint16_t addr = uint16_t(reg_[0] | (reg_[1] << 8));
            uint16_t count = uint16_t(reg_[2] | (reg_[3] << 8));
            if (op & 0x02) {   // line -> RAM
                bool overrun = false;
                for (size_t i = queue_mode ? 0 : 1; i < msg.size(); ++i) {
                    if (count == 0) {
                        overrun = true;
                        break;
                    }
                    set_ram(addr++, msg[i].data);
                    --count;
                }
                // The receiver reports the end of the message (the frame
                // addressed 7, or the only frame) whatever the mover's mode:
                // after an Activate Write it is this status, not activate
                // complete, that has the firmware reset its queue and drop
                // busy.
                if (overrun) raise(ch, kOverrun);
                if (queue_mode) {
                    raise(ch, kQueued | kEndOfMessage);
                    ++c.queued;
                    c.write_open = false;
                } else {
                    raise(ch, kEndOfMessage);
                    ++c.activates;
                    c.write_open = true;
                }
            }
            if (op & 0x01) {   // RAM -> line
                for (; count; --count) resp.push_back(TwinaxFrame{ram(addr++), c.address});
                if (!resp.empty()) resp.back().address = 7;
                ++c.activates;
            }
            reg_[0] = uint8_t(addr);
            reg_[1] = uint8_t(addr >> 8);
            reg_[2] = uint8_t(count);
            reg_[3] = uint8_t(count >> 8);
            // Receiving leaves the station busy until the firmware has taken
            // the data and writes control bit 7. Sending does not: the
            // firmware never writes that bit after an Activate Read
            // [observed, 3477 and 3487 firmware], and a controller that waits
            // for not-busy before its next command (the 2661's code does)
            // would wait out its limit after every read [observed, 3487, with
            // busy set here].
            if (op & 0x02) c.busy = true;
            continue;
        }
        case 0xC:
            // Start the response. For the poll class it is the status
            // response; otherwise the frames come from the transmit mover.
            if (prog == 2) resp = poll_response(ch, msg.front().data);
            continue;
        default:
            if (!warned_opcode_) {
                LOG_WARN("twinax", "channel %u program %u: unknown opcode %02X at +%u; program stopped", ch, prog,
                         op, pc);
                warned_opcode_ = true;
            }
            return resp;
        }
    }
    return resp;
}

TwinaxMessage TwinaxEngine::receive(const TwinaxMessage& msg, bool bad_parity) {
    if (msg.empty()) return {};
    const uint8_t station = msg.front().address;
    for (unsigned ch = 0; ch < ch_.size(); ++ch) {
        Channel& c = ch_[ch];
        if (!c.enabled || c.address != station) continue;
        if (bad_parity) {
            c.lpe = true;
            raise(ch, kLineError);
            return {};
        }
        const uint8_t cls = ram(layout_.class_table + (msg.front().data & 0x1F));
        // After a parity error only polls are accepted until one resets it.
        if (c.lpe && (cls >> 6) != 2) return {};
        return run_program(ch, msg, cls);
    }
    return {};
}

void TwinaxEngine::inject(const TwinaxMessage& msg, bool bad_parity) {
    for (const TwinaxFrame& f : msg) latch_ = f.data;
    const TwinaxMessage resp = receive(msg, bad_parity);
    for (const TwinaxFrame& f : resp) latch_ = f.data;
    LOG_DEBUG("twinax", "loopback: %s%s -> %s", format_twinax_message(msg).c_str(),
              bad_parity ? " (bad parity)" : "", resp.empty() ? "no response" : format_twinax_message(resp).c_str());
}

// TEMPORARY, for hosts without cable timing (TwinaxHost::untimed) only.
//
// After an Activate Write the controller may send its next queue load at
// once, without waiting for not-busy [doc PAI 2.7]. A 5362 does so some
// 170 us after the data, while the firmware has "activate done" (04) still
// to serve, and the load is then executed after it [observed, 3487]. Later,
// between serving 04 and dropping busy, the firmware resets its command
// queue and acknowledges "command queued" with it, so a load that comes then
// is lost [observed]. A controller on a byte stream gets there when its
// process is held up while the terminal's clock runs on. The remote host
// waits for the load (docs/twinax-link.md); this catches one still later.
//
// Such a load waits until the firmware is through: busy dropped, and the
// queue program, whose first byte it replaces by "end" (84) meanwhile, put
// back. What the real adapter does with a command in that window is not
// known; the firmware's reset loop tests busy again after dropping it, as if
// a message coming in could hold it up [hypothesis].
bool TwinaxEngine::hold_late_command() const {
    if (!untimed_ || !running_ || wrap_ || in_flight_.empty()) return false;
    if (now_ >= line_until_ + clock_hz_ / 1000 * kHoldLimitMs) return false;
    for (unsigned ch = 0; ch < ch_.size(); ++ch) {
        const Channel& c = ch_[ch];
        if (!c.enabled || c.address != in_flight_.front().address) continue;
        if ((ram(layout_.class_table + (in_flight_.front().data & 0x1F)) >> 6) == 2) return false;   // a poll
        const uint32_t queue_program = ch == 2 ? layout_.third_programs : layout_.programs + layout_.program_stride * ch;
        return (c.write_open && !(pending(ch) & kActivateDone)) || ram(queue_program) == 0x84;
    }
    return false;
}

void TwinaxEngine::tick(uint64_t cycles) {
    now_ += cycles;
    switch (line_) {
    case LineState::Idle: {
        if (now_ < next_host_check_) return;
        next_host_check_ = now_ + bit_cycles_ * 20;
        // The controller is an independent device on the cable: its clock
        // runs and it transmits whether or not this terminal's receiver is
        // enabled. A held receiver (or one switched to internal loopback)
        // simply does not answer; see the Receiving state.
        TwinaxHost* h = host();
        if (!h) return;
        host_ns_ = host_ns_base_ + (now_ / clock_hz_) * 1000000000ull +
                   (now_ % clock_hz_) * 1000000000ull / clock_hz_;
        h->advance(host_ns_);
        TwinaxMessage m;
        if (!h->to_station(m)) return;
        if (m.empty()) {
            h->no_response();
            return;
        }
        ++host_messages_;
        in_flight_ = std::move(m);
        untimed_ = h->untimed();
        line_ = LineState::Receiving;
        line_until_ = now_ + message_cycles(in_flight_.size());
        return;
    }
    case LineState::Receiving: {
        if (now_ < line_until_ || hold_late_command()) return;
        response_ = (running_ && !wrap_) ? receive(in_flight_, false) : TwinaxMessage{};
        LOG_DEBUG("twinax", "line: %s -> %s", format_twinax_message(in_flight_).c_str(),
                  response_.empty() ? "no response" : format_twinax_message(response_).c_str());
        if (response_.empty()) {
            if (TwinaxHost* h = host()) h->no_response();
            line_ = LineState::Idle;
        } else {
            line_ = LineState::Responding;
            line_until_ = now_ + turnaround_cycles() + message_cycles(response_.size());
        }
        return;
    }
    case LineState::Responding:
        if (now_ < line_until_) return;
        ++host_responses_;
        if (TwinaxHost* h = host()) h->from_station(response_);
        line_ = LineState::Idle;
        return;
    }
}

std::string TwinaxEngine::describe() const {
    static const char* const kLine[] = {"idle", "receiving", "responding"};
    std::string t = format("  engine %s%s, line %s, %llu message(s) from the controller, %llu response(s)\n",
                           running_ ? "running" : "held", wrap_ ? ", loopback" : "", kLine[int(line_)],
                           (unsigned long long)host_messages_, (unsigned long long)host_responses_);
    for (unsigned i = 0; i < ch_.size(); ++i) {
        const Channel& c = ch_[i];
        t += format("  channel %u: station %u %s, busy %d, lpe %d, level %d, polls %llu, queued %llu, "
                    "activates %llu\n",
                    i, c.address, c.enabled ? "enabled" : "disabled", c.busy, c.lpe, c.level,
                    (unsigned long long)c.polls, (unsigned long long)c.queued, (unsigned long long)c.activates);
    }
    t += format("  loopback latch %02X\n", latch_);
    return t;
}

// ---------------------------------------------------------------------------
// 3477 register view

uint8_t TwinaxRegisters::twinax_read(uint32_t off) {
    switch (off) {
    case 0x00:
    case 0x01: return eng_.read_control(off);
    case 0x0B: return eng_.channels() > 2 ? eng_.read_control(2) : reg_[off];
    case 0x15: return misc_;
    case 0x2B: return eng_.loopback_latch();
    default: return off < reg_.size() ? reg_[off] : 0xFF;
    }
}

void TwinaxRegisters::twinax_write(uint32_t off, uint8_t v) {
    if (off < reg_.size()) reg_[off] = v;
    switch (off) {
    case 0x00:
    case 0x01: eng_.write_control(off, v); return;
    case 0x08:   // station addresses: channel 0 bits 0-2, channel 1 bits 3-5
        eng_.set_station_address(0, v & 7);
        eng_.set_station_address(1, (v >> 3) & 7);
        return;
    case 0x09:   // bit 1/2 = channel 0/1 enable, bit 7 = engine run
        eng_.set_channel_enabled(0, (v & 0x02) != 0);
        eng_.set_channel_enabled(1, (v & 0x04) != 0);
        eng_.set_running((v & 0x80) != 0);
        return;
    case 0x0B:   // third channel's control register
        if (eng_.channels() > 2) eng_.write_control(2, v);
        return;
    case 0x1A:   // third channel's station address
        if (eng_.channels() > 2) eng_.set_station_address(2, v & 7);
        return;
    case 0x1B:   // bit 0 = third channel enable [hypothesis]; bits 1-2 are written set, meaning unknown
        if (eng_.channels() > 2) eng_.set_channel_enabled(2, (v & 0x01) != 0);
        return;
    case 0x15:
        // Bit 6 = loopback; bits 3/2 = path; bit 4 = force a parity error;
        // bit 7 = start the transmit DMA. In loopback, each write sends the
        // frame generator's message.
        misc_ = v;
        eng_.set_wrap((v & 0x40) != 0);
        if ((v & 0x40) && (v & 0x0C) && eng_.running()) transmit((v & 0x80) || (reg_[0x25] & 0x20), (v & 0x10) != 0);
        return;
    default: return;
    }
}

void TwinaxRegisters::transmit(bool dma, bool bad_parity) {
    TwinaxMessage msg;
    const uint8_t station = reg_[0x24] & 7;
    if (dma) {
        uint16_t addr = uint16_t(reg_[0x20] | (reg_[0x21] << 8));
        const unsigned count = unsigned(reg_[0x22] | (reg_[0x23] << 8));
        for (unsigned i = 0; i < count && i < 0x1000; ++i) msg.push_back(TwinaxFrame{eng_.dma_read(addr++), station});
        if (msg.size() > 1) msg.back().address = 7;
    } else {
        msg.push_back(TwinaxFrame{reg_[0x26], station});
        // Two frames: bit 2 or 3, and on a three-channel engine bit 6, as
        // the 3486 firmware writes it for its third channel [hypothesis for
        // all three].
        const uint8_t two_frames = eng_.channels() > 2 ? 0x4C : 0x0C;
        if (reg_[0x25] & two_frames) msg.push_back(TwinaxFrame{reg_[0x27], 7});
    }
    if (!msg.empty()) eng_.inject(msg, bad_parity);
}

void TwinaxRegisters::reset() {
    reg_.fill(0);
    misc_ = 0;
}

std::string TwinaxRegisters::describe() const {
    return format("  station addresses %02X, channel control %02X, test %02X, frame regs %02X %02X %02X %02X %02X\n",
                  reg_[0x08], reg_[0x09], misc_, reg_[0x24], reg_[0x25], reg_[0x26], reg_[0x27], reg_[0x28]);
}

} // namespace em34xx
