// SPDX-License-Identifier: GPL-3.0-or-later
// A controller somewhere else: the terminal's Twinax line carried over TCP,
// one message at a time, to a program that plays the workstation controller
// at the cable (a simulated controller card, or a gateway to a real cable
// through a Twinax adapter). No 5250 data stream is interpreted here; frames
// go through as they are. Protocol TWX1 (host/twinax/twx1.hpp,
// docs/twinax-link.md): the controller listens, the terminal connects.
//
// The network is handled on a thread of the host's own: connecting, name
// resolution and sends never hold up the emulation thread, which only takes
// whole messages from a queue and leaves its answers in another.
#pragma once

#include "machine/twinax_port.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace em34xx {

std::unique_ptr<TwinaxHost> make_remote_twinax_host(const std::string& host, uint16_t port, std::string& error);

} // namespace em34xx
