// SPDX-License-Identifier: GPL-3.0-or-later
// Soft fonts: font ID control, bitmap font and character downloads, and
// selection by ID and by characteristics among the downloaded fonts
// (PCL 5 TRM, chapters 8, 9 and 11).
#include "printer.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace pcl {

namespace {

int u16(const uint8_t* d) { return d[0] << 8 | d[1]; }
int s16(const uint8_t* d) { return static_cast<int16_t>(u16(d)); }

// A font in the selection by characteristics: a downloaded one (id >= 0)
// or one of the LaserJet III's internal fonts (id -1).
struct Candidate {
    int id;
    bool any_symbol_set;  // internal fonts come in every symbol set
    int symbol_set;
    bool proportional;
    double pitch;         // fixed spacing only
    double height;        // points; 0 = scalable, any height
    int style;
    int weight;
    int typeface;
};

// The internal fonts (PCL 5 Comparison Guide, Tables 3-1 and 3-3).
constexpr Candidate kInternal[] = {
    {-1, true, 0, false, 10, 12, 0, 0, kCourier},     {-1, true, 0, false, 10, 12, 1, 0, kCourier},
    {-1, true, 0, false, 10, 12, 0, 3, kCourier},     {-1, true, 0, false, 12, 10, 0, 0, kCourier},
    {-1, true, 0, false, 12, 10, 1, 0, kCourier},     {-1, true, 0, false, 12, 10, 0, 3, kCourier},
    {-1, true, 0, false, 50.0 / 3, 8.5, 0, 0, kLinePrinter},
    {-1, true, 0, true, 0, 0, 0, 0, kCgTimes},        {-1, true, 0, true, 0, 0, 1, 0, kCgTimes},
    {-1, true, 0, true, 0, 0, 0, 3, kCgTimes},        {-1, true, 0, true, 0, 0, 1, 3, kCgTimes},
    {-1, true, 0, true, 0, 0, 0, 0, kUnivers},        {-1, true, 0, true, 0, 0, 1, 0, kUnivers},
    {-1, true, 0, true, 0, 0, 0, 3, kUnivers},        {-1, true, 0, true, 0, 0, 1, 3, kUnivers},
};

// Keeps the candidates `keep` accepts, unless that would leave none.
template <typename Keep>
void narrow(std::vector<Candidate>& list, Keep keep) {
    std::vector<Candidate> kept;
    std::copy_if(list.begin(), list.end(), std::back_inserter(kept), keep);
    if (!kept.empty())
        list.swap(kept);
}

// Class 2 character data: per row a repeat count, then alternating white
// and black run lengths, white first, until the row is full (PCL 5 TRM
// pp. 11-59, 11-60).
std::vector<uint8_t> decompress(const std::vector<uint8_t>& d, int width, int height) {
    std::vector<uint8_t> bits(static_cast<size_t>(width) * height, 0);
    int row = 0;
    for (size_t i = 0; i < d.size() && row < height;) {
        int repeat = d[i++];
        std::vector<uint8_t> line(static_cast<size_t>(width), 0);
        bool black = false;
        for (int x = 0; x < width && i < d.size(); black = !black) {
            const int run = std::min<int>(d[i++], width - x);
            if (black)
                std::fill(line.begin() + x, line.begin() + x + run, uint8_t(255));
            x += run;
        }
        for (; repeat >= 0 && row < height; --repeat, ++row)
            std::copy(line.begin(), line.end(), bits.begin() + static_cast<size_t>(row) * width);
    }
    return bits;
}

}  // namespace

// ESC * c # D (font ID), # E (character code), # F (font control).
void Printer::soft_font_command(const Command& c) {
    const int n = c.ivalue();
    if (c.letter == 'D') {
        env_.font_id = n;
    } else if (c.letter == 'E') {
        env_.char_code = n;
    } else if (n == 0) {
        soft_fonts_.clear();
    } else if (n == 1) {
        for (auto it = soft_fonts_.begin(); it != soft_fonts_.end();)
            it = it->second.temporary ? soft_fonts_.erase(it) : std::next(it);
    } else if (n == 2) {
        soft_fonts_.erase(env_.font_id);
    } else if (n == 3) {
        auto it = soft_fonts_.find(env_.font_id);
        if (it != soft_fonts_.end())
            it->second.glyphs.erase(env_.char_code);
    } else if (n == 4 || n == 5) {
        auto it = soft_fonts_.find(env_.font_id);
        if (it != soft_fonts_.end())
            it->second.temporary = n == 4;
    } else if (n == 6) {
        // Copy the current font: only a soft one can be copied here.
        if (const SoftFont* f = soft_font()) {
            SoftFont copy = *f;
            copy.temporary = true;
            soft_fonts_[env_.font_id] = std::move(copy);
        } else {
            diagnostic("font control 6: copying an internal font is not supported");
        }
    }
    env_.hmi_from_font = true;  // the current font may have changed
}

