// SPDX-License-Identifier: GPL-3.0-or-later
// The boundary between the emulated terminal's Twinax hardware and whatever
// plays the controller (the primary station) on the other end of the cable.
//
//   firmware <-> [model-specific link device] <-> TwinaxHost <-> network/script
//
// This file fixes the protocol unit both sides exchange (the 16-bit 5250
// workstation frame) and the controller contract. It belongs to the
// emulator core, which owns the line; the controllers themselves live in
// src/host (em34xx_host, em34xx_bridge).
#pragma once

#include "machine/coax_port.hpp"
#include "machine/line_port.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace em34xx {

// One 5250 workstation frame. On the wire (after the bit-sync and code
// violation preamble) it is 16 bit cells:
//
//   bit 15     sync, always 1
//   bits 14..7 data/command byte, least significant bit first
//   bits 6..4  station address, least significant bit first (7 = end of
//              message); address bit 0 is frame bit 6
//   bit 3      even parity over the active bits
//   bits 2..0  fill, 000
struct TwinaxFrame {
    uint8_t data = 0;
    uint8_t address = 0;   // 0..7

    bool end_of_message() const { return address == 7; }

    uint16_t encode() const;
    // Returns false if the sync bit is missing. parity_ok reports the parity
    // check separately so callers can decide how to treat parity errors.
    static bool decode(uint16_t word, TwinaxFrame& out, bool& parity_ok);
};

using TwinaxMessage = std::vector<TwinaxFrame>;

std::string format_twinax_message(const TwinaxMessage& msg);

// The station a controller -> terminal message is for: the first frame
// carries the station address and selects the station; later frames belong
// to it whatever their address field (7 = end of message). Returns 7 for an
// empty message.
inline uint8_t twinax_message_station(const TwinaxMessage& msg) {
    return msg.empty() ? uint8_t(7) : msg.front().address;
}

// The controller side of the line.
//
// Contract with the terminal's link device (which owns line timing):
//   - The line is half duplex. The link device calls to_station() only while
//     the line is idle. After it transmits a message, it reports exactly one
//     outcome before it calls to_station() again: from_station() with the
//     addressed station's response, or no_response() when no station
//     answered within the turnaround window. Messages that need no response
//     (an Activate Write, or a queue load) are acknowledged with
//     no_response() as well, after their transmit time.
//   - A response therefore always belongs to the station that
//     twinax_message_station() names for the last message sent; its frames
//     carry address 7 on the last frame and are not otherwise addressed.
//   - advance() feeds the emulated clock. The link device calls it with the
//     machine's emulated time before each to_station() and whenever its own
//     time moves on while the line is idle, so controller timers (poll
//     cadence, busy timeouts, the terminal's 200 ms System Available window)
//     follow emulated time, not wall time.
using TwinaxSessionStatus = LineSessionStatus;

// Several station addresses (dual-session terminals, a printer session) share
// one host: the host addresses each message to one of them.
class TwinaxHost : public LineHost {
public:
    LineKind line() const final { return LineKind::Twinax; }

    // Terminal -> controller (a response or status message) for the last
    // message sent.
    virtual void from_station(const TwinaxMessage& msg) = 0;
    // Controller -> terminal. Non-blocking; returns false when the host has
    // nothing to send at the current emulated time.
    virtual bool to_station(TwinaxMessage& out) = 0;
    // Whether the messages come without the cable's timing (from another
    // process over a byte stream): one may then reach the terminal later
    // than the controller would have sent it.
    virtual bool untimed() const { return false; }
    // The last message sent got no response (see the contract above).
    virtual void no_response() {}
};

// No controller attached: the line is silent.
class NullTwinaxHost : public TwinaxHost {
public:
    const char* kind() const override { return "none"; }
    void from_station(const TwinaxMessage&) override {}
    bool to_station(TwinaxMessage&) override { return false; }
    std::string describe() const override { return "twinax: no controller attached\n"; }
};

// "No controller" for a line of this kind: what a machine has until one is
// attached, and what is left when one is taken off.
inline std::unique_ptr<LineHost> make_null_line_host(LineKind line) {
    if (line == LineKind::Twinax) return std::make_unique<NullTwinaxHost>();
    if (line == LineKind::Coax) return std::make_unique<NullCoaxHost>();
    return std::make_unique<NullLineHost>(line);
}

} // namespace em34xx
