// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

namespace em34xx {

// Feedback is supplied by the receiving controller, not inferred from the
// screen (which may hide password fields). Events count decoded operator
// actions, including errors; modifier-only bytes do not increment it.
enum class PasteAction : uint8_t { Character, NewLine, Tab, Left, Right, Down, FieldExit, Other };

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
    PasteAction action = PasteAction::Character;
    // Current host presentation-space geometry, not terminal video memory.
    // A negative field start means no safe visible overwrite field here.
    int rows = 0, cols = 0, cursor = -1;
    int field_start = -1, field_end = -1; // exclusive
    uint64_t host_epoch = 0;
    uint64_t input_read_epoch = 0;
    bool input_read_pending = false;
    // Last accepted Enter action (not a keyboard-unlock observation).
    // This is observational only; normal clipboard parsing cannot emit Enter.
    bool enter_accepted = false;
    // Safe form-field geometry. Distinct from visible block-paste span.
    int form_start = -1, form_end = -1, form_next = -1, form_newline = -1;
    int form_tail = 0;
    bool block_only = false; // this controller confirms block paste only
};

} // namespace em34xx
