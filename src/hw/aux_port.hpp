// SPDX-License-Identifier: GPL-3.0-or-later
// Second keyboard-style serial port of the 3486 family (display page
// registers 20144-20146, interrupt enable 20007 bit 1). It takes a pointing
// device: a PS/2 mouse or a light pen [observed by a unit's owner]. See
// docs/bringup-3486.md.
//
// Same shift-register design as the keyboard interface (keyboard_if.hpp):
//   20144 W  byte to send; R  last byte received
//   20145 W  line control: bit 0 = line held, bit 1 = clock. While the line
//            is held, each 0->1 transition of bit 1 clocks the register by
//            hand; after 11 clocks the byte written to 20144 has looped back
//            into the receive side and the port interrupts [observed: POST's
//            wrap test]
//   20145 R  bit 0 = received odd-parity bit, bit 1 = busy sending, bit 2 =
//            byte received, as on the keyboard port [observed: the
//            firmware's receive handler]; bit 7 selects the board's
//            interrupt layout and reads 0 here [hypothesis]
//   20146 W  clear the receive status and the interrupt
// With the line released a byte written to 20144 is sent to the device, and
// the device may send. As on the keyboard port, the end of a transmission
// interrupts like a received byte [hypothesis: observed for the keyboard
// port only]. Without a device nothing answers, as with an empty jack. A
// PS/2 mouse can be attached (input/ps2_mouse.hpp).
#pragma once

#include "bus/device.hpp"
#include "input/pointer_follow.hpp"
#include "input/ps2_mouse.hpp"
#include "machine/peripherals.hpp"

#include <cstdint>
#include <functional>
#include <string>

namespace em34xx {

class GateArrayInterrupts;

class AuxPort : public Device, public PointerSink {
public:
    // About 11 bits at the device's 10-16.7 kHz clock.
    static constexpr unsigned kByteTimeUs = 1000;

    explicit AuxPort(uint64_t clock_hz = 7500000)
        : Device("aux-port"),
          clock_hz_(clock_hz ? clock_hz : 1000000),
          byte_cycles_(clock_hz_ * kByteTimeUs / 1000000) {}

    // Plug a mouse in (before power-on) or leave the jack empty.
    void attach_mouse(bool on) { has_mouse_ = on; }
    bool has_mouse() const { return has_mouse_; }
    Ps2Mouse& mouse() { return mouse_; }
    void pointer_event(int dx, int dy, unsigned buttons) override;
    void pointer_at(double fx, double fy, unsigned buttons) override;
    // The host's pointer left the screen: the terminal's pointer is parked in
    // the bottom right cell of the main window until it comes back [design:
    // the firmware always draws its pointer (observed: it stays after a pause
    // and a keystroke), and parked on a block cursor the two cancel out].
    void pointer_left() override;
    // The screen's size in cells, for pointer_at (the display's geometry).
    void set_screen_cells(std::function<ScreenCells()> f) { screen_cells_ = std::move(f); }

    void connect(GateArrayInterrupts* ic) { ic_ = ic; }

    // Register access; reg 0 = 20144, 1 = 20145, 2 = 20146.
    uint8_t read(unsigned reg) const;
    void write(unsigned reg, uint8_t value);

    void reset() override;
    void tick(uint64_t cycles) override;
    std::string describe() const override;

private:
    GateArrayInterrupts* ic_ = nullptr;
    uint8_t ctl_ = 0x03;
    uint8_t tx_ = 0;
    bool tx_loaded_ = false;
    unsigned wrap_clocks_ = 0;
    uint8_t rx_ = 0;
    bool rx_full_ = false;
    bool rx_parity_ = false;
    uint64_t wrapped_ = 0;

    bool has_mouse_ = false;
    Ps2Mouse mouse_;
    PointerFollower follower_;
    bool parked_ = true;          // not following the host's pointer
    bool park_pending_ = true;    // parked_, and not moved there yet
    // Following, but the firmware was not taking movement when the host's
    // pointer last moved: go to follow_fx_, follow_fy_ once it is.
    bool follow_pending_ = false;
    double follow_fx_ = 0, follow_fy_ = 0;
    uint64_t mouse_resets_ = 0;   // as last seen
    // Reporting has been on this long (cycles, saturating). The firmware
    // takes no movement for a while after it enables reporting: the pointer
    // is neither parked nor moved to the host's before kMoveAfterEnableMs
    // [observed: a park sent at once left the pointer off the screen; one
    // sent once the station is on line works. Movement sent earlier while
    // the host's pointer was over the screen left the follower's estimate
    // wrong, so the pointer stayed off by that much until it was parked].
    static constexpr uint64_t kMoveAfterEnableMs = 2000;
    uint64_t reporting_cycles_ = 0;
    bool takes_movement() const;
    void park();
    void follow(unsigned buttons);
    std::function<ScreenCells()> screen_cells_;
    uint64_t clock_hz_;
    uint64_t byte_cycles_;
    uint64_t sample_left_ = 0;   // cycles until the mouse's next report
    uint64_t tx_left_ = 0;     // cycles until the byte reaches the device
    bool tx_done_ = false;     // transmit-complete interrupt pending
    uint64_t rx_left_ = 0;     // cycles until the device's next byte arrives
    bool rx_active_ = false;
    uint64_t sent_ = 0, received_ = 0;
};

} // namespace em34xx
