// SPDX-License-Identifier: GPL-3.0-or-later
// The PCL 5 print model, rectangular area fills and raster graphics.
#include "printer.hpp"

#include <algorithm>
#include <cmath>

namespace pcl {

namespace {

constexpr double kDotsPerDecipoint = 300.0 / 720.0;

// Ordered-dither thresholds for the shading levels. The LaserJet III's own
// shading bitmaps are not reproduced; these give the same grey levels.
constexpr uint8_t kBayer[8][8] = {
    {0, 32, 8, 40, 2, 34, 10, 42},  {48, 16, 56, 24, 50, 18, 58, 26},
    {12, 44, 4, 36, 14, 46, 6, 38}, {60, 28, 52, 20, 62, 30, 54, 22},
    {3, 35, 11, 43, 1, 33, 9, 41},  {51, 19, 59, 27, 49, 17, 57, 25},
    {15, 47, 7, 39, 13, 45, 5, 37}, {63, 31, 55, 23, 61, 29, 53, 21},
};

// PCL 5 TRM p. 13-9: shading ids fall into eight levels (1-2, 3-10, 11-20, 21-35,
// 36-55, 56-80, 81-99, 100 percent). Returned in 64ths.
int shading_level(int percent) {
    static const int upper[] = {2, 10, 20, 35, 55, 80, 99, 100};
    static const int density[] = {2, 6, 10, 19, 29, 45, 58, 64};
    for (int i = 0; i < 8; ++i)
        if (percent <= upper[i])
            return density[i];
    return 64;
}

int mod(int a, int m) { return ((a % m) + m) % m; }

// Cross-hatch lines: period and thickness in dots (hypothesis).
constexpr int kHatchPeriod = 16;
constexpr int kHatchLine = 2;

bool hatch(int id, int x, int y) {
    const bool horizontal = mod(y, kHatchPeriod) < kHatchLine;
    const bool vertical = mod(x, kHatchPeriod) < kHatchLine;
    const bool rising = mod(x + y, kHatchPeriod) < kHatchLine;
    const bool falling = mod(x - y, kHatchPeriod) < kHatchLine;
    switch (id) {
    case 1: return horizontal;
    case 2: return vertical;
    case 3: return rising;
    case 4: return falling;
    case 5: return horizontal || vertical;
    default: return rising || falling;
    }
}

}  // namespace

bool Printer::valid(Pattern p) const {
    switch (p.type) {
    case 0:
    case 1:
        return true;
    case 2:
        return p.id >= 0 && p.id <= 100;
    case 3:
        return p.id >= 1 && p.id <= 6;
    default:  // 4, user-defined patterns, came with the LaserJet IIIP
        return false;
    }
}

// Patterns tile from the default pattern reference point, the origin of the
// PCL coordinate system at the top margin (PCL 5 TRM p. 13-25), so they turn
// with the orientation and the print direction. The LaserJet III cannot
// move it (ESC * p # R came with the IIIP).
bool Printer::pattern_black(Pattern p, int x, int y) const {
    y -= static_cast<int>(std::lround(env_.top_margin));
    switch (p.type) {
    case 1:
        return false;
    case 2:
        return p.id > 0 && kBayer[mod(y, 8)][mod(x, 8)] < shading_level(p.id);
    case 3:
        return hatch(p.id, x, y);
    default:
        return true;
    }
}

// PCL 5 TRM print model (pp. 13-3, 13-7, 13-8): a black source pixel takes the pattern's colour,
// where a white pattern pixel is left alone when patterns are transparent;
// a white source pixel paints white only when the source is opaque.
void Printer::paint(int x, int y, bool source_black, Pattern pattern) {
    int px = 0, py = 0;
    if (!to_sheet(x, y, px, py))
        return;
    if (!source_black) {
        if (!env_.source_transparent)
            set_pixel(px, py, false);
        return;
    }
    if (pattern_black(pattern, x, y))
        set_pixel(px, py, true);
    else if (!env_.pattern_transparent || pattern.type == 1)
        set_pixel(px, py, false);
}

void Printer::fill(int x0, int y0, int x1, int y1, Pattern pattern) {
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x)
            paint(x, y, true, pattern);
}

