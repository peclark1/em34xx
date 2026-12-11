// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

namespace em34xx {

// Feedback is supplied by the receiving controller, not inferred from the
// screen (which may hide password fields). Events count decoded operator
// actions, including errors; modifier-only bytes do not increment it.
enum class PasteAction { Data, NewLine, Tab, Other };
enum class PasteKeyboard { Unknown, Terminal122, Enhanced };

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
    PasteAction action = PasteAction::Data;
    PasteKeyboard keyboard = PasteKeyboard::Unknown;
    // Text-block mode only: -1 means unsafe or unavailable. Room excludes
    // the last position so automatic field exit cannot skip a destination.
    int block_room = -1;
    int cursor = -1;
    int cols = 0;
    uint64_t host_records = 0;
};

} // namespace em34xx
