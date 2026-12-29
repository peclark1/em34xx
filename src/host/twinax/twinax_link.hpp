// SPDX-License-Identifier: GPL-3.0-or-later
// The boundary between the emulated terminal's Twinax hardware and whatever
// plays the controller (the primary station) on the other end of the cable.
//
//   firmware <-> [model-specific link device] <-> TwinaxHost <-> network/script
//
// The frame and the TwinaxHost contract live in machine/twinax_port.hpp (the
// emulator core owns the line); this file adds the scripted host. Which
// controller goes on the line is the attachment's (app/attachments.hpp).
#pragma once

#include "host/host_config.hpp"
#include "machine/twinax_port.hpp"

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace em34xx {

// Frames are queued by the monitor and responses are recorded for
// inspection. This is the bring-up path for the link device.
class ScriptTwinaxHost : public TwinaxHost {
public:
    const char* kind() const override { return "script"; }
    void from_station(const TwinaxMessage& msg) override;
    bool to_station(TwinaxMessage& out) override;
    void no_response() override;
    std::string describe() const override;

    void queue(TwinaxMessage msg);
    std::vector<TwinaxMessage> take_received();

private:
    mutable std::mutex mutex_;
    std::deque<TwinaxMessage> outgoing_;
    std::vector<TwinaxMessage> received_;
    uint64_t sent_count_ = 0;
    uint64_t no_response_count_ = 0;
};

// Told, on the emulation thread, that a printer station has printed a job.
using PrintJobEnd = std::function<void(unsigned station)>;

} // namespace em34xx
