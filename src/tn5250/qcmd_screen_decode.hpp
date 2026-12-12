// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "machine/qcmd_screen.hpp"
#include "tn5250/session_api.hpp"
#include "ebcdic/codepage.hpp"

namespace em34xx {
inline QcmdPanel recognize_qcmd(const tn5250::ScreenSnapshot& s,
                                const PasteFeedback& f, const ebcdic::CodePage& cp) {
    if (s.rows != 24 || s.cols != 80 || s.cells.size() != 1920 ||
        s.cursor_row * s.cols + s.cursor_col != f.cursor) return {};
    QcmdRows rows;
    for (int r = 0; r < 24; ++r) {
        for (int c = 0; c < 80; ++c) {
            const auto& cell = s.at(r, c);
            // Never decode a hidden field; mark it unknown, not blank.
            // Attributes/nulls in visible fields are rendered as spaces.
            char ch = ' ';
            if (tn5250::attr_nondisplay(cell.attr) && !cell.is_attribute()) ch = '\x01';
            else if (!cell.is_attribute() && cell.ch != 0) {
                const auto u = cp.to_unicode(cell.ch);
                ch = u >= 0x20 && u <= 0x7e ? char(u) : '\x01';
            }
            rows[r] += ch;
        }
    }
    return recognize_qcmd_rows(rows, f);
}

} // namespace em34xx