// Presentation mode 3 (the default) lays raster rows along the width of the
// physical page: when the PCL coordinate system is turned a quarter, rows
// run along +y and follow each other towards -x, and the default margin is
// 50 dots in from the top of the page (PCL 5 TRM, "Raster Graphics
// Presentation Mode Command", pp. 15-9, 15-10).
void Printer::start_raster(bool at_cursor) {
    raster_.active = true;
    raster_.turned = env_.presentation == 3 && (env_.orientation + env_.direction) % 2 == 1;
    if (raster_.turned) {
        raster_.margin = at_cursor ? static_cast<int>(std::lround(y_)) : 50;
        raster_.next = x_;
    } else {
        raster_.margin = at_cursor ? static_cast<int>(std::lround(x_)) : 0;
        raster_.next = y_;
    }
    raster_.rows = 0;
    raster_.seed.clear();
}

// Raster data without a start command uses the preceding start's left
// margin (PCL 5 TRM p. 15-37), at the cursor.
void Printer::resume_raster() {
    const int margin = raster_.margin;
    start_raster(false);
    raster_.margin = margin;
}

// After a row the cursor is at the left raster margin of the next row
// (PCL 5 TRM p. 15-36); ending raster leaves it there.
void Printer::end_raster() {
    raster_.active = false;
    if (raster_.turned)
        set_y(raster_.margin);
    else
        set_x(raster_.margin);
}

// Moves the next raster row `dots` on, and the cursor with it.
void Printer::raster_advance(int dots) {
    if (raster_.turned) {
        raster_.next -= dots;
        x_ = raster_.next;
    } else {
        raster_.next += dots;
        y_ = raster_.next;
    }
}

void Printer::raster_row(const uint8_t* data, size_t size) {
    if (!raster_.active)
        resume_raster();
    std::vector<uint8_t>& row = raster_.seed;
    switch (env_.compression) {
    case 1:  // run-length: (repeat count - 1, byte) pairs
        row.clear();
        for (size_t i = 0; i + 1 < size; i += 2)
            row.insert(row.end(), data[i] + 1u, data[i + 1]);
        break;
    case 2:  // TIFF PackBits
        row.clear();
        for (size_t i = 0; i < size;) {
            const int control = static_cast<int8_t>(data[i++]);
            if (control >= 0) {
                const size_t n = std::min<size_t>(control + 1u, size - i);
                row.insert(row.end(), data + i, data + i + n);
                i += n;
            } else if (control != -128 && i < size) {
                row.insert(row.end(), static_cast<size_t>(1 - control), data[i++]);
            }
        }
        break;
    case 3:  // delta row: replacements into the previous row (the seed)
        for (size_t i = 0, at = 0; i < size;) {
            const int count = (data[i] >> 5) + 1;
            size_t offset = data[i++] & 31u;
            if (offset == 31) {
                uint8_t more = 255;
                while (more == 255 && i < size) {
                    more = data[i++];
                    offset += more;
                }
            }
            at += offset;
            for (int k = 0; k < count && i < size; ++k, ++at) {
                if (at >= row.size())
                    row.resize(at + 1, 0);
                row[at] = data[i++];
            }
        }
        break;
    default:
        row.assign(data, data + size);
        break;
    }

    const int scale = 300 / env_.raster_resolution;
    const int top = static_cast<int>(std::lround(raster_.next));
    raster_advance(scale);
    if (env_.raster_height > 0 && raster_.rows >= env_.raster_height)
        return;
    ++raster_.rows;
    size_t width = row.size() * 8;
    if (env_.raster_width > 0)
        width = std::min(width, static_cast<size_t>(env_.raster_width));
    const Pattern pattern = current_pattern();
    for (size_t i = 0; i < width; ++i) {
        const bool black = (row[i / 8] >> (7 - i % 8)) & 1;
        if (!black && env_.source_transparent)
            continue;
        const int along = raster_.margin + static_cast<int>(i) * scale;
        for (int across = 0; across < scale; ++across)
            for (int d = 0; d < scale; ++d) {
                if (raster_.turned)
                    paint(top - 1 - across, along + d, black, pattern);
                else
                    paint(along + d, top + across, black, pattern);
            }
    }
}

