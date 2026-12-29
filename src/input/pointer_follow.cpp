// SPDX-License-Identifier: GPL-3.0-or-later
#include "input/pointer_follow.hpp"

#include <algorithm>
#include <cmath>

namespace em34xx {

int PointerFollower::count_x(double col) { return int(std::floor(col * kCountsPerCol)); }
int PointerFollower::count_y(double row) { return int(std::floor(row * kCountsPerRow)); }

bool PointerFollower::park(const ScreenCells& s, Step& out) {
    out = Step();
    if (s.cols <= 0 || s.rows <= 0 || s.total_rows < s.rows) return false;
    const int max_x = (s.cols - 1) * kCountsPerCol;
    const int max_y = (s.rows - 1) * kCountsPerRow;
    // Past the clamp by more than one packet's worth, as when homing.
    out.home = true;
    out.home_dx = max_x + 256;
    out.home_dy = max_y + 256;
    x_ = max_x;
    y_ = max_y;
    known_ = true;
    homed_ = s;
    return true;
}

bool PointerFollower::follow(double fx, double fy, const ScreenCells& s, Step& out) {
    out = Step();
    if (s.cols <= 0 || s.rows <= 0 || s.total_rows < s.rows) return false;
    const int max_x = (s.cols - 1) * kCountsPerCol;
    const int max_y = (s.rows - 1) * kCountsPerRow;
    const int tx = std::clamp(count_x(std::clamp(fx, 0.0, 1.0) * s.cols), 0, max_x);
    const int ty = std::clamp(count_y(std::clamp(fy, 0.0, 1.0) * s.total_rows), 0, max_y);
    if (!known_ || s != homed_) {
        // Past the clamp by more than one packet's worth: a first packet the
        // firmware takes only to wake the screen still leaves enough.
        out.home = true;
        out.home_dx = -(max_x + 256);
        out.home_dy = -(max_y + 256);
        x_ = y_ = 0;
        known_ = true;
        homed_ = s;
    }
    out.dx = tx - x_;
    out.dy = ty - y_;
    x_ = tx;
    y_ = ty;
    return true;
}

} // namespace em34xx
