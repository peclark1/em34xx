// SPDX-License-Identifier: GPL-3.0-or-later
#include "input/host_keymap.hpp"
#include "input/set3_keyboard.hpp"
#include "util/strings.hpp"

#include <algorithm>
#include <doctest/doctest.h>

#include <memory>
#include <string>
#include <vector>

using namespace em34xx;

namespace {

// HID usages used below.
constexpr uint32_t kA = 0x04, kEnter = 0x28, kEsc = 0x29, kTab = 0x2B, kF1 = 0x3A, kF2 = 0x3B,
                   kPrtSc = 0x46, kPause = 0x48, kInsert = 0x49, kHome = 0x4A, kPgUp = 0x4B,
                   kDelete = 0x4C, kEnd = 0x4D, kPgDn = 0x4E, kKpMinus = 0x56, kKpPlus = 0x57,
                   kKpEnter = 0x58, kLCtrl = 0xE0, kLShift = 0xE1, kLAlt = 0xE2, kRCtrl = 0xE4,
                   kRShift = 0xE5, kRAlt = 0xE6;

// Drives an engine and records the terminal key events as "+12" / "-12".
struct Rig {
    HostKeymapEngine engine{&Set3Keyboard::hid_to_set3};
    KeyboardType type;
    std::vector<std::string> out;

    explicit Rig(KeyboardType t, const std::string& map = "pcomm", bool shift_fkeys = true) : type(t) {
        auto km = std::make_shared<Keymap>();
        REQUIRE(builtin_keymap(map, shift_fkeys, *km));
        engine.set_keymap(km);
    }
    Rig(KeyboardType t, std::shared_ptr<Keymap> km) : type(t) { engine.set_keymap(std::move(km)); }

    void key(uint32_t hid, bool down) {
        engine.host_key(type, hid, down, [this](uint8_t c, bool p) { out.push_back(format("%c%02X", p ? '+' : '-', c)); });
    }
    void tap(uint32_t hid) { key(hid, true); key(hid, false); }
    std::vector<std::string> take() {
        std::vector<std::string> v;
        v.swap(out);
        return v;
    }
};

using Ev = std::vector<std::string>;

std::shared_ptr<Keymap> parse(const std::string& text) {
    auto km = std::make_shared<Keymap>();
    std::string error;
    const bool ok = parse_keymap(text, "test.toml", true, *km, error);
    INFO(error);
    REQUIRE(ok);
    return km;
}

KeymapFile template_file(const char* id) {
    KeymapFile f;
    REQUIRE(keymap_template_file(id, f));
    return f;
}

bool same_rule(const KeymapRule& a, const KeymapRule& b) {
    if (a.hid != b.hid || a.shift != b.shift || a.ctrl != b.ctrl || a.alt != b.alt || a.tap != b.tap ||
        a.positional != b.positional || a.applies != b.applies)
        return false;
    for (size_t i = 0; i < 2; ++i)
        if (a.applies[i] && !a.positional && a.to[i] != b.to[i]) return false;
    return true;
}

void check_same_keymap(const Keymap& a, const Keymap& b) {
    REQUIRE(a.rules().size() == b.rules().size());
    for (size_t i = 0; i < a.rules().size(); ++i) {
        INFO("rule " << i << " (" << b.rules()[i].source << ")");
        CHECK(same_rule(a.rules()[i], b.rules()[i]));
    }
}

} // namespace

TEST_CASE("keymap: unmapped keys press the key at the same position") {
    Rig r(KeyboardType::Terminal122, "positional");
    r.tap(kA);
    r.tap(kEnter);
    CHECK(r.take() == Ev{"+1C", "-1C", "+5A", "-5A"});
    // Shift and Alt pass through as the terminal's own modifier keys.
    r.key(kRShift, true);
    r.tap(kA);
    r.key(kRShift, false);
    r.key(kLAlt, true);
    r.key(kLAlt, false);
    CHECK(r.take() == Ev{"+59", "+1C", "-1C", "-59", "+19", "-19"});
    // A key without any mapping produces nothing.
    r.tap(0x9999);
    CHECK(r.take().empty());
}

TEST_CASE("keymap: Shift+F1 releases the terminal Shift around F13") {
    Rig r(KeyboardType::Terminal122, "positional");
    r.key(kLShift, true);
    r.key(kF1, true);
    r.key(kF1, false);
    r.key(kLShift, false);
    CHECK(r.take() == Ev{"+12", "-12", "+08", "-08", "+12", "-12"});

    // Both Shift keys held: both are released and restored.
    r.key(kLShift, true);
    r.key(kRShift, true);
    r.key(kF2, true);
    CHECK(r.take() == Ev{"+12", "+59", "-12", "-59", "+10"});
    r.key(kF2, false);
    CHECK(r.take() == Ev{"-10", "+12", "+59"});
    r.key(kLShift, false);
    r.key(kRShift, false);
    CHECK(r.take() == Ev{"-12", "-59"});

    // Without the shift_fkeys rules Shift+F1 is just Shift and F1.
    Rig p(KeyboardType::Terminal122, "positional", false);
    p.key(kLShift, true);
    p.tap(kF1);
    p.key(kLShift, false);
    CHECK(p.take() == Ev{"+12", "+07", "-07", "-12"});
}

