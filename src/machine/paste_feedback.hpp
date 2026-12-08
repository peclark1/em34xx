// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

namespace em34xx {

// Feedback is supplied by the receiving controller, not inferred from the
// screen (which may hide password fields). Events count decoded operator
// actions, including errors; modifier-only bytes do not increment it.
struct PasteFeedback {
    bool supported = false;
    bool online = false;
    bool inhibited = true;
    bool modifiers_clear = false;
    uint64_t session = 0;
    uint64_t events = 0;
    uint8_t position = 0;   // set-3 position of the last character
    bool shift = false;
    bool accepted = false;
    // Temporary diagnostic fields for the isolated punctuation experiment.
    uint8_t scan = 0;
    uint8_t ebcdic = 0;
};

} // namespace em34xx
