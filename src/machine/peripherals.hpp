// SPDX-License-Identifier: GPL-3.0-or-later
// Interfaces between a machine model and the host front end.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace em34xx {

// 32-bit pixels, 0xAARRGGBB.
struct Framebuffer {
    int width = 0;
    int height = 0;
    std::vector<uint32_t> pixels;
    // Physical width/height ratio of the visible raster on the real tube.
    // Terminal pixels are generally not square (e.g. 1280x525 shown on a 4:3
    // CRT), so presentation stretches the frame to this ratio. 0 = square.
    double display_aspect = 0.0;
    // Black border between the edge of the visible tube and the active
    // raster, as a fraction of the tube's width (left and right) and height
    // (top and bottom). Real tubes have unequal horizontal and vertical
    // margins. 0 = the raster fills the presentation.
    double border_x = 0.0;
    double border_y = 0.0;
    // Width of one pixel of this raster in units of the dot that the tube's
    // beam spread is quoted in (CrtParams::spread). 1 = a pixel is such a
    // dot. A raster with finer pixels (sub-dot resolution, or a tube of the
    // same size showing more dots per line) has a smaller value, so the beam
    // keeps its physical width.
    double dot_pitch = 1.0;
    // Raster pixels per dot of the terminal (2 when the raster is drawn at
    // half-dot resolution). The presented size is counted in dots.
    int pixels_per_dot = 1;

    // Size of the whole presented tube area (raster plus border) in output
    // pixels, keeping the raster at its native width.
    int presented_width() const {
        const int dots = width / (pixels_per_dot > 0 ? pixels_per_dot : 1);
        return border_x > 0.0 ? int(double(dots) / (1.0 - 2.0 * border_x) + 0.5) : dots;
    }
    int presented_height() const {
        const int w = presented_width();
        if (display_aspect > 0.0) return int(double(w) / display_aspect + 0.5);
        return border_y > 0.0 ? int(double(height) / (1.0 - 2.0 * border_y) + 0.5) : height;
    }

    void resize(int w, int h) {
        width = w;
        height = h;
        pixels.assign(size_t(w) * size_t(h), 0xFF000000u);
    }
    uint32_t* row(int y) { return pixels.data() + size_t(y) * size_t(width); }
};

// Visible character cells in row-major order, in the display's own code.
// The display
// device must replace hidden/non-text cells with blanks before exposing them.
// The status rows are omitted, but raster_rows includes them for hit testing.
constexpr bool is_screen_text_byte(uint8_t code) { return code >= 0x40 && code < 0xff; }

enum class ScreenTextEncoding { Ebcdic, Cut3270 };

struct ScreenText {
    int cols = 0, rows = 0, raster_rows = 0;
    std::vector<uint8_t> cells;
    unsigned ccsid = 37; // primary display font encoding, not the host session CCSID
    ScreenTextEncoding encoding = ScreenTextEncoding::Ebcdic;
    bool valid() const {
        return cols > 0 && rows > 0 && raster_rows >= rows &&
               cells.size() == size_t(cols) * size_t(rows);
    }
};

// Implemented by a model's display hardware.
class DisplaySource {
public:
    virtual ~DisplaySource() = default;
    // Render the current screen into fb (resizing it if needed).
    virtual void render(Framebuffer& fb) = 0;
    virtual ScreenText screen_text() const { return {}; }
    // A value that changes whenever the picture changes over time without
    // a memory or register write (character or cursor blink phase). Writes
    // are tracked separately (Bus::observe_writes), so a device that never
    // animates keeps the default.
    virtual uint64_t animation_phase() const { return 0; }
};

// A key on the host keyboard, identified by its USB HID usage code (which is
// what SDL scancodes are). Models translate this to their own keyboard.
struct HostKeyEvent {
    uint32_t hid_usage = 0;
    bool pressed = false;
    std::string name;   // for logging only
    bool cancel_tap = false;   // a forced release must not invoke a tap action
};

// A pointing device the user moves: relative movement in device counts (dy
// positive = towards the user) and the buttons held (bit 0 left, bit 1
// right, bit 2 middle).
class PointerSink {
public:
    virtual ~PointerSink() = default;
    // Relative movement (counts; dy positive down) and the buttons
    // (1 left, 2 right, 4 middle).
    virtual void pointer_event(int dx, int dy, unsigned buttons) = 0;
    // Absolute: the host's pointer is over the screen at fx, fy, fractions
    // [0, 1) of the display raster's width and height (the picture without
    // the tube's border). The terminal's pointer is moved there.
    virtual void pointer_at(double fx, double fy, unsigned buttons) {
        (void)fx;
        (void)fy;
        pointer_event(0, 0, buttons);
    }
    // The host's pointer left the screen.
    virtual void pointer_left() {}
};