TEST_CASE("keymap: release undoes exactly what the press did") {
    Rig r(KeyboardType::Terminal122, "positional");
    // Shift released before F1: still F13 that goes up, and Shift was
    // already up for the terminal, so nothing more happens.
    r.key(kLShift, true);
    r.key(kF1, true);
    r.key(kLShift, false);
    CHECK(r.take() == Ev{"+12", "-12", "+08"});
    r.key(kF1, false);
    CHECK(r.take() == Ev{"-08"});

    // F1 pressed unshifted, Shift pressed while it is down: F1 is released,
    // not F13.
    r.key(kF1, true);
    r.key(kLShift, true);
    r.key(kF1, false);
    r.key(kLShift, false);
    CHECK(r.take() == Ev{"+07", "+12", "-07", "-12"});

    // Shift pressed and released while F13 is down is invisible.
    r.key(kRShift, true);
    r.key(kF1, true);
    r.key(kLShift, true);
    r.key(kLShift, false);
    CHECK(r.take() == Ev{"+59", "-59", "+08"});
    r.key(kF1, false);
    r.key(kRShift, false);
    CHECK(r.take() == Ev{"-08", "+59", "-59"});

    // Host auto-repeat (a second press) is ignored; a stray release too.
    r.key(kA, true);
    r.key(kA, true);
    r.key(kA, false);
    r.key(kA, false);
    CHECK(r.take() == Ev{"+1C", "-1C"});
}

TEST_CASE("keymap: overlapping rules, most specific wins, later wins ties") {
    auto km = parse(R"(
base = "none"
[[map]]
host = "a"
mods = "*"
to = "0x21"
[[map]]
host = "a"
mods = "shift"
to = "0x22"
[[map]]
host = "a"
mods = "lshift"
to = "0x23"
[[map]]
host = "a"
mods = "shift"
to = "0x24"
[[map]]
host = "a"
mods = ["shift", "*"]
to = "0x25"
)");
    Rig r(KeyboardType::Terminal122, km);
    r.tap(kA);                       // only "*" matches
    CHECK(r.take() == Ev{"+21", "-21"});
    r.key(kRShift, true);
    r.tap(kA);                       // shift twice (0x22, 0x24): the later wins
    r.key(kRShift, false);
    CHECK(r.take() == Ev{"+59", "+24", "-24", "-59"});
    r.key(kLShift, true);
    r.tap(kA);                       // lshift is more specific than shift
    r.key(kLShift, false);
    CHECK(r.take() == Ev{"+12", "+23", "-23", "-12"});
    r.key(kRShift, true);
    r.key(kLCtrl, true);
    r.tap(kA);                       // shift+ctrl: only "shift, *" matches
    r.key(kLCtrl, false);
    r.key(kRShift, false);
    CHECK(r.take() == Ev{"+59", "+11", "+25", "-25", "-11", "-59"});
    r.key(kLAlt, true);
    r.tap(kA);                       // alt: "*"
    r.key(kLAlt, false);
    CHECK(r.take() == Ev{"+19", "+21", "-21", "-19"});
}

TEST_CASE("keymap: tap keys act as Ctrl when combined") {
    Rig r(KeyboardType::Terminal122);
    // Right Ctrl alone: Enter, sent on release.
    r.key(kRCtrl, true);
    CHECK(r.take().empty());
    r.key(kRCtrl, false);
    CHECK(r.take() == Ev{"+58", "-58"});
    // Left Ctrl alone: Reset.
    r.tap(kLCtrl);
    CHECK(r.take() == Ev{"+11", "-11"});
    // Ctrl+Pause: Print, and no Enter.
    r.key(kRCtrl, true);
    r.tap(kPause);
    r.key(kRCtrl, false);
    CHECK(r.take() == Ev{"+03", "-03"});
    // Alt + tapped Left Ctrl: Quit (Alt+Reset).
    r.key(kLAlt, true);
    r.tap(kLCtrl);
    r.key(kLAlt, false);
    CHECK(r.take() == Ev{"+19", "+11", "-11", "-19"});
}

TEST_CASE("keymap: a tap survives host repeats and stray events") {
    Rig r(KeyboardType::Terminal122);
    // Host auto-repeat of the tap key itself (a second down without an up,
    // as some hosts send even when the front end filters repeat events).
    r.key(kRCtrl, true);
    r.key(kRCtrl, true);
    r.key(kRCtrl, true);
    // A release of a key that was never pressed (focus changes can do this).
    r.key(kA, false);
    r.key(kRCtrl, false);
    CHECK(r.take() == Ev{"+58", "-58"});
    // A key held from before (fast typing rolls into Enter) and released
    // while the tap key is down does not cancel the tap.
    r.key(kA, true);
    r.key(kRCtrl, true);
    r.key(kA, false);
    r.key(kRCtrl, false);
    CHECK(r.take() == Ev{"+1C", "-1C", "+58", "-58"});
    // A release without a press of the tap key sends nothing.
    r.key(kRCtrl, false);
    CHECK(r.take().empty());
    // Another key pressed while it is held: Ctrl, not Enter.
    r.key(kRCtrl, true);
    r.tap(kA);
    r.key(kRCtrl, false);
    CHECK(r.take() == Ev{"+1C", "-1C"});
    // Shift held across the tap: Enter is sent with the terminal Shift
    // released around it, then pressed again.
    r.key(kLShift, true);
    r.tap(kRCtrl);
    r.key(kLShift, false);
    CHECK(r.take() == Ev{"+12", "-12", "+58", "-58", "+12", "-12"});
}

TEST_CASE("keymap: Alt held through a rule that releases it") {
    Rig r(KeyboardType::Terminal122);
    r.key(kLAlt, true);
    r.key(kF1, true);             // Alt+F1: Help (0B, no Alt)
    CHECK(r.take() == Ev{"+19", "-19", "+0B"});
    r.key(kF1, false);
    CHECK(r.take() == Ev{"-0B", "+19"});
    r.key(kLAlt, false);
    CHECK(r.take() == Ev{"-19"});
}