void Printer::graphics_command(const Command& c) {
    const int n = c.ivalue();
    const double v = c.value;
    if (raster_.active && c.parameterised == '*' && c.group == 'r' && c.letter != 'B')
        return;  // start, width, height and presentation are locked out while raster runs
    switch (c.group << 8 | c.letter) {
    // Raster graphics
    case 't' << 8 | 'R':
        if (raster_.active || n <= 0)
            break;
        // Hypothesis: other values round up to the next resolution the LaserJet III has.
        env_.raster_resolution = n <= 75 ? 75 : n <= 100 ? 100 : n <= 150 ? 150 : 300;
        break;
    case 'r' << 8 | 'A':
        if (!raster_.active)
            start_raster(n == 1);
        break;
    case 'r' << 8 | 'B':
        if (raster_.active)
            end_raster();
        break;
    case 'r' << 8 | 'S':
        env_.raster_width = std::max(n, 0);
        break;
    case 'r' << 8 | 'T':
        env_.raster_height = std::max(n, 0);
        break;
    case 'r' << 8 | 'F':
        if (n == 0 || n == 3)
            env_.presentation = n;
        break;
    case 'b' << 8 | 'M':
        if (n >= 0 && n <= 3)
            env_.compression = n;
        else
            unsupported(c);  // modes 5 and 9 came after the LaserJet III
        break;
    case 'b' << 8 | 'W':
        raster_row(c.data, c.data_size);
        break;
    case 'b' << 8 | 'Y':  // recognised only in raster graphics mode (TRM p. 15-19)
        if (!raster_.active)
            break;
        raster_advance(std::max(n, 0) * (300 / env_.raster_resolution));
        std::fill(raster_.seed.begin(), raster_.seed.end(), uint8_t(0));
        break;

    // Rectangular area fill, at the cursor, which does not move
    case 'c' << 8 | 'A':
        env_.rect_width = std::max(v, 0.0);
        break;
    case 'c' << 8 | 'B':
        env_.rect_height = std::max(v, 0.0);
        break;
    case 'c' << 8 | 'H':  // decipoints round up to whole dots (TRM p. 14-3)
        env_.rect_width = std::ceil(std::max(v, 0.0) * kDotsPerDecipoint - 1e-9);
        break;
    case 'c' << 8 | 'V':
        env_.rect_height = std::ceil(std::max(v, 0.0) * kDotsPerDecipoint - 1e-9);
        break;
    case 'c' << 8 | 'G':
        env_.pattern_id = n;
        break;
    case 'c' << 8 | 'P': {
        const Pattern p = n == 5 ? current_pattern() : Pattern{n, env_.pattern_id};
        if (n < 0 || n > 5 || !valid(p)) {  // 4, user-defined, is not on the LaserJet III
            unsupported(c);
            break;
        }
        const int x0 = static_cast<int>(std::lround(x_));
        const int y0 = static_cast<int>(std::lround(y_));
        fill(x0, y0, x0 + static_cast<int>(std::lround(env_.rect_width)),
             y0 + static_cast<int>(std::lround(env_.rect_height)), p);
        break;
    }
    // Print model
    case 'v' << 8 | 'N':
        if (n == 0 || n == 1)
            env_.source_transparent = n == 0;
        break;
    case 'v' << 8 | 'O':
        if (n == 0 || n == 1)
            env_.pattern_transparent = n == 0;
        break;
    case 'v' << 8 | 'T':
        if (n >= 0 && n <= 3)
            env_.current_pattern = n;
        else
            unsupported(c);
        break;
    // Picture frame (PCL 5 TRM pp. 18-10 to 18-15): size in decipoints,
    // anchor at the cursor, plot size in inches; 0 is the default.
    case 'c' << 8 | 'X':
        env_.frame_width = std::max(v, 0.0) * kDotsPerDecipoint;
        frame_changed();
        break;
    case 'c' << 8 | 'Y':
        env_.frame_height = std::max(v, 0.0) * kDotsPerDecipoint;
        frame_changed();
        break;
    case 'c' << 8 | 'T':
        if (n == 0) {
            const Position at = to_logical({x_, y_});  // the print direction does not move it
            env_.anchor_x = at.x;
            env_.anchor_y = at.y;
            frame_changed();
        }
        break;
    case 'c' << 8 | 'K':
        env_.plot_width = std::max(v, 0.0) * 300;
        hpgl_.set_frame(picture_frame(), false);
        break;
    case 'c' << 8 | 'L':
        env_.plot_height = std::max(v, 0.0) * 300;
        hpgl_.set_frame(picture_frame(), false);
        break;
    default:
        // ESC * r C, ESC * c # W / # Q and ESC * p # R are not on the
        // LaserJet III (PCL 5 Comparison Guide, Table 1-1): ignored.
        unsupported(c);
        break;
    }
}

}  // namespace pcl