// ESC ) s # W: the font header for the font ID. Format 0 (bitmap) is the
// LaserJet III's; format 10 (Intellifont bound scalable) is accepted and
// ignored; others came later (PCL 5 Comparison Guide, Table 2-2).
void Printer::download_header(const Command& c) {
    soft_fonts_.erase(env_.font_id);  // a download replaces the font with that ID
    const uint8_t* d = c.data;
    const int format = c.data_size >= 4 ? d[2] : -1;
    if (format == 10) {
        diagnostic("Intellifont scalable font " + std::to_string(env_.font_id) + " ignored");
        SoftFont& f = soft_fonts_[env_.font_id];
        f.scalable = true;
        return;
    }
    if (format != 0 || c.data_size < 64 || d[12] > 3 || d[13] > 1) {
        diagnostic("font header for font " + std::to_string(env_.font_id) + " not supported (format " +
                   std::to_string(format) + ")");
        return;
    }
    SoftFont f;
    f.font_type = d[3];
    f.orientation = d[12];
    f.proportional = d[13] == 1;
    f.symbol_set = u16(d + 14);
    f.hmi = u16(d + 16) / 4.0 + d[40] / 1024.0;  // quarter dots and 1024ths
    f.height = (u16(d + 18) / 4.0 + d[41] / 1024.0) * 72 / 300;
    f.style = d[4] << 8 | d[23];
    f.weight = static_cast<int8_t>(d[24]);
    f.typeface = d[26] << 8 | d[25];
    soft_fonts_[env_.font_id] = std::move(f);
}

// ESC ( s # W: a character for the font ID at the character code: format
// 4, class 1 (bitmap) or 2 (compressed), or a continuation block that adds
// data to the previous character (PCL 5 TRM pp. 11-57 to 11-62).
void Printer::download_char(const Command& c) {
    auto it = soft_fonts_.find(env_.font_id);
    if (it == soft_fonts_.end() || it->second.scalable)
        return;  // no font, or an ignored scalable one
    SoftFont& f = it->second;
    const uint8_t* d = c.data;
    const size_t size = c.data_size;
    if (size >= 2 && d[0] == 4 && d[1] != 0) {
        auto g = f.glyphs.find(f.pending);
        if (g != f.glyphs.end()) {
            g->second.data.insert(g->second.data.end(), d + 2, d + size);
            f.decode(g->second);
        }
        return;
    }
    if (size < 16 || d[0] != 4 || d[2] < 14 || (d[3] != 1 && d[3] != 2) || d[4] != f.orientation) {
        diagnostic("character " + std::to_string(env_.char_code) + " discarded");
        return;
    }
    SoftGlyph& g = f.glyphs[env_.char_code];
    g = SoftGlyph{};
    g.compressed = d[3] == 2;
    g.left = s16(d + 6);
    g.top = s16(d + 8);
    g.width = std::clamp(u16(d + 10), 1, 16384);
    g.height = std::clamp(u16(d + 12), 1, 16384);
    g.advance = s16(d + 14) / 4.0;
    g.data.assign(d + 2 + d[2], d + size);
    f.decode(g);
    f.pending = env_.char_code;
}

// The bitmap of a character in the font's upright form: a font designed
// in another orientation is turned back, so that printing can turn it
// with the page like an internal font (PCL 5 printers rotate fonts, TRM
// p. 8-24; how the offsets turn is a hypothesis).
void Printer::SoftFont::decode(SoftGlyph& g) const {
    std::vector<uint8_t> bits;
    if (g.compressed) {
        bits = decompress(g.data, g.width, g.height);
    } else {
        const size_t stride = (static_cast<size_t>(g.width) + 7) / 8;
        bits.assign(static_cast<size_t>(g.width) * g.height, 0);
        for (int row = 0; row < g.height; ++row)
            for (int col = 0; col < g.width; ++col) {
                const size_t at = row * stride + col / 8;
                if (at < g.data.size() && (g.data[at] >> (7 - col % 8)) & 1)
                    bits[static_cast<size_t>(row) * g.width + col] = 255;
            }
    }
    // Physical (x right, y down from the reference point) to upright,
    // undoing a quarter turn counterclockwise per orientation step.
    Glyph& out = g.glyph;
    out = Glyph{};
    out.advance = g.advance;
    int x0 = g.left, y0 = -g.top, x1 = g.left + g.width, y1 = -g.top + g.height;
    for (int k = 0; k < orientation; ++k) {  // (x, y) -> (-y, x) on the box
        const int nx0 = -y1, nx1 = -y0;
        y0 = x0;
        y1 = x1;
        x0 = nx0;
        x1 = nx1;
    }
    out.left = x0;
    out.top = -y0;
    out.width = x1 - x0;
    out.height = y1 - y0;
    out.coverage.assign(static_cast<size_t>(out.width) * out.height, 0);
    for (int row = 0; row < g.height; ++row)
        for (int col = 0; col < g.width; ++col) {
            if (!bits[static_cast<size_t>(row) * g.width + col])
                continue;
            int x = g.left + col, y = -g.top + row;  // the pixel's top-left corner
            for (int k = 0; k < orientation; ++k) {
                const int nx = -y - 1;
                y = x;
                x = nx;
            }
            out.coverage[static_cast<size_t>(y - y0) * out.width + (x - x0)] = 255;
        }
}