TEST_CASE("keymap: PCOMM defaults on the 122-key keyboard") {
    Rig r(KeyboardType::Terminal122);
    r.tap(kEsc);
    CHECK(r.take() == Ev{"+05", "-05"});           // Attn
    r.key(kLShift, true);
    r.tap(kEsc);                                    // SysRq = Shift+Attn
    r.key(kLShift, false);
    CHECK(r.take() == Ev{"+12", "+05", "-05", "-12"});
    r.tap(kEnter);
    CHECK(r.take() == Ev{"+5A", "-5A"});           // Field Exit
    r.key(kRShift, true);
    r.tap(kEnter);                                  // New Line key, unshifted
    r.key(kRShift, false);
    CHECK(r.take() == Ev{"+59", "-59", "+64", "-64", "+59", "-59"});
    r.tap(kPause);
    CHECK(r.take() == Ev{"+19", "+06", "-06", "-19"});   // Clear (Alt)
    r.tap(kPrtSc);
    CHECK(r.take() == Ev{"+03", "-03"});           // Print
    r.tap(kPgUp);
    CHECK(r.take() == Ev{"+12", "+60", "-60", "-12"});   // Roll Down = Shift+Down
    r.tap(kPgDn);
    CHECK(r.take() == Ev{"+12", "+63", "-63", "-12"});   // Roll Up = Shift+Up
    r.tap(kInsert);
    r.tap(kDelete);
    CHECK(r.take() == Ev{"+65", "-65", "+6D", "-6D"});
    r.key(kLShift, true);
    r.tap(kInsert);                                 // Dup
    r.key(kLShift, false);
    CHECK(r.take() == Ev{"+12", "-12", "+6E", "-6E", "+12", "-12"});
    r.key(kLShift, true);
    r.tap(kTab);                                    // Backtab: Field Backspace key
    r.key(kLShift, false);
    CHECK(r.take() == Ev{"+12", "-12", "+67", "-67", "+12", "-12"});
    r.tap(kHome);
    CHECK(r.take() == Ev{"+19", "+62", "-62", "-19"});   // Home (Alt+Rule key)
    r.tap(kEnd);
    CHECK(r.take().empty());                        // Erase EOF: none
    r.key(kLAlt, true);
    r.tap(kEnd);                                    // Erase Input
    r.key(kLAlt, false);
    CHECK(r.take() == Ev{"+19", "-19", "+0C", "-0C", "+19", "-19"});
    r.tap(kKpPlus);
    r.tap(kKpMinus);
    r.tap(kKpEnter);
    CHECK(r.take() == Ev{"+79", "-79", "+7C", "-7C", "+5A", "-5A"});
    r.key(kRAlt, true);                             // AltGr+End: Erase Input
    r.tap(kEnd);
    r.key(kRAlt, false);
    CHECK(r.take() == Ev{"+39", "-39", "+0C", "-0C", "+39", "-39"});
}

TEST_CASE("keymap: PCOMM defaults on the Enhanced keyboard") {
    Rig r(KeyboardType::Enhanced);
    r.tap(kEsc);
    CHECK(r.take() == Ev{"+08", "-08"});
    r.key(kLShift, true);
    r.tap(kEsc);                                    // SysRq = Alt+Print
    r.key(kLShift, false);
    CHECK(r.take() == Ev{"+12", "-12", "+19", "+57", "-57", "-19", "+12", "-12"});
    r.key(kLShift, true);
    r.tap(kF1);                                     // F13 = Shift+F1, Shift kept
    r.key(kLShift, false);
    CHECK(r.take() == Ev{"+12", "+07", "-07", "-12"});
    r.tap(kPgUp);
    r.tap(kPgDn);
    CHECK(r.take() == Ev{"+6F", "-6F", "+6D", "-6D"});
    r.tap(kKpPlus);
    r.tap(kKpEnter);
    CHECK(r.take() == Ev{"+7B", "-7B", "+5A", "-5A"});
    r.tap(kEnd);
    CHECK(r.take() == Ev{"+65", "-65"});
    r.key(kLCtrl, true);
    r.tap(kHome);                                   // Rule = Alt+PgDn
    r.key(kLCtrl, false);
    CHECK(r.take() == Ev{"+19", "+6D", "-6D", "-19"});
}

TEST_CASE("keymap: Set3Keyboard applies the keymap") {
    Set3Keyboard k(KeyboardType::Terminal122, 0xBF, 0xBF);
    auto km = std::make_shared<Keymap>();
    REQUIRE(builtin_keymap("pcomm", true, *km));
    k.set_keymap(km);
    k.power_on();
    while (k.has_output()) k.read_output();
    HostKeyEvent ev;
    ev.hid_usage = kRCtrl;
    ev.pressed = true;
    k.host_key(ev);
    ev.pressed = false;
    k.host_key(ev);
    std::vector<uint8_t> out;
    while (k.has_output()) out.push_back(k.read_output());
    CHECK(out == std::vector<uint8_t>{0x58});   // Enter (make only by default)
}

TEST_CASE("keymap files: built-ins written out match") {
    // Every template with a shipped file builds the same rules from it.
    size_t files = 0;
    for (const KeymapTemplate& t : keymap_templates()) {
        if (!*t.file) continue;
        ++files;
        // keymaps/positional.toml spells out the Shift+F1..F12 rules itself.
        const bool positional = std::string(t.id) == "positional";
        for (bool sf : {true, false}) {
            if (positional && !sf) continue;
            Keymap file, builtin;
            std::string error;
            INFO(t.id << " shift_fkeys " << sf << ": " << error);
            REQUIRE(load_keymap(std::string(EM34XX_SOURCE_DIR "/") + t.file, sf, file, error));
            REQUIRE(builtin_keymap(t.id, sf, builtin));
            check_same_keymap(file, builtin);
        }
    }
    CHECK(files == 4);   // pcomm, unicomp, tn5250, positional
}

