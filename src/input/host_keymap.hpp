// SPDX-License-Identifier: GPL-3.0-or-later
// Host keymap: PC keys (USB HID usages, as SDL scancodes) plus host modifier
// state -> presses of terminal key positions (scan-code set 3), applied before
// the Set3Keyboard model.
//
// The terminal keyboard is a real IBM 122-key or Enhanced keyboard; the
// terminal firmware gives each key position its meaning. A keymap therefore
// says which terminal key (and whether the terminal's own Shift/Alt is held
// or released around it) a host key combination presses. Keys without a rule
// fall back to the key at the same physical position (Set3Keyboard's table).
//
// Built-in maps ("templates", keymap_templates()) include "positional"
// (physical position only, plus Shift+F1..F12 -> F13..F24 on the 122-key
// keyboard) and "pcomm" (the assignments of IBM Personal Communications'
// 5250 default keyboard, expressed in terminal key positions). TOML files
// extend any of them. See docs/keyboard.md.
#pragma once

#include "input/keyboard_ids.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace em34xx {

// What happens to one of the terminal's modifier groups (both Shift keys, or
// both Alt keys) while a mapped key is down.
enum class ModAction : uint8_t {
    Keep,      // whatever the host's own Shift/Alt keys are doing
    Press,     // held (Left Shift / Left Alt pressed if none is)
    Release,   // released (break codes for the held keys)
};

// One terminal key press: a set-3 key position and the terminal modifiers
// around it. code 0 = no terminal key (the host key is swallowed).
struct TerminalStroke {
    uint8_t code = 0;
    ModAction shift = ModAction::Keep;
    ModAction alt = ModAction::Keep;
    bool operator==(const TerminalStroke& o) const {
        return code == o.code && shift == o.shift && alt == o.alt;
    }
    bool operator!=(const TerminalStroke& o) const { return !(*this == o); }
};

// Condition on one host modifier group (Shift, Ctrl or Alt).
enum class ModCond : uint8_t {
    Off,      // neither key of the group held
    Either,   // at least one held
    Left,     // the left key held (the right one is not looked at)
    Right,    // the right key held (the left one is not looked at)
    Ignore,   // not looked at
};

struct KeymapRule {
    uint32_t hid = 0;
    ModCond shift = ModCond::Off;
    ModCond ctrl = ModCond::Off;
    ModCond alt = ModCond::Off;
    // Action per keyboard type (index 0 = 122-key, 1 = Enhanced); a rule
    // only applies to the types where `applies` is set.
    std::array<bool, 2> applies{{true, true}};
    std::array<TerminalStroke, 2> to{};
    // The key behaves as the physical-position key (pass-through), not `to`.
    bool positional = false;
    // Dual-role key: the stroke is sent when the key is released, and only
    // if no other key was pressed meanwhile (PCOMM's Enter/Ctrl and
    // Reset/Ctrl). While held the key acts as a host modifier only.
    bool tap = false;
    std::string source;   // "pcomm", "positional" or file:line, for messages

    int specificity() const;
};

class Keymap {
public:
    void add(const KeymapRule& r) { rules_.push_back(r); }
    const std::vector<KeymapRule>& rules() const { return rules_; }

    // Best rule for a key and host modifier state (HostMod bits), or null.
    // The most specific matching rule wins; among equals, the last added.
    const KeymapRule* find(KeyboardType type, uint32_t hid, uint8_t mods) const;

private:
    std::vector<KeymapRule> rules_;
};

// Host modifier bits.
enum HostMod : uint8_t {
    kModLShift = 0x01, kModRShift = 0x02,
    kModLCtrl = 0x04, kModRCtrl = 0x08,
    kModLAlt = 0x10, kModRAlt = 0x20,
};
uint8_t host_modifier_bit(uint32_t hid);   // 0 if not a Shift/Ctrl/Alt key