class KeyboardSink {
public:
    virtual ~KeyboardSink() = default;
    virtual void host_key(const HostKeyEvent& ev) = 0;
    // Type one US keyboard position with explicit Shift, bypassing host shortcuts.
    virtual bool paste_idle() const { return true; }
    // Resolve the terminal's physical New Line key, not the host shortcut.
    virtual bool paste_newline(uint32_t& hid, bool& shift) const {
        (void)hid; (void)shift; return false;
    }
    virtual uint8_t paste_position(uint32_t hid) const { (void)hid; return 0; }
    virtual bool paste_key(uint32_t hid, bool shift) {
        (void)hid;
        (void)shift;
        return false;
    }
    // Press or release the terminal's own key for a function ("attn",
    // "sysrq", "reset"... as host keymap files name them), with the
    // terminal Shift/Alt its legend needs, bypassing the host keymap: what
    // a toolbar button does. False if this keyboard has no such key.
    virtual bool terminal_key(const std::string& function, bool pressed) {
        (void)function;
        (void)pressed;
        return false;
    }
    // Replace the host keymap ("pcomm", "positional" or a TOML file, as
    // TerminalOptions::keymap). False with `error` if it does not load or
    // the keyboard has no keymap.
    virtual bool set_host_keymap(const std::string& spec, bool shift_fkeys, std::string& error) {
        (void)spec;
        (void)shift_fkeys;
        error = "this keyboard has no host keymap";
        return false;
    }
};

// Sound of a terminal, as its devices report it. Levels are the value the
// firmware writes for the sound's loudness (0-127, 0 = silent; the
// terminal's Setup volume settings choose it). Calls come from the
// emulation thread with the machine lock held: a sink must not block.
class AudioSink {
public:
    virtual ~AudioSink() = default;
    // The alarm starts or stops, or its level changes while it sounds.
    virtual void tone(bool on, unsigned level) = 0;
    // The firmware drives the speaker directly (a gate bit).
    virtual void speaker(bool on) = 0;
    // One keyboard click.
    virtual void click(unsigned level) = 0;
};

class NullAudioSink : public AudioSink {
public:
    void tone(bool, unsigned) override {}
    void speaker(bool) override {}
    void click(unsigned) override {}
};

// A sound event with the terminal's own time: microseconds of emulated
// time since the machine was built, so its length does not depend on how
// the host schedules the emulation thread.
struct SoundEvent {
    enum class Kind : uint8_t { ToneOn, ToneOff, Click };
    Kind kind = Kind::ToneOff;
    uint8_t level = 0;
    uint64_t time_us = 0;
};

// Where a machine's sound goes (sound/piezo.hpp). Same thread rules as
// AudioSink.
class SoundOutput {
public:
    virtual ~SoundOutput() = default;
    virtual void sound(const SoundEvent& e) = 0;
};

// The status lines of a parallel (Centronics) printer port, by what they
// mean rather than their electrical polarity. The default is every line
// low, as with no printer attached.
struct ParallelStatus {
    bool busy = false;        // BUSY: the printer takes no byte now
    bool paper_end = false;   // PE
    bool selected = false;    // SELECT: on line
    bool error = true;        // nERROR asserted
};

// What the printer's operator panel would show, for testing what the
// terminal does with a printer that needs attention.
enum class PrinterCondition { Ready, PaperOut, Offline, Error };

inline const char* printer_condition_name(PrinterCondition c) {
    switch (c) {
    case PrinterCondition::Ready: return "ready";
    case PrinterCondition::PaperOut: return "paper-out";
    case PrinterCondition::Offline: return "offline";
    case PrinterCondition::Error: return "error";
    }
    return "?";
}

// What is plugged into a terminal's parallel printer port. Calls come from
// the emulation thread with the machine lock held: a device must not block
// (queue the work, and report BUSY while it cannot take more).
class ParallelDevice {
public:
    virtual ~ParallelDevice() = default;
    // The byte on the data lines, latched by a STROBE pulse.
    virtual void strobe(uint8_t data) = 0;
    // An nINIT pulse: the printer resets.
    virtual void init() = 0;
    virtual ParallelStatus status() const = 0;
    // Put the printer in a condition (monitor `printer`); false when this
    // device cannot be.
    virtual bool set_condition(PrinterCondition c) {
        (void)c;
        return false;
    }
    virtual PrinterCondition condition() const { return PrinterCondition::Ready; }
};

// Non-volatile storage of a unit (e.g. a setup EEPROM) that the monitor can
// inspect and save.
class NonVolatileStore {
public:
    virtual ~NonVolatileStore() = default;
    // One line: backing file or "ephemeral", and whether unsaved changes exist.
    virtual std::string nv_status() const = 0;
    virtual const std::vector<uint8_t>& nv_contents() const = 0;
    // Write the contents to path (empty: the configured image file).
    virtual bool nv_save(const std::string& path, std::string& error) = 0;
    // Change one byte, as a programmer would with the part out of its
    // socket. Stores that cannot be edited refuse.
    virtual bool nv_set(size_t address, uint8_t value, std::string& error) {
        (void)address;
        (void)value;
        error = "this store cannot be edited";
        return false;
    }
};

// Built-in stand-ins used until a model's real display/keyboard hardware is
// understood.
class PlaceholderDisplay : public DisplaySource {
public:
    PlaceholderDisplay(int width, int height) : width_(width), height_(height) {}
    void render(Framebuffer& fb) override;

private:
    int width_, height_;
};

class LoggingKeyboard : public KeyboardSink {
public:
    void host_key(const HostKeyEvent& ev) override;
};

} // namespace em34xx