TEST_CASE("keymap templates: one list for --keymap, base and the front ends") {
    const std::vector<KeymapTemplate>& all = keymap_templates();
    REQUIRE_FALSE(all.empty());
    CHECK(std::string(all.front().id) == "pcomm");   // the default, first
    bool unlisted_seen = false;
    std::vector<std::string> ids;
    for (const KeymapTemplate& t : all) {
        INFO(t.id);
        // Listed ones first; ids unique and already in normalised form.
        if (!t.listed) unlisted_seen = true;
        else CHECK_FALSE(unlisted_seen);
        CHECK(std::find(ids.begin(), ids.end(), t.id) == ids.end());
        ids.push_back(t.id);
        CHECK(find_keymap_template(t.id) == &t);
        CHECK(*t.name);
        CHECK(*t.label);
        CHECK(*t.summary);
        CHECK(*t.source);
        // Each builds, by name, as a base and in its file form.
        Keymap by_name, as_base, from_file;
        std::string error;
        REQUIRE(builtin_keymap(t.id, true, by_name));
        REQUIRE(load_keymap(t.id, true, as_base, error));
        check_same_keymap(as_base, by_name);
        REQUIRE(parse_keymap(std::string("base = \"") + t.id + "\"\n", "k.toml", true, as_base, error));
        check_same_keymap(as_base, by_name);
        KeymapFile f;
        REQUIRE(keymap_template_file(t.id, f));
        REQUIRE(parse_keymap(keymap_file_to_toml(f), "k.toml", true, from_file, error));
        check_same_keymap(from_file, by_name);
        // The 3270 counterpart is a template that builds.
        if (*t.map_3270) {
            CHECK(keymap_for_3270(t.id) == t.map_3270);
            REQUIRE(find_keymap_template(t.map_3270));
        } else {
            CHECK(keymap_for_3270(t.id) == t.id);
        }
        if (std::string(t.id) != "none") CHECK(keymap_base_text(t.id).find(t.summary) != std::string::npos);
    }
    CHECK(find_keymap_template("Unicomp")->id == std::string("unicomp"));
    CHECK(find_keymap_template("PCOMM-3270")->id == std::string("pcomm3270"));
    CHECK(find_keymap_template("qwerty") == nullptr);
    KeymapFile f;
    CHECK_FALSE(keymap_template_file("qwerty", f));

    // Error messages list the listed templates.
    Keymap km;
    std::string error;
    CHECK_FALSE(load_keymap("/nonexistent/k.toml", true, km, error));
    CHECK(error.find("\"unicomp\"") != std::string::npos);
    CHECK_FALSE(parse_keymap("base = \"qwerty\"\n", "k.toml", true, km, error));
    CHECK(error.find("\"none\"") != std::string::npos);
    CHECK(error.find("pcomm3270") == std::string::npos);
}