// A built-in keymap. The one list of them: --keymap, `base = ` in keymap
// files and the front ends' layout choices all take these ids.
struct KeymapTemplate {
    const char* id;          // "pcomm", "unicomp", ... (what --keymap and base take)
    const char* name;        // for a list: "IBM Personal Communications"
    const char* label;       // short, in sentences: "PCOMM"
    const char* summary;     // one line: what the main keys do
    const char* source;      // where the assignments come from (documented/ours)
    const char* file;        // the map written out, relative to the source tree, or ""
    const char* map_3270;    // the coax 3270 terminals' counterpart, or "" (as given)
    bool listed;             // offered to users (false: "none", the 3270 maps)
};
// Every built-in keymap, listed ones first in display order: "pcomm" (the
// default), "mac" (PCOMM for Mac keyboards: Return is Enter, keypad Enter /
// fn+Return is Field Exit), "unicomp" (PCOMM plus the Unicomp PC/5250
// keyboard's keys), "tn5250" (the tn5250 emulator's bindings: Return is
// Enter, functions on Ctrl and Alt chords), "positional"; then "none",
// "pcomm3270" and "mac3270".
const std::vector<KeymapTemplate>& keymap_templates();
// A built-in keymap by id (case, '-', '_' and spaces ignored), or null.
const KeymapTemplate* find_keymap_template(const std::string& name);

// Builds a built-in keymap. shift_fkeys adds the 122-key Shift+F1..F12 ->
// F13..F24 rules (every map but "none"). False if the name is unknown.
bool builtin_keymap(const std::string& name, bool shift_fkeys, Keymap& out);
// The coax 3270 terminals' counterpart of a keymap spec (its template's
// map_3270): the built-in 5250 maps become "pcomm3270" or "mac3270" ("mac"),
// maps in the 3270 legends of the 122-key keyboard (IBM PCOMM/3270's
// defaults: Esc Attn, Pause Clear, Alt+Insert PA1, Alt+Home PA2, Shift+Page
// Up PA3, End Erase EOF, Return New Line, Right Ctrl Enter). Other specs as
// given.
std::string keymap_for_3270(const std::string& spec);

// `spec` is a built-in name or a TOML file (see docs/keyboard.md).
bool load_keymap(const std::string& spec, bool shift_fkeys, Keymap& out, std::string& error);
// Parse keymap TOML text; `origin` names it in error messages.
bool parse_keymap(const std::string& text, const std::string& origin, bool shift_fkeys, Keymap& out,
                  std::string& error);

// Name tables used by keymap files (names are case-insensitive; '-', '_'
// and spaces are ignored).
bool host_key_from_name(const std::string& name, uint32_t& hid);
// A terminal function (by its legend on the IBM 122-key / Enhanced keyboards;
// with the prefix "3270:" by its 3270 legend on the 122-key keyboard, e.g.
// "3270:pa1") or a raw set-3 position ("0x5A"). ok[i] is false where a keyboard type has
// no such key.
bool terminal_target_from_name(const std::string& name, std::array<TerminalStroke, 2>& to,
                               std::array<bool, 2>& ok);
// Every terminal function name, for documentation and tests.
std::vector<std::string> terminal_function_names();

// --- Keymap files as text (for editors) ----------------------------------
//
// A keymap file kept as written: what a keymap editor shows and saves. The
// fields hold the file's own spellings (parse_keymap() resolves them).

struct KeymapEntry {
    std::string host;       // host key name ("Escape", "KP_Enter", "a", "0x04")
    std::string mods;       // space separated ("shift", "ctrl alt", "*"); "" = none
    std::string to;         // terminal function, "0x5A", "none" or "positional"
    std::string keyboard;   // "", "122", "enhanced" or "both"
    std::string shift;      // "", "keep", "press" or "release"
    std::string alt;
    bool tap = false;
    bool operator==(const KeymapEntry& o) const {
        return host == o.host && mods == o.mods && to == o.to && keyboard == o.keyboard && shift == o.shift &&
               alt == o.alt && tap == o.tap;
    }
};

struct KeymapFile {
    std::string base = "pcomm";   // a built-in keymap id (keymap_templates())
    std::vector<KeymapEntry> entries;
};