namespace pcl {

// The picture frame: by default as wide as the logical page and as high as
// the default text length, its top left at the left edge and the default
// top margin (PCL 5 TRM pp. 18-10 to 18-12).
HpGl2::Frame Printer::picture_frame() const {
    HpGl2::Frame f;
    f.width = env_.frame_width > 0 ? env_.frame_width : logical_width();
    f.height = env_.frame_height > 0 ? env_.frame_height : std::floor((logical_length() - 300) / 50) * 50;
    f.x = env_.anchor_x >= 0 ? env_.anchor_x : 0;
    f.y = env_.anchor_y >= 0 ? env_.anchor_y : 150;
    f.plot_width = env_.plot_width;
    f.plot_height = env_.plot_height;
    return f;
}

void Printer::frame_changed() { hpgl_.set_frame(picture_frame()); }

// HP-GL/2 paints logical-page dots: the white pen white, the black pen
// through its fill pattern, white pattern dots only when TR is off. The
// PCL source and pattern transparency modes do not apply (hypothesis).
void Printer::plot(int x, int y, const HpGl2::Paint& paint) {
    int px = 0, py = 0;
    if (!logical_to_sheet(x, y, px, py))
        return;
    if (!paint.black)
        set_pixel(px, py, false);
    else if (pattern_black(Pattern{paint.pattern, paint.id}, x, y))
        set_pixel(px, py, true);
    else if (!paint.transparent)
        set_pixel(px, py, false);
}

// A label font: the Stick font as asked (drawn by the fallback font), any
// other through the PCL selection of the internal fonts.
FontRequest Printer::label_resolve(const FontRequest& r) const {
    if (r.typeface == kStick)
        return r;
    FontSpec spec;
    spec.symbol_set = r.symbol_set;
    spec.proportional = r.proportional;
    spec.pitch = r.pitch > 0 ? r.pitch : 10;
    spec.height = r.height;
    spec.style = r.italic ? 1 : 0;
    spec.weight = r.weight;
    spec.typeface = r.typeface;
    return resolve(spec);
}

HpGl2::Face Printer::label_face(const FontRequest& request) {
    const FontRequest r = label_resolve(request);
    const LoadedFont& f = load(r);
    return {r.height * r.dpi / 72, f.hmi, f.proportional};
}

const Glyph* Printer::label_glyph(const FontRequest& request, char32_t cp) {
    return glyph(load(label_resolve(request)), cp);
}

}  // namespace pcl
