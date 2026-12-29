// SPDX-License-Identifier: GPL-3.0-or-later
#include "hw/aux_port.hpp"

#include "hw/system_gate_array.hpp"
#include "util/log.hpp"
#include "util/strings.hpp"

namespace em34xx {

namespace {
constexpr uint8_t kHold = 0x01;
constexpr uint8_t kClock = 0x02;
constexpr unsigned kWrapBits = 11;   // start, 8 data, parity, stop

// Odd parity: the parity bit makes the total number of ones odd.
bool odd_parity_bit(uint8_t b) {
    int n = 0;
    for (int i = 0; i < 8; ++i) n += (b >> i) & 1;
    return (n & 1) == 0;
}
} // namespace

void AuxPort::reset() {
    ctl_ = kHold | kClock;
    tx_ = 0;
    tx_loaded_ = false;
    wrap_clocks_ = 0;
    rx_ = 0;
    rx_full_ = false;
    rx_parity_ = false;
    tx_left_ = 0;
    tx_done_ = false;
    rx_left_ = 0;
    rx_active_ = false;
    if (ic_) ic_->lower(GateArrayInterrupts::Source::Aux);
    if (has_mouse_) mouse_.power_on();
    follower_.lost();
    parked_ = true;
    park_pending_ = true;
    follow_pending_ = false;
    reporting_cycles_ = 0;
    sample_left_ = 0;
}

uint8_t AuxPort::read(unsigned reg) const {
    switch (reg) {
    case 0: return rx_;
    case 1: return uint8_t((rx_parity_ ? 0x01 : 0) | (tx_left_ ? 0x02 : 0) | (rx_full_ ? 0x04 : 0));
    default: return 0xFF;
    }
}

void AuxPort::write(unsigned reg, uint8_t v) {
    switch (reg) {
    case 0:
        tx_ = v;
        tx_loaded_ = true;
        wrap_clocks_ = 0;
        break;
    case 1: {
        const uint8_t old = ctl_;
        ctl_ = uint8_t(v & 3);
        if ((ctl_ & kHold) && tx_left_) {
            // The host takes the line back while a byte is on its way: the
            // device never sees it [hypothesis; observed need: the firmware
            // starts its reset this way while an earlier byte is still
            // going out, and then reads "not busy"].
            LOG_DEBUG("aux", "host -> %02X abandoned (line held)", tx_);
            tx_left_ = 0;
        }
        if ((old & kHold) && !(ctl_ & kHold) && (ctl_ & kClock) && tx_loaded_ && !tx_left_) {
            // Line released with a byte waiting: the host sends first.
            tx_loaded_ = false;
            if (has_mouse_) {
                tx_left_ = byte_cycles_ ? byte_cycles_ : 1;
                rx_active_ = false;
            } else {
                LOG_DEBUG("aux", "host -> %02X, no device", tx_);
            }
        }
        if ((old & kHold) && (ctl_ & kHold) && !(old & kClock) && (ctl_ & kClock) && tx_loaded_ &&
            ++wrap_clocks_ >= kWrapBits) {
            tx_loaded_ = false;
            wrap_clocks_ = 0;
            rx_ = tx_;
            rx_parity_ = odd_parity_bit(rx_);
            rx_full_ = true;
            ++wrapped_;
            LOG_DEBUG("aux", "wrap: %02X looped back", rx_);
            if (ic_) ic_->raise(GateArrayInterrupts::Source::Aux);
        }
        break;
    }
    case 2:
        rx_full_ = false;
        tx_done_ = false;
        if (ic_) ic_->lower(GateArrayInterrupts::Source::Aux);
        break;
    default:
        break;
    }
}

void AuxPort::pointer_event(int dx, int dy, unsigned buttons) {
    if (!has_mouse_) return;
    if (dx || dy) follower_.lost();   // moved by other means: home next time
    mouse_.move(dx, dy, buttons);
}

void AuxPort::pointer_left() {
    parked_ = true;
    park_pending_ = true;   // at the next sample
    follow_pending_ = false;
}

bool AuxPort::takes_movement() const {
    return screen_cells_ && mouse_.reporting() && reporting_cycles_ >= clock_hz_ / 1000 * kMoveAfterEnableMs;
}

void AuxPort::park() {
    if (!takes_movement()) return;   // again at the next sample
    const ScreenCells s = screen_cells_();
    PointerFollower::Step step;
    if (!follower_.park(s, step)) return;
    mouse_.jump(step.home_dx, step.home_dy);
    park_pending_ = false;
}

void AuxPort::pointer_at(double fx, double fy, unsigned buttons) {
    if (!has_mouse_) return;
    // Back over the screen: straight from the parking cell (its position is
    // known, so no homing).
    parked_ = false;
    park_pending_ = false;
    follow_fx_ = fx;
    follow_fy_ = fy;
    if (!takes_movement()) {
        // Movement now would be lost, and the estimate with it: home and go
        // there once the firmware takes it (tick). Buttons go as they are.
        follower_.lost();
        follow_pending_ = true;
        mouse_.move(0, 0, buttons);
        return;
    }
    follow(buttons);
}

void AuxPort::follow(unsigned buttons) {
    follow_pending_ = false;
    PointerFollower::Step step;
    if (!follower_.follow(follow_fx_, follow_fy_, screen_cells_(), step)) {
        mouse_.move(0, 0, buttons);
        return;
    }
    if (step.home) mouse_.jump(step.home_dx, step.home_dy);
    mouse_.move(step.dx, step.dy, buttons);
}

void AuxPort::tick(uint64_t cycles) {
    if (!has_mouse_) return;
    if (!mouse_.reporting() || mouse_.resets() != mouse_resets_) reporting_cycles_ = 0;
    else if (reporting_cycles_ < UINT64_MAX - cycles) reporting_cycles_ += cycles;
    // The mouse's sample clock: a report a period at most (stream mode).
    const uint64_t period = clock_hz_ / mouse_.sample_rate();
    if (cycles >= sample_left_) {
        if (mouse_.resets() != mouse_resets_) {
            // The firmware reset the mouse: where it keeps the pointer now
            // is not known. Home it, and park it again if it is parked.
            mouse_resets_ = mouse_.resets();
            follower_.lost();
            if (parked_) park_pending_ = true;
            else follow_pending_ = true;   // back to the host's pointer
        }
        if (park_pending_) park();
        else if (follow_pending_ && takes_movement()) follow(mouse_.buttons());
        mouse_.sample();
        sample_left_ = period;
    } else {
        sample_left_ -= cycles;
    }
    if (tx_left_) {
        if (cycles < tx_left_) {
            tx_left_ -= cycles;
            return;
        }
        tx_left_ = 0;
        ++sent_;
        LOG_DEBUG("aux", "host -> mouse %02X", tx_);
        mouse_.host_write(tx_);
        // Transmission complete: the port interrupts, as the keyboard port
        // does (observed: the firmware flags the interrupt it expects after
        // a byte it sent and discards it).
        tx_done_ = true;
        if (ic_) ic_->raise(GateArrayInterrupts::Source::Aux);
        return;
    }
    // The device may send while the line is released and the previous byte
    // or transmit completion has been taken.
    if ((ctl_ & 3) != kClock || rx_full_ || tx_done_ || !mouse_.has_output()) {
        rx_active_ = false;
        return;
    }
    if (!rx_active_) {
        rx_active_ = true;
        rx_left_ = byte_cycles_;
    }
    if (cycles < rx_left_) {
        rx_left_ -= cycles;
        return;
    }
    rx_active_ = false;
    rx_ = mouse_.read_output();
    rx_parity_ = odd_parity_bit(rx_);
    rx_full_ = true;
    ++received_;
    LOG_DEBUG("aux", "mouse -> host %02X", rx_);
    if (ic_) ic_->raise(GateArrayInterrupts::Source::Aux);
}

std::string AuxPort::describe() const {
    std::string t = format("  control %02X, rx %02X%s, tx %02X%s, %llu byte(s) wrapped, %llu sent, %llu received\n",
                           ctl_, rx_, rx_full_ ? " (received)" : "", tx_, tx_loaded_ ? " (waiting)" : "",
                           (unsigned long long)wrapped_, (unsigned long long)sent_, (unsigned long long)received_);
    t += has_mouse_ ? "  " + mouse_.describe() + "\n" : std::string("  no device\n");
    return t;
}

} // namespace em34xx