TEST_CASE("keymap layouts: editor choices and simplifying full copies") {
    // Choices: the listed templates; an unlisted current base is kept.
    std::vector<std::string> ids;
    for (const KeymapTemplate* t : keymap_layout_choices("pcomm")) ids.push_back(t->id);
    CHECK(ids == std::vector<std::string>{"pcomm", "mac", "unicomp", "tn5250", "positional"});
    CHECK(keymap_layout_choices("none").back()->id == std::string("none"));
    CHECK(keymap_layout_choices("my.toml").size() == 5);

    // A full copy of each listed template, plus a user's own rule, becomes
    // that template plus the rule, and still builds the same keymap.
    KeymapEntry mine;
    mine.host = "F1";
    mine.mods = "ctrl";
    mine.to = "help";
    for (const char* id : {"pcomm", "mac", "unicomp", "tn5250"}) {
        INFO(id);
        KeymapFile full;
        REQUIRE(keymap_template_file(id, full));
        full.entries.push_back(mine);
        KeymapFile simple = full;
        REQUIRE(simplify_keymap_file(simple));
        CHECK(simple.base == id);
        REQUIRE(simple.entries.size() == 1);
        CHECK(simple.entries[0] == mine);
        Keymap a, b;
        std::string error;
        INFO(error);
        REQUIRE(parse_keymap(keymap_file_to_toml(full), "full.toml", true, a, error));
        REQUIRE(parse_keymap(keymap_file_to_toml(simple), "simple.toml", true, b, error));
        check_same_keymap(a, b);
    }
    // A bare PCOMM copy has no changes left.
    KeymapFile pc = template_file("pcomm");
    REQUIRE(simplify_keymap_file(pc));
    CHECK(pc.base == "pcomm");
    CHECK(pc.entries.empty());
    // A copy with a rule edited in the middle: PCOMM plus the edited rule,
    // which still builds a keymap that does the same.
    auto same_keys = [](const KeymapFile& x, const KeymapFile& y) {
        Keymap a, b;
        std::string error;
        REQUIRE(parse_keymap(keymap_file_to_toml(x), "x.toml", true, a, error));
        REQUIRE(parse_keymap(keymap_file_to_toml(y), "y.toml", true, b, error));
        for (KeyboardType type : {KeyboardType::Terminal122, KeyboardType::Enhanced})
            for (const KeymapRule& r : a.rules())
                for (unsigned mods = 0; mods < 0x40; ++mods) {
                    const KeymapRule* ra = a.find(type, r.hid, uint8_t(mods));
                    const KeymapRule* rb = b.find(type, r.hid, uint8_t(mods));
                    const size_t ti = type == KeyboardType::Enhanced ? 1 : 0;
                    INFO(r.source << " mods " << mods);
                    CHECK((!ra || ra->positional) == (!rb || rb->positional));
                    CHECK((ra && ra->tap) == (rb && rb->tap));
                    if (ra && rb && !ra->positional && !rb->positional) CHECK(ra->to[ti] == rb->to[ti]);
                }
    };
    KeymapFile edited = template_file("pcomm");
    edited.entries[1].to = "attn";
    KeymapFile e2 = edited;
    REQUIRE(simplify_keymap_file(e2));
    CHECK(e2.base == "pcomm");
    REQUIRE(e2.entries.size() == 1);
    CHECK(e2.entries[0] == edited.entries[1]);
    same_keys(edited, e2);
    same_keys(e2, edited);
    // Edited, and the user's rule added at the end: both are changes.
    edited.entries.push_back(mine);
    e2 = edited;
    REQUIRE(simplify_keymap_file(e2));
    CHECK(e2.base == "pcomm");
    CHECK(e2.entries.size() == 2);
    same_keys(edited, e2);
    // A rule removed: PCOMM plus that key back at its position.
    KeymapFile removed = template_file("pcomm");
    const KeymapEntry gone = removed.entries[1];
    removed.entries.erase(removed.entries.begin() + 1);
    KeymapFile r2 = removed;
    REQUIRE(simplify_keymap_file(r2));
    CHECK(r2.base == "pcomm");
    REQUIRE(r2.entries.size() == 1);
    CHECK(r2.entries[0].host == gone.host);
    CHECK(r2.entries[0].mods == gone.mods);
    CHECK(r2.entries[0].to == "positional");
    same_keys(removed, r2);
    same_keys(r2, removed);
    // Edited, removed and added at once: the removed key's positional rule
    // must not hide the edited one, which converts to that rule alone.
    KeymapFile all = template_file("pcomm");
    all.entries[1].to = "attn";
    const KeymapEntry gone5 = all.entries[5];
    all.entries.erase(all.entries.begin() + 5);
    all.entries.push_back(mine);
    KeymapFile a2 = all;
    REQUIRE(simplify_keymap_file(a2));
    CHECK(a2.base == "pcomm");
    REQUIRE(a2.entries.size() == 3);
    CHECK(a2.entries[0].host == gone5.host);
    CHECK(a2.entries[0].to == "positional");
    CHECK(a2.entries[1] == all.entries[1]);
    CHECK(a2.entries[2] == mine);
    same_keys(all, a2);
    same_keys(a2, all);
    // A Unicomp copy with an edited rule is still Unicomp, not PCOMM.
    KeymapFile uni = template_file("unicomp");
    uni.entries.back().to = "help";
    REQUIRE(simplify_keymap_file(uni));
    CHECK(uni.base == "unicomp");
    CHECK(uni.entries.size() == 1);
    // A positional file with a rule of its own is not a copy: unchanged.
    KeymapFile own;
    own.base = "positional";
    own.entries.push_back(mine);
    CHECK_FALSE(simplify_keymap_file(own));
    CHECK(own.base == "positional");
    CHECK(own.entries.size() == 1);
    KeymapFile based;
    based.base = "pcomm";
    based.entries.push_back(mine);
    CHECK_FALSE(simplify_keymap_file(based));
    CHECK(based.base == "pcomm");
}

TEST_CASE("unicomp keymap: PCOMM plus the Unicomp PC/5250 keys") {
    constexpr uint32_t k3 = 0x20, k4 = 0x21;
    // The file form adds four rules after the PCOMM ones and changes none.
    KeymapFile uni, pc = template_file("pcomm");
    REQUIRE(keymap_template_file("unicomp", uni));
    REQUIRE(uni.entries.size() == pc.entries.size() + 4);
    for (size_t i = 0; i < pc.entries.size(); ++i) CHECK(uni.entries[i] == pc.entries[i]);
    CHECK(keymap_for_3270("unicomp") == "pcomm3270");

    Rig r(KeyboardType::Terminal122, "unicomp");
    // The New Line key: Shift+Right Ctrl -> New Line, terminal Shift released.
    r.key(kLShift, true);
    r.key(kRCtrl, true);
    r.key(kRCtrl, false);
    r.key(kLShift, false);
    CHECK(r.take() == Ev{"+12", "-12", "+64", "-64", "+12", "-12"});
    // Right Ctrl alone is still Enter.
    r.tap(kRCtrl);
    CHECK(r.take() == Ev{"+58", "-58"});
    // Rule: Alt+Page Down -> the Rule key, terminal Alt released.
    r.key(kLAlt, true);
    r.tap(kPgDn);
    r.key(kLAlt, false);
    CHECK(r.take() == Ev{"+19", "-19", "+62", "-62", "+19", "-19"});
    // Page Down alone is still Roll Up.
    r.tap(kPgDn);
    CHECK(r.take() == Ev{"+12", "+63", "-63", "-12"});
    // R'crd and Play: Ctrl+Shift+3 / 4.
    r.key(kLCtrl, true);
    r.key(kLShift, true);
    r.tap(k3);
    r.tap(k4);
    r.key(kLShift, false);
    r.key(kLCtrl, false);   // used as a modifier: no Reset
    CHECK(r.take() == Ev{"+12", "-12", "+09", "-09", "+12", "-12", "+0A", "-0A", "+12", "-12"});
    // PCOMM's own New Line and Rule keys still work.
    r.key(kRShift, true);
    r.tap(kEnter);
    r.key(kRShift, false);
    CHECK(r.take() == Ev{"+59", "-59", "+64", "-64", "+59", "-59"});
    r.key(kLCtrl, true);
    r.tap(kHome);
    r.key(kLCtrl, false);
    CHECK(r.take() == Ev{"+62", "-62"});

    // Enhanced keyboard: Rule is Alt+Page Down there too.
    Rig e(KeyboardType::Enhanced, "unicomp");
    e.key(kLAlt, true);
    e.tap(kPgDn);
    e.key(kLAlt, false);
    CHECK(e.take() == Ev{"+19", "+6D", "-6D", "-19"});
}

