// SPDX-License-Identifier: GPL-3.0-or-later
// Shared terminal selection and clipboard formatting for native frontends.
#pragma once

#include "ebcdic/codepage.hpp"
#include "machine/peripherals.hpp"
#include "tn3270/display_code.hpp"

#include <algorithm>
#include <cmath>
#include <optional>

namespace em34xx {

struct ScreenCell { int col = 0, row = 0; };
struct ScreenRect { int left = 0, top = 0, right = 0, bottom = 0; }; // exclusive right/bottom
struct ScreenArea { double x = 0, y = 0, w = 0, h = 0; };

inline ScreenArea text_area(const Framebuffer& fb, const ScreenArea& tube) {
    return {tube.x + tube.w * fb.border_x, tube.y + tube.h * fb.border_y,
            tube.w * (1 - 2 * fb.border_x), tube.h * (1 - 2 * fb.border_y)};
}

class ScreenSelection {
public:
    bool active() const { return active_; }
    bool dragging() const { return dragging_; }
    void clear() { active_ = dragging_ = false; }
    bool matches(const ScreenText& s) const {
        return s.valid() && cols_ == s.cols && rows_ == s.rows && raster_rows_ == s.raster_rows;
    }
    // A press up to one cell left of, right of or above the text (the
    // tube's dark margin) starts at the nearest cell, so a drag from a
    // corner of the screen takes in its first row and column. Below the
    // text is the status row, which is never selected.
    bool begin(const ScreenText& s, const ScreenArea& area, double x, double y) {
        clear();
        if (!s.valid() || area.w <= 0 || area.h <= 0) return false;
        const double cell_w = area.w / s.cols, cell_h = area.h / s.raster_rows;
        if (x < area.x - cell_w || x >= area.x + area.w + cell_w || y < area.y - cell_h ||
            y >= area.y + area.h * s.rows / s.raster_rows) return false;
        cols_ = s.cols; rows_ = s.rows; raster_rows_ = s.raster_rows;
        anchor_ = end_ = cell(area, x, y);
        active_ = dragging_ = true;
        return true;
    }
    void drag(const ScreenArea& area, double x, double y) {
        if (dragging_ && area.w > 0 && area.h > 0) end_ = cell(area, x, y);
    }
    void finish() { dragging_ = false; }
    bool select_all(const ScreenText& s) {
        clear();
        if (!s.valid()) return false;
        cols_ = s.cols; rows_ = s.rows; raster_rows_ = s.raster_rows;
        anchor_ = {0, 0}; end_ = {cols_ - 1, rows_ - 1};
        active_ = true;
        return true;
    }
    ScreenRect rect() const {
        return {std::min(anchor_.col, end_.col), std::min(anchor_.row, end_.row),
                std::max(anchor_.col, end_.col) + 1, std::max(anchor_.row, end_.row) + 1};
    }
    ScreenArea highlight(const ScreenArea& area) const {
        if (!active_) return {};
        const auto r = rect();
        return {area.x + area.w * r.left / cols_, area.y + area.h * r.top / raster_rows_,
                area.w * (r.right - r.left) / cols_, area.h * (r.bottom - r.top) / raster_rows_};
    }
private:
    ScreenCell cell(const ScreenArea& a, double x, double y) const {
        return {int(std::clamp(std::floor((x - a.x) * cols_ / a.w), 0.0, double(cols_ - 1))),
                int(std::clamp(std::floor((y - a.y) * raster_rows_ / a.h), 0.0, double(rows_ - 1)))};
    }
    int cols_ = 0, rows_ = 0, raster_rows_ = 0;
    bool active_ = false, dragging_ = false;
    ScreenCell anchor_, end_;
};

// Decode the display's primary font, which can differ from the host's
// EBCDIC code page. Each
// row keeps its spaces (including trailing spaces); there is no final LF.
inline std::optional<std::string> screen_copy_text(const ScreenText& s, const ScreenSelection* selection = nullptr) {
    if (!s.valid() || (selection && selection->active() && !selection->matches(s))) return std::nullopt;
    const bool cut = s.encoding == ScreenTextEncoding::Cut3270;
    const auto* cp = cut ? nullptr : ebcdic::CodePage::find(std::to_string(s.ccsid));
    if (!cut && !cp) return std::nullopt;
    const auto r = selection && selection->active() ? selection->rect() : ScreenRect{0, 0, s.cols, s.rows};
    std::string out;
    for (int y = r.top; y < r.bottom; ++y) {
        if (y != r.top) out += '\n';
        for (int x = r.left; x < r.right; ++x) {
            const auto b = s.cells[size_t(y) * size_t(s.cols) + size_t(x)];
            auto ch = cut ? tn3270::display_code_char(b) : cp->to_unicode(b);
            if ((!cut && !is_screen_text_byte(b)) || ch < 0x20 || (ch >= 0x7f && ch <= 0x9f)) ch = U' ';
            ebcdic::append_utf8(out, ch);
        }
    }
    return out;
}

} // namespace em34xx