// Parse keymap TOML into its entries, and check that it builds.
bool parse_keymap_file(const std::string& text, const std::string& origin, KeymapFile& out, std::string& error);
// Write it out as keymap TOML (parse_keymap / --keymap read it back).
std::string keymap_file_to_toml(const KeymapFile& file, const std::string& comment = std::string());
// Check one entry; false with a message naming the bad field.
bool check_keymap_entry(const KeymapEntry& e, std::string& error);
// A built-in keymap as a file: base "positional" plus its rules as entries
// ("positional" and "none": that base and no entries). Building it equals
// builtin_keymap(name). False if the name is unknown.
bool keymap_template_file(const std::string& name, KeymapFile& out);
// The layouts a keymap editor offers: the listed built-in keymaps in order,
// plus the one named `current` if it is unlisted ("none", a 3270 map), so
// that a file using it keeps it.
std::vector<const KeymapTemplate*> keymap_layout_choices(const std::string& current);
// A file that spells out a built-in keymap in full (base "positional" and
// that keymap's rules, as keymap editors saved it before layouts, perhaps
// with rules edited, added, moved or removed) becomes that keymap as its
// base plus the file's own changes: its rules that are not the keymap's, in
// order, and for rules it removed, rules that give those keys back to the
// key at the same position. Taken only where the result does what the file
// does for every key and modifier state, on both keyboard types; of those,
// the one with the fewest rules, and only if fewer than the file has. False,
// and the file unchanged, otherwise.
bool simplify_keymap_file(KeymapFile& file);
// For a keymap editor, under its layout choice: what the base does, and
// that the file's own rules take precedence.
std::string keymap_base_text(const std::string& base);
// A host key's name as keymap files write it ("Escape", "F1", "a",
// "KP_Enter"); "0xNN" for keys without a name.
std::string host_key_name(uint32_t hid);
// "shift", "ctrl alt", "lctrl"... for the host modifiers held (HostMod bits).
std::string host_mods_text(uint8_t mods);

// Applies a keymap to host key events and keeps the terminal-side state:
// which terminal keys each host key pressed (so that the release matches the
// press whatever the modifiers do meanwhile), and the terminal's Shift/Alt
// keys as the host holds them, overridden by the keys currently down.
class HostKeymapEngine {
public:
    using Emit = std::function<void(uint8_t code, bool pressed)>;
    using Positional = uint8_t (*)(KeyboardType, uint32_t);

    HostKeymapEngine(Positional positional) : positional_(positional) {}

    void set_keymap(std::shared_ptr<const Keymap> km) { keymap_ = std::move(km); }
    const Keymap* keymap() const { return keymap_.get(); }

    // False if the key maps to nothing (for logging by the caller).
    bool host_key(KeyboardType type, uint32_t hid, bool pressed, const Emit& emit, bool cancel_tap = false);
    // Press or release one terminal stroke directly (no host key, no
    // keymap): a toolbar's Attn button. Calls must pair up.
    void stroke(const TerminalStroke& s, bool pressed, const Emit& emit) {
        if (pressed) press_stroke(s, false, emit);
        else release_stroke(s, false, emit);
    }
    // Forget all held keys without emitting anything (keyboard reset).
    void reset();

    uint8_t host_mods() const { return host_mods_; }

private:
    struct Down {
        TerminalStroke stroke;   // what was pressed (applied when not tap)
        bool pass_mod = false;   // stroke.code is a terminal modifier held as-is
        bool tap = false;
        bool consumed = false;
    };

    void press_stroke(const TerminalStroke& s, bool pass_mod, const Emit& emit);
    void release_stroke(const TerminalStroke& s, bool pass_mod, const Emit& emit);
    void sync_mods(const Emit& emit);

    Positional positional_;
    std::shared_ptr<const Keymap> keymap_;
    std::map<uint32_t, Down> down_;
    uint8_t host_mods_ = 0;
    std::array<uint8_t, 256> refs_{};   // host keys holding each terminal key
    // Terminal modifier keys: Left Shift 12, Right Shift 59, Left Alt 19,
    // Right Alt 39.
    std::array<uint8_t, 4> phys_{};     // held as-is by host keys (count)
    std::array<bool, 4> sent_{};        // state the terminal has seen
    int shift_off_ = 0, shift_on_ = 0, alt_off_ = 0, alt_on_ = 0;
};

} // namespace em34xx