TEST_CASE("tn5250 keymap: Return is Enter, functions on Ctrl and Alt chords") {
    constexpr uint32_t kLCtrlKey = 0xE0, kRCtrlKey = 0xE4, kLAltKey = 0xE2, kLShiftKey = 0xE1;
    constexpr uint32_t kC = 0x06, kH = 0x0B, kI = 0x0C, kJ = 0x0D, kK = 0x0E, kR = 0x15, kX = 0x1B, kZ = 0x1D;
    constexpr uint32_t k1 = 0x1E, kMinus = 0x2D, kF11 = 0x44;
    for (KeyboardType type : {KeyboardType::Terminal122, KeyboardType::Enhanced}) {
        Rig tn(type, "tn5250"), pc(type, "pcomm");
        auto chord = [&](uint32_t mod, uint32_t key) {
            tn.key(mod, true);
            tn.tap(key);
            tn.key(mod, false);
            return tn.take();
        };
        auto pcomm = [&](uint32_t key) {
            pc.tap(key);
            return pc.take();
        };
        // The terminal's Alt, pressed by the PC's Alt and released around
        // the function key.
        auto alt = [](Ev inner) {
            Ev v{"+19", "-19"};
            v.insert(v.end(), inner.begin(), inner.end());
            v.insert(v.end(), {"+19", "-19"});
            return v;
        };

        // Return and keypad Enter are the terminal's Enter (PCOMM: Right Ctrl).
        const Ev enter = pcomm(kRCtrlKey);
        tn.tap(kEnter);
        CHECK(tn.take() == enter);
        tn.tap(kKpEnter);
        CHECK(tn.take() == enter);
        CHECK(chord(kLCtrlKey, kJ) == enter);

        // Ctrl only selects rules: alone it sends nothing, and it does not
        // press the Reset or Enter key at its position before a chord.
        tn.tap(kLCtrlKey);
        tn.tap(kRCtrlKey);
        CHECK(tn.take().empty());
        CHECK(chord(kLCtrlKey, kZ) == pcomm(kZ));   // no rule: the letter

        const Ev field_exit = pcomm(kEnter);
        CHECK(chord(kLCtrlKey, kK) == field_exit);
        CHECK(chord(kRCtrlKey, kK) == field_exit);
        CHECK(chord(kLAltKey, kX) == alt(field_exit));
        CHECK(chord(kLCtrlKey, kR) == pcomm(kLCtrlKey));             // Reset
        CHECK(chord(kLCtrlKey, kA) == pcomm(kEsc));                  // Attn
        CHECK(chord(kLCtrlKey, kX) == pcomm(kKpPlus));               // Field +
        CHECK(chord(kLAltKey, k1) == alt(pcomm(kF1)));               // F1
        CHECK(chord(kLAltKey, kMinus) == alt(pcomm(kF11)));          // F11

        // System Request and Help: what PCOMM's Shift+Esc and Alt+F1 send,
        // without the PC modifiers' own terminal keys.
        pc.key(kLAltKey, true);
        pc.tap(kF1);
        pc.key(kLAltKey, false);
        CHECK(chord(kLAltKey, kH) == pc.take());
        const Ev sysrq = chord(kLCtrlKey, kC);
        CHECK_FALSE(sysrq.empty());
        CHECK(sysrq.front() != "+11");

        // Return and Delete keep their terminal key whatever modifier is
        // held (review of PR 3: with a modifier they fell through to the
        // keys at their positions, Field Exit and New Line). A held Shift
        // or Alt presses its own terminal key, released around the function
        // key; Ctrl presses nothing.
        auto held = [](const char* mod, Ev inner) {
            Ev v{std::string("+") + mod, std::string("-") + mod};
            v.insert(v.end(), inner.begin(), inner.end());
            v.insert(v.end(), {std::string("+") + mod, std::string("-") + mod});
            return v;
        };
        tn.tap(kDelete);
        const Ev del = tn.take();
        CHECK(del == pcomm(kDelete));
        CHECK(chord(kLCtrlKey, kDelete) == del);
        CHECK(chord(kRCtrlKey, kDelete) == del);
        CHECK(chord(kLShiftKey, kDelete) == held("12", del));
        CHECK(chord(kLCtrlKey, kEnter) == enter);
        CHECK(chord(kRCtrlKey, kEnter) == enter);
        CHECK(chord(kLAltKey, kEnter) == alt(enter));
        // The more specific rules still win: Alt+Delete is Insert.
        CHECK(chord(kLAltKey, kDelete) == alt(pcomm(kInsert)));

        // Right Alt (AltGr) has no chords: it is the terminal's Alt, as in
        // PCOMM, so AltGr+1 and AltGr+M are not F1 and Field Minus.
        {
            constexpr uint32_t kRAltKey = 0xE6, kM = 0x10;
            for (uint32_t k : {k1, kMinus, kM, kR}) {
                pc.key(kRAltKey, true);
                pc.tap(k);
                pc.key(kRAltKey, false);
                CHECK(chord(kRAltKey, k) == pc.take());
            }
            CHECK(chord(kRAltKey, k1) != chord(kLAltKey, k1));
        }

        // Ctrl+I: Next Field, the Tab key.
        CHECK(chord(kLCtrlKey, kI) == pcomm(kTab));
        CHECK(chord(kRCtrlKey, kI) == pcomm(kTab));

        // Ctrl+Alt+J: New Line, as PCOMM's Shift+Enter between the Shift keys.
        pc.key(kLShiftKey, true);
        pc.take();
        pc.tap(kEnter);
        Ev newline = pc.take();
        pc.key(kLShiftKey, false);
        pc.take();
        tn.key(kLCtrlKey, true);
        tn.key(kLAltKey, true);
        tn.take();
        tn.tap(kJ);
        Ev got = tn.take();
        tn.key(kLAltKey, false);
        tn.key(kLCtrlKey, false);
        tn.take();
        // Each engine releases and restores its own held modifier (Shift
        // there, Alt here) around the same terminal keys.
        auto core = [](Ev v, const char* mod) {
            v.erase(std::remove_if(v.begin(), v.end(), [&](const std::string& e) { return e.substr(1) == mod; }),
                    v.end());
            return v;
        };
        if (type == KeyboardType::Terminal122) CHECK(core(got, "19") == core(newline, "12"));
    }

    // The file form builds the built-in map, and "tn5250" is a valid base.
    Keymap from_text, builtin, km;
    std::string error;
    INFO(error);
    REQUIRE(parse_keymap(keymap_file_to_toml(template_file("tn5250")), "tn5250.toml", true, from_text, error));
    REQUIRE(builtin_keymap("tn5250", true, builtin));
    check_same_keymap(from_text, builtin);
    CHECK(load_keymap("tn5250", true, km, error));
    CHECK(parse_keymap("base = \"tn5250\"\n", "k.toml", true, km, error));
}