// ESC ( # X / ESC ) # X: select a downloaded font by ID. Its
// characteristics become the slot's (the pitch only for a fixed font); an
// absent font leaves the selection as it is (PCL 5 TRM p. 8-31).
void Printer::select_by_id(int slot, int id) {
    auto it = soft_fonts_.find(id);
    if (it == soft_fonts_.end() || it->second.scalable) {
        diagnostic("font " + std::to_string(id) + " not present");
        return;
    }
    const SoftFont& f = it->second;
    FontSpec& spec = env_.fonts[slot];
    spec.soft_id = id;
    spec.symbol_set = f.symbol_set;
    spec.proportional = f.proportional;
    if (!f.proportional && f.hmi > 0)
        spec.pitch = 300 / f.hmi;
    spec.height = f.height;
    spec.style = f.style;
    spec.weight = f.weight;
    spec.typeface = f.typeface;
}

// The downloaded font that prints now, or nullptr for an internal one:
// the font selected by ID, or the winner of the selection by
// characteristics (PCL 5 TRM pp. 8-28 to 8-30), where downloaded fonts
// win ties over internal ones, the lowest ID first.
const Printer::SoftFont* Printer::soft_font() {
    if (soft_fonts_.empty())
        return nullptr;
    const FontSpec& spec = env_.fonts[env_.shift];
    if (spec.soft_id >= 0) {
        auto it = soft_fonts_.find(spec.soft_id);
        if (it != soft_fonts_.end() && !it->second.scalable)
            return &it->second;
    }
    std::vector<Candidate> list(std::begin(kInternal), std::end(kInternal));
    for (const auto& [id, f] : soft_fonts_)
        if (!f.scalable)
            list.push_back({id, false, f.symbol_set, f.proportional, f.hmi > 0 ? 300 / f.hmi : 0, f.height,
                            f.style, f.weight, f.typeface});

    narrow(list, [&](const Candidate& c) { return c.any_symbol_set || c.symbol_set == spec.symbol_set; });
    narrow(list, [&](const Candidate& c) { return c.proportional == spec.proportional; });
    if (!list.front().proportional) {
        // The next greater pitch, else the closest lesser one.
        double best = -1;
        for (const Candidate& c : list)
            if (c.pitch >= spec.pitch - 0.01 && (best < 0 || c.pitch < best))
                best = c.pitch;
        if (best < 0)
            for (const Candidate& c : list)
                best = std::max(best, c.pitch);
        narrow(list, [&](const Candidate& c) { return std::abs(c.pitch - best) < 0.01; });
    }
    // The closest height; bitmaps within a quarter point count as equal.
    auto distance = [&](const Candidate& c) {
        const double d = c.height == 0 ? 0 : std::abs(c.height - spec.height);
        return d <= 0.25 ? 0 : d;
    };
    double nearest = 1e9;
    for (const Candidate& c : list)
        nearest = std::min(nearest, distance(c));
    narrow(list, [&](const Candidate& c) { return distance(c) == nearest; });
    narrow(list, [&](const Candidate& c) { return c.style == spec.style; });
    // Stroke weight: as asked, else the next thicker (thinner for a
    // negative request), else the closest the other way.
    const int sign = spec.weight >= 0 ? 1 : -1;  // the preferred direction
    int ahead = 99, behind = 99;                 // closest that way, and the other way
    for (const Candidate& c : list) {
        const int d = (c.weight - spec.weight) * sign;
        if (d >= 0 && (ahead == 99 || d < ahead))
            ahead = d;
        if (d < 0 && (behind == 99 || -d < behind))
            behind = -d;
    }
    const int weight = spec.weight + sign * (ahead != 99 ? ahead : -behind);
    narrow(list, [&](const Candidate& c) { return c.weight == weight; });
    narrow(list, [&](const Candidate& c) { return c.typeface == spec.typeface; });
    narrow(list, [](const Candidate& c) { return c.id >= 0; });
    const int id = list.front().id;  // soft_fonts_ is ordered by ID
    return id >= 0 ? &soft_fonts_.at(id) : nullptr;
}

}  // namespace pcl