TEST_CASE("keymap files: base, extension and names") {
    Keymap km;
    std::string error;
    CHECK(load_keymap("pcomm", true, km, error));
    CHECK(load_keymap("positional", true, km, error));
    CHECK_FALSE(load_keymap("/nonexistent/keymap.toml", true, km, error));

    // Default base is pcomm; a later rule replaces a default one.
    auto ext = parse(R"(
[[map]]
host = "Escape"
to = "reset"
[[map]]
host = "hid:0x04"
mods = "LCtrl"
to = 0x22
keyboard = "enhanced"
[[map]]
host = "Keypad Enter"
mods = "*"
to = "positional"
)");
    Rig r(KeyboardType::Enhanced, ext);
    r.tap(kEsc);
    CHECK(r.take() == Ev{"+11", "-11"});
    r.tap(kKpEnter);
    CHECK(r.take() == Ev{"+79", "-79"});
    r.key(kLCtrl, true);
    r.tap(kA);
    r.key(kLCtrl, false);
    CHECK(r.take() == Ev{"+22", "-22"});
    Rig r122(KeyboardType::Terminal122, ext);
    r122.key(kLCtrl, true);
    r122.tap(kA);                                  // enhanced-only rule
    r122.key(kLCtrl, false);
    CHECK(r122.take() == Ev{"+1C", "-1C"});

    // Every terminal function resolves on both keyboard types.
    for (const std::string& n : terminal_function_names()) {
        std::array<TerminalStroke, 2> to{};
        std::array<bool, 2> ok{};
        INFO(n);
        CHECK(terminal_target_from_name(n, to, ok));
        CHECK(ok[0]);
        CHECK(ok[1]);
    }
    uint32_t hid = 0;
    CHECK(host_key_from_name("KP_Enter", hid));
    CHECK(hid == 0x58);
    CHECK(host_key_from_name("Right Ctrl", hid));
    CHECK(hid == 0xE4);
    CHECK(host_key_from_name("F24", hid));
    CHECK(hid == 0x73);
}

TEST_CASE("keymap files: errors name the line") {
    auto fails = [](const std::string& text, const std::string& needle) {
        Keymap km;
        std::string error;
        CHECK_FALSE(parse_keymap(text, "k.toml", true, km, error));
        INFO(error);
        CHECK(error.find(needle) != std::string::npos);
    };
    fails("base = \"qwerty\"\n", "base must be");
    fails("colour = 1\n", "unknown key 'colour'");
    fails("[[map]]\nhost = \"nokey\"\nto = \"attn\"\n", "k.toml:1: unknown host key 'nokey'");
    fails("\n[[map]]\nhost = \"a\"\nto = \"warp\"\n", "k.toml:2: unknown terminal key 'warp'");
    fails("[[map]]\nhost = \"a\"\nmods = \"hyper\"\nto = \"attn\"\n", "unknown modifier 'hyper'");
    fails("[[map]]\nhost = \"a\"\n", "needs host and to");
    fails("[[map]]\nhost = \"a\"\nto = \"attn\"\nshift = \"maybe\"\n", "shift must be");
    fails("[[map]]\nhost = \"a\"\nto = \"attn\"\nkeyboard = \"3270\"\n", "keyboard must be");
    fails("[[map]]\nhost = \"a\"\nto = \"attn\"\nwhat = 1\n", "unknown key 'what'");
    fails("[[map]\n", "k.toml");
}

TEST_CASE("mac keymap: PCOMM with Return as Enter, keypad Enter as Field Exit") {
    // The file form builds the built-in map.
    const KeymapFile mac = template_file("mac");
    Keymap from_text, builtin;
    std::string error;
    INFO(error);
    REQUIRE(parse_keymap(keymap_file_to_toml(mac), "mac.toml", true, from_text, error));
    REQUIRE(builtin_keymap("mac", true, builtin));
    check_same_keymap(from_text, builtin);

    // It differs from PCOMM in the plain Return rule only, in place.
    const KeymapFile pc = template_file("pcomm");
    REQUIRE(mac.entries.size() == pc.entries.size());
    size_t differ = 0;
    for (size_t i = 0; i < pc.entries.size(); ++i) {
        const KeymapEntry& m = mac.entries[i];
        if (m.host == "KP_Enter") CHECK(m.to == "fieldexit");          // fn+Return
        if (m.host == "Enter" && m.mods == "shift") CHECK(m.to == "newline");
        if (m == pc.entries[i]) continue;
        ++differ;
        CHECK(pc.entries[i].host == "Enter");
        CHECK(pc.entries[i].mods.empty());
        CHECK(pc.entries[i].to == "fieldexit");
        CHECK(m.to == "enter");
    }
    CHECK(differ == 1);

    // As a base in a keymap file and by name.
    Keymap km;
    CHECK(parse_keymap("base = \"mac\"\n", "k.toml", true, km, error));
    CHECK(load_keymap("mac", true, km, error));
}

TEST_CASE("keymap files as text: round trip, PCOMM default, names") {
    // The PCOMM map as a file builds the built-in map, also after a round trip.
    const KeymapFile pc = template_file("pcomm");
    CHECK(pc.base == "positional");
    REQUIRE_FALSE(pc.entries.empty());
    const std::string text = keymap_file_to_toml(pc, "em34xx keymap\nline two");
    CHECK(text.rfind("# em34xx keymap\n# line two\n", 0) == 0);
    Keymap from_text, builtin;
    std::string error;
    INFO(error);
    REQUIRE(parse_keymap(text, "pcomm.toml", true, from_text, error));
    REQUIRE(builtin_keymap("pcomm", true, builtin));
    check_same_keymap(from_text, builtin);

    KeymapFile back;
    REQUIRE(parse_keymap_file(text, "pcomm.toml", back, error));
    CHECK(back.base == pc.base);
    REQUIRE(back.entries.size() == pc.entries.size());
    for (size_t i = 0; i < back.entries.size(); ++i) CHECK(back.entries[i] == pc.entries[i]);

    // The shipped file reads as entries too; numeric forms become text.
    KeymapFile f;
    REQUIRE(parse_keymap_file("base = \"none\"\n[[map]]\nhost = 0x04\nmods = [\"lctrl\", \"shift\"]\nto = 0x22\n"
                              "keyboard = \"enhanced\"\nshift = \"release\"\ntap = true\n",
                              "t", f, error));
    REQUIRE(f.entries.size() == 1);
    CHECK(f.entries[0].host == "a");
    CHECK(f.entries[0].mods == "lctrl shift");
    CHECK(f.entries[0].to == "0x22");
    CHECK(f.entries[0].keyboard == "enhanced");
    CHECK(f.entries[0].shift == "release");
    CHECK(f.entries[0].tap);
    CHECK_FALSE(parse_keymap_file("[[map]]\nhost = \"nosuchkey\"\nto = \"attn\"\n", "t", f, error));

    KeymapEntry e;
    e.host = "F1";
    e.mods = "alt";
    e.to = "help";
    CHECK(check_keymap_entry(e, error));
    e.to = "bogus";
    CHECK_FALSE(check_keymap_entry(e, error));
    CHECK(error.find("bogus") != std::string::npos);

    // Every named key reads back as itself.
    for (uint32_t hid = 0x04; hid <= 0xE7; ++hid) {
        uint32_t back_hid = 0;
        const std::string n = host_key_name(hid);
        REQUIRE(host_key_from_name(n, back_hid));
        CHECK(back_hid == hid);
    }
    CHECK(host_key_name(0x58) == "KP_Enter");
    CHECK(host_mods_text(kModLShift | kModRCtrl) == "shift ctrl");
    CHECK(host_mods_text(kModRAlt) == "altgr");
    CHECK(host_mods_text(0).empty());
}

TEST_CASE("keymap: pcomm3270 presses the 3270 legends of the 122-key keyboard") {
    // PCOMM/3270's defaults (S20H-1773 5.1.2) -> the 122-key positions with
    // those 3270 legends (5.1.1), as the coax controller decodes them.
    CHECK(keymap_for_3270("pcomm") == "pcomm3270");
    CHECK(keymap_for_3270("mac") == "mac3270");
    CHECK(keymap_for_3270("my.toml") == "my.toml");
    Rig r(KeyboardType::Terminal122, "pcomm3270");
    r.tap(kEsc);
    CHECK(r.take() == Ev{"+05", "-05"});          // Attn
    r.tap(kPause);
    CHECK(r.take() == Ev{"+06", "-06"});          // Clear
    r.tap(kEnd);
    CHECK(r.take() == Ev{"+0B", "-0B"});          // Erase EOF
    r.tap(kInsert);
    CHECK(r.take() == Ev{"+65", "-65"});          // Insert
    r.key(kLAlt, true);
    r.take();
    r.tap(kInsert);
    CHECK(r.take() == Ev{"-19", "+67", "-67", "+19"});   // PA1, the terminal's Alt released around it
    r.tap(kHome);
    CHECK(r.take() == Ev{"-19", "+6E", "-6E", "+19"});   // PA2
    r.key(kLAlt, false);
    r.take();
    r.tap(kHome);
    CHECK(r.take() == Ev{"+19", "+62", "-62", "-19"});   // Home: Alt+Rule
    r.key(kLShift, true);
    r.take();
    r.tap(kPgUp);
    CHECK(r.take() == Ev{"-12", "+19", "+6F", "-6F", "-19", "+12"});   // PA3: Alt+Jump
    r.key(kLShift, false);
    r.take();
    r.tap(kPgDn);
    CHECK(r.take().empty());
    r.tap(kEnter);
    CHECK(r.take() == Ev{"+5A", "-5A"});          // New Line
    Rig mac(KeyboardType::Terminal122, "mac3270");
    mac.tap(kEnter);
    CHECK(mac.take() == Ev{"+58", "-58"});        // Return is Enter
}
