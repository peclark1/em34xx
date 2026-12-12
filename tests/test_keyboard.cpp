// SPDX-License-Identifier: GPL-3.0-or-later
#include "hw/keyboard_interface.hpp"
#include "machine/clipboard_paste.hpp"
#include "machine/qcmd_queue.hpp"
#include "tn5250/qcmd_screen_decode.hpp"
#include "input/keyboard_ids.hpp"
#include "input/set3_keyboard.hpp"

#include <doctest/doctest.h>

#include <set>
#include <vector>

using namespace em34xx;

namespace {

std::vector<uint8_t> drain(Set3Keyboard& k) {
    std::vector<uint8_t> v;
    while (k.has_output()) v.push_back(k.read_output());
    return v;
}

using Bytes = std::vector<uint8_t>;

void press(Set3Keyboard& k, uint32_t hid, bool down) {
    HostKeyEvent ev;
    ev.hid_usage = hid;
    ev.pressed = down;
    k.host_key(ev);
}

} // namespace

TEST_CASE("keyboard type parsing") {
    KeyboardType t = KeyboardType::Enhanced;
    CHECK(parse_keyboard_type("122", t));
    CHECK(t == KeyboardType::Terminal122);
    CHECK(parse_keyboard_type("Terminal", t));
    CHECK(t == KeyboardType::Terminal122);
    CHECK(parse_keyboard_type("enhanced", t));
    CHECK(t == KeyboardType::Enhanced);
    CHECK(parse_keyboard_type("101", t));
    CHECK(parse_keyboard_type("102", t));
    CHECK(t == KeyboardType::Enhanced);
    CHECK_FALSE(parse_keyboard_type("84", t));
    CHECK(std::string(keyboard_type_name(KeyboardType::Terminal122)) == "122");
    CHECK(std::string(keyboard_type_name(KeyboardType::Enhanced)) == "enhanced");
}

TEST_CASE("keyboard ID table") {
    uint8_t a = 0, b = 0;
    REQUIRE(keyboard_id_bytes(KeyboardType::Terminal122, "us", a, b));
    CHECK(a == 0xBF);
    CHECK(b == 0xBF);   // 10111111
    REQUIRE(keyboard_id_bytes(KeyboardType::Enhanced, "us", a, b));
    CHECK(a == 0x7F);
    CHECK(b == 0x7F);   // 01111111
    REQUIRE(keyboard_id_bytes(KeyboardType::Terminal122, "de", a, b));
    CHECK(b == 0xBE);
    REQUIRE(keyboard_id_bytes(KeyboardType::Enhanced, "UK", a, b));
    CHECK(b == 0x6C);
    REQUIRE(keyboard_id_bytes(KeyboardType::Enhanced, "be", a, b));
    CHECK(b == 0x7D);
    REQUIRE(keyboard_id_bytes(KeyboardType::Terminal122, "fi", a, b));  // alias of se
    CHECK(b == 0xAF);
    REQUIRE(keyboard_id_bytes(KeyboardType::Enhanced, "hu", a, b));
    CHECK(b == 0x41);
    // No 122-key Hungarian keyboard, no Enhanced data-entry keyboard.
    CHECK_FALSE(keyboard_id_bytes(KeyboardType::Terminal122, "hu", a, b));
    CHECK_FALSE(keyboard_id_bytes(KeyboardType::Enhanced, "us-dataentry", a, b));
    CHECK_FALSE(keyboard_id_bytes(KeyboardType::Enhanced, "xx", a, b));

    // Names are unique, lowercase, and every pair follows the type rule.
    const auto& ls = keyboard_layouts();
    CHECK(ls.size() >= 30);
    for (size_t i = 0; i < ls.size(); ++i) {
        for (const char* p = ls[i].name; *p; ++p) CHECK_FALSE((*p >= 'A' && *p <= 'Z'));
        for (size_t j = i + 1; j < ls.size(); ++j) CHECK(std::string(ls[i].name) != ls[j].name);
        if (ls[i].id122) CHECK((ls[i].id122 & 0xC0) == 0x80);
        if (ls[i].id_enhanced) CHECK((ls[i].id_enhanced & 0xC0) == 0x40);
        if (ls[i].id122 && ls[i].id_enhanced) CHECK(ls[i].id122 == (ls[i].id_enhanced ^ 0xC0));
    }
}

TEST_CASE("reset and BAT") {
    Set3Keyboard k(KeyboardType::Terminal122, 0xBF, 0xBE);
    k.power_on();
    CHECK(drain(k) == Bytes{0xAA, 0xBF, 0xBE});

    k.set_bat_sends_id(false);
    k.host_write(0xFF);
    CHECK(drain(k) == Bytes{0xFA, 0xAA});

    Set3Keyboard e(KeyboardType::Enhanced, 0x7F, 0x7F);
    e.power_on();
    CHECK(drain(e) == Bytes{0xAA});
}

TEST_CASE("read ID, echo, resend, unknown command") {
    Set3Keyboard k(KeyboardType::Enhanced, 0x7F, 0x6C);
    k.power_on();
    drain(k);
    k.host_write(0xF2);
    CHECK(drain(k) == Bytes{0xFA, 0x7F, 0x6C});
    k.host_write(0xEE);
    CHECK(drain(k) == Bytes{0xEE});
    k.host_write(0xFE);
    CHECK(drain(k) == Bytes{0xEE});
    k.host_write(0xEF);
    CHECK(drain(k) == Bytes{0xFE});
}

TEST_CASE("scan-code set select") {
    Set3Keyboard k;
    k.power_on();
    drain(k);
    k.host_write(0xF0);
    k.host_write(0x00);
    CHECK(drain(k) == Bytes{0xFA, 0xFA, 0x03});
    k.host_write(0xF0);
    k.host_write(0x03);
    CHECK(drain(k) == Bytes{0xFA, 0xFA});
    k.host_write(0xF0);
    k.host_write(0x07);
    CHECK(drain(k) == Bytes{0xFA, 0xFE});
}

TEST_CASE("set-3 default make/break") {
    Set3Keyboard k(KeyboardType::Enhanced, 0x7F, 0x7F);
    k.power_on();
    drain(k);
    // A letter is typematic make-only: no break code.
    press(k, 0x04, true);   // a
    press(k, 0x04, false);
    CHECK(drain(k) == Bytes{0x1C});
    // Shift is make/break.
    press(k, 0xE1, true);
    press(k, 0xE1, false);
    CHECK(drain(k) == Bytes{0x12, 0xF0, 0x12});
    // Esc on the Enhanced keyboard.
    press(k, 0x29, true);
    CHECK(drain(k) == Bytes{0x08});
    CHECK(Set3Keyboard::default_key_mode(0x14) == Set3Keyboard::MakeBreak);
    CHECK(Set3Keyboard::default_key_mode(0x07) == Set3Keyboard::MakeOnly);
}

TEST_CASE("122-key host mapping") {
    CHECK(Set3Keyboard::hid_to_set3(KeyboardType::Terminal122, 0x68) == 0x08);  // F13
    CHECK(Set3Keyboard::hid_to_set3(KeyboardType::Terminal122, 0x73) == 0x5F);  // F24
    CHECK(Set3Keyboard::hid_to_set3(KeyboardType::Terminal122, 0x29) == 0x05);  // Esc
    CHECK(Set3Keyboard::hid_to_set3(KeyboardType::Terminal122, 0x3A) == 0x07);  // F1
    CHECK(Set3Keyboard::hid_to_set3(KeyboardType::Enhanced, 0x29) == 0x08);
    CHECK(Set3Keyboard::hid_to_set3(KeyboardType::Enhanced, 0x68) == 0x00);
    CHECK(Set3Keyboard::hid_to_set3(KeyboardType::Enhanced, 0x31) == 0x5C);
    CHECK(Set3Keyboard::hid_to_set3(KeyboardType::Terminal122, 0x31) == 0x53);
    CHECK(Set3Keyboard::hid_to_set3(KeyboardType::Enhanced, 0x1000) == 0x00);
}

TEST_CASE("FA on the Enhanced keyboard sets all keys") {
    Set3Keyboard k(KeyboardType::Enhanced, 0x7F, 0x7F);
    k.set_bat_sends_id(false);
    k.power_on();
    drain(k);
    k.host_write(0xFA);
    CHECK(drain(k) == Bytes{0xFA});
    CHECK(k.key_mode(0x21) == Set3Keyboard::TypematicMakeBreak);
}

TEST_CASE("key mode commands") {
    Set3Keyboard k;
    k.set_bat_sends_id(false);
    k.power_on();
    drain(k);

    k.host_write(0xF8);  // all make/break
    CHECK(drain(k) == Bytes{0xFA});
    press(k, 0x04, true);
    press(k, 0x04, false);
    CHECK(drain(k) == Bytes{0x1C, 0xF0, 0x1C});

    k.host_write(0xF9);  // all make-only
    press(k, 0xE1, true);
    press(k, 0xE1, false);
    CHECK(drain(k) == Bytes{0xFA, 0x12});

    // FC <codes> : those keys make/break; the list ends at the next command.
    k.host_write(0xFC);
    k.host_write(0x1C);
    k.host_write(0x32);
    k.host_write(0xF4);
    CHECK(drain(k) == Bytes{0xFA, 0xFA, 0xFA, 0xFA});
    CHECK(k.key_mode(0x1C) == Set3Keyboard::MakeBreak);
    CHECK(k.key_mode(0x32) == Set3Keyboard::MakeBreak);
    CHECK(k.key_mode(0x21) == Set3Keyboard::MakeOnly);
    press(k, 0x05, true);   // b
    press(k, 0x05, false);
    press(k, 0x06, true);   // c
    press(k, 0x06, false);
    CHECK(drain(k) == Bytes{0x32, 0xF0, 0x32, 0x21});

    // 122-key terminal keyboard: FA behaves as FB (key list, typematic,
    // no break code).
    k.host_write(0xFA);
    k.host_write(0x61);
    k.host_write(0x6A);
    CHECK(drain(k) == Bytes{0xFA, 0xFA, 0xFA});
    CHECK(k.key_mode(0x61) == Set3Keyboard::Typematic);
    CHECK(k.key_mode(0x6A) == Set3Keyboard::Typematic);
    CHECK(k.key_mode(0x21) == Set3Keyboard::MakeOnly);
    k.host_write(0xF4);
    drain(k);
    press(k, 0x50, true);   // cursor left (set 3 61): make only, no F0 61
    press(k, 0x50, false);
    CHECK(drain(k) == Bytes{0x61});
    k.host_write(0xF7);
    CHECK(k.key_mode(0x21) == Set3Keyboard::Typematic);
    k.host_write(0xF6);  // defaults
    CHECK(k.key_mode(0x12) == Set3Keyboard::MakeBreak);
    CHECK(k.key_mode(0x1C) == Set3Keyboard::Typematic);
    drain(k);

    // F5 disables scanning; F4 re-enables.
    k.host_write(0xF5);
    press(k, 0x04, true);
    press(k, 0x04, false);
    CHECK(drain(k) == Bytes{0xFA});
    k.host_write(0xF4);
    press(k, 0x04, true);
    CHECK(drain(k) == Bytes{0xFA, 0x1C});
}

TEST_CASE("typematic repeat") {
    Set3Keyboard k;
    k.set_bat_sends_id(false);
    k.power_on();
    drain(k);
    k.host_write(0xF3);
    k.host_write(0x00);  // 30 cps (33.4 ms), 250 ms delay
    CHECK(drain(k) == Bytes{0xFA, 0xFA});
    press(k, 0x04, true);
    press(k, 0x04, true);  // host auto-repeat is ignored
    CHECK(drain(k) == Bytes{0x1C});
    k.advance_us(249000);
    CHECK_FALSE(k.has_output());
    k.advance_us(1000);
    CHECK(drain(k) == Bytes{0x1C});
    k.advance_us(33360 * 2);
    CHECK(drain(k) == Bytes{0x1C, 0x1C});
    press(k, 0x04, false);
    k.advance_us(1000000);
    CHECK_FALSE(k.has_output());
    // Make-only keys do not repeat.
    press(k, 0x3A, true);   // F1
    k.advance_us(1000000);
    CHECK(drain(k) == Bytes{0x07});
}

TEST_CASE("LEDs") {
    Set3Keyboard k;
    k.power_on();
    drain(k);
    k.host_write(0xED);
    k.host_write(0x05);
    CHECK(drain(k) == Bytes{0xFA, 0xFA});
    CHECK(k.scroll_lock_led());
    CHECK_FALSE(k.num_lock_led());
    CHECK(k.caps_lock_led());
    k.host_write(0xED);
    k.host_write(0x08);  // out of range
    CHECK(drain(k) == Bytes{0xFA, 0xFE});
    CHECK(k.leds() == 0x05);
    k.host_write(0x02);
    CHECK(drain(k) == Bytes{0xFA});
    CHECK(k.leds() == 0x02);
}

TEST_CASE("buffer overrun") {
    Set3Keyboard k;
    k.set_bat_sends_id(false);
    k.power_on();
    drain(k);
    for (uint8_t i = 0; i < 20; ++i) {
        k.key(uint8_t(0x15 + i), true);
    }
    auto out = drain(k);
    REQUIRE(out.size() == Set3Keyboard::kBufferLimit + 1);
    CHECK(out.back() == 0x00);
}

TEST_CASE("unread command responses are bounded") {
    Set3Keyboard k;
    k.set_bat_sends_id(false);
    k.power_on();
    drain(k);
    k.key(0x1C, true);
    for (int i = 0; i < 10000; ++i) k.host_write(0xEE);  // echo, never read
    CHECK(k.output_size() == Set3Keyboard::kResponseLimit + 1);
    // The oldest bytes are kept, in order, and the keyboard still works.
    CHECK(k.read_output() == 0x1C);
    CHECK(k.read_output() == 0xEE);
    drain(k);
    k.host_write(0xF2);
    CHECK(drain(k) == Bytes{0xFA, 0xBF, 0xBF});
    // A reset recovers from a full queue.
    for (int i = 0; i < 10000; ++i) k.host_write(0xEE);
    k.host_write(0xFF);
    CHECK(drain(k) == Bytes{0xFA, 0xAA, 0x1C});   // 1C is still held
}

TEST_CASE("a key held through a reset is reported after the self-test") {
    Set3Keyboard k;
    k.set_bat_sends_id(false);
    k.power_on();
    drain(k);
    k.key(0x60, true);
    drain(k);
    k.host_write(0xFF);
    CHECK(drain(k) == Bytes{0xFA, 0xAA, 0x60});
    // Released afterwards: the break follows as usual (Down is make/break
    // only when set so; by default it sends nothing on release).
    k.key(0x60, false);
    k.key(0x60, true);
    CHECK(drain(k) == Bytes{0x60});
}

TEST_CASE("Shift+F1..F12 enters F13..F24 on the 122-key keyboard") {
    Set3Keyboard k(KeyboardType::Terminal122, 0xBF, 0xBF);
    k.power_on();
    drain(k);
    // Make F13 (08) make/break so that its break code is visible.
    k.host_write(0xFC);
    k.host_write(0x08);
    k.host_write(0xF4);
    drain(k);

    press(k, 0xE1, true);   // Left Shift
    CHECK(drain(k) == Bytes{0x12});
    press(k, 0x3A, true);   // F1
    CHECK(drain(k) == Bytes{0xF0, 0x12, 0x08});
    press(k, 0x3A, false);
    CHECK(drain(k) == Bytes{0xF0, 0x08, 0x12});
    press(k, 0xE1, false);
    CHECK(drain(k) == Bytes{0xF0, 0x12});

    // Shift+F12 -> F24 (5F, make-only by default); Shift released first.
    press(k, 0xE5, true);   // Right Shift
    press(k, 0x45, true);
    CHECK(drain(k) == Bytes{0x59, 0xF0, 0x59, 0x5F});
    press(k, 0xE5, false);  // invisible: the terminal already saw it released
    press(k, 0x45, false);
    CHECK(drain(k).empty());

    // Unshifted F1 stays F1.
    press(k, 0x3A, true);
    press(k, 0x3A, false);
    CHECK(drain(k) == Bytes{0x07});
}

TEST_CASE("Shift+F13 mapping can be disabled and does not apply to Enhanced keyboards") {
    for (int variant = 0; variant < 2; ++variant) {
        const bool enhanced = variant == 1;
        Set3Keyboard k(enhanced ? KeyboardType::Enhanced : KeyboardType::Terminal122, 0xAB, 0x83);
        if (!enhanced) k.set_shift_fkeys(false);
        k.power_on();
        drain(k);
        press(k, 0xE1, true);
        press(k, 0x3A, true);
        press(k, 0x3A, false);
        press(k, 0xE1, false);
        CHECK(drain(k) == Bytes{0x12, 0x07, 0xF0, 0x12});
    }
}

TEST_CASE("Shifted upper-row key repeats as itself") {
    Set3Keyboard k(KeyboardType::Terminal122, 0xBF, 0xBF);
    k.power_on();
    drain(k);
    k.host_write(0xFB);   // make F13 typematic
    k.host_write(0x08);
    k.host_write(0xF4);
    drain(k);
    press(k, 0xE1, true);
    press(k, 0x3A, true);
    CHECK(drain(k) == Bytes{0x12, 0xF0, 0x12, 0x08});
    k.advance_us(600000);   // past the 500 ms delay
    const Bytes rep = drain(k);
    REQUIRE_FALSE(rep.empty());
    for (uint8_t b : rep) CHECK(b == 0x08);
    press(k, 0x3A, false);
    CHECK(drain(k) == Bytes{0x12});
}

TEST_CASE("cursor keys per key mode: make-only, make/break, typematic") {
    // The 3477 firmware programs the 122-key keyboard with F6, FD (make
    // only) 5A 58 11 7C, FB (typematic) <editing and keypad keys> and
    // FA 61 6A (horizontal cursor keys typematic; FA = FB on this keyboard).
    Set3Keyboard k;
    k.set_bat_sends_id(false);
    k.power_on();
    k.host_write(0xF9);   // everything make-only
    k.host_write(0xFA);
    k.host_write(0x61);
    k.host_write(0x6A);
    k.host_write(0xFC);   // up arrow make/break
    k.host_write(0x63);
    k.host_write(0xF3);
    k.host_write(0x20);   // 30 cps (33.36 ms), 500 ms delay
    k.host_write(0xF4);
    drain(k);
    constexpr uint32_t kRight = 0x4F, kDown = 0x51, kUp = 0x52;

    // Make-only: one make, no repeat, no break however long it is held.
    press(k, kDown, true);
    k.advance_us(2000000);
    press(k, kDown, false);
    CHECK(drain(k) == Bytes{0x60});

    // Make/break: make and break, no repeat.
    press(k, kUp, true);
    k.advance_us(2000000);
    press(k, kUp, false);
    CHECK(drain(k) == Bytes{0x63, 0xF0, 0x63});

    // Typematic (no break): a short tap is one make...
    press(k, kRight, true);
    k.advance_us(150000);
    press(k, kRight, false);
    CHECK(drain(k) == Bytes{0x6A});
    // ...a hold repeats after the delay, at the rate, and stops at release.
    press(k, kRight, true);
    k.advance_us(499000);
    CHECK(drain(k) == Bytes{0x6A});
    k.advance_us(1000 + 2 * 33360);
    CHECK(drain(k) == Bytes{0x6A, 0x6A, 0x6A});
    press(k, kRight, false);
    k.advance_us(1000000);
    CHECK_FALSE(k.has_output());
}

TEST_CASE("typematic runs in emulated time (3477 keyboard interface)") {
    // Repeats follow the machine's cycles, not the wall clock: a machine
    // running slower or faster than real time keeps the terminal's timing.
    const uint64_t hz = 7477312;
    KeyboardInterface kif(hz, KeyboardType::Terminal122, 0xBF, 0xBF);
    kif.reset();
    Set3Keyboard& k = kif.keyboard();
    drain(k);
    k.host_write(0xF3);
    k.host_write(0x00);   // 30 cps, 250 ms delay
    drain(k);
    press(k, 0x04, true);   // a: typematic by default
    CHECK(drain(k) == Bytes{0x1C});
    // 249 ms of machine time in small steps (the keyboard line stays held,
    // so nothing is delivered to the interface's receive register).
    for (int i = 0; i < 249; ++i) kif.tick(hz / 1000);
    CHECK_FALSE(k.has_output());
    for (int i = 0; i < 2; ++i) kif.tick(hz / 1000);
    CHECK(k.output_size() == 1);
}

TEST_CASE("terminal function keys bypass the host keymap (toolbar Attn, SysRq, Reset)") {
    Set3Keyboard k(KeyboardType::Enhanced, 0x7F, 0x7F);
    k.power_on();
    drain(k);
    REQUIRE(k.terminal_key("attn", true));
    REQUIRE(k.terminal_key("attn", false));
    CHECK(drain(k) == Bytes{0x08});              // Enhanced Attn: Esc position, make-only
    // The host's Shift is held: Attn releases the terminal Shift around it.
    press(k, 0xE1, true);
    CHECK(drain(k) == Bytes{0x12});
    REQUIRE(k.terminal_key("attn", true));
    REQUIRE(k.terminal_key("attn", false));
    CHECK(drain(k) == Bytes{0xF0, 0x12, 0x08, 0x12});
    press(k, 0xE1, false);
    drain(k);
    // SysRq on the Enhanced keyboard is Alt + Print Screen.
    REQUIRE(k.terminal_key("sysrq", true));
    REQUIRE(k.terminal_key("sysrq", false));
    const Bytes sysrq = drain(k);
    REQUIRE(sysrq.size() >= 2);
    CHECK(sysrq[0] == 0x19);                     // Left Alt make first
    CHECK(sysrq[1] == 0x57);
    CHECK(k.terminal_key("reset", true));
    CHECK(k.terminal_key("reset", false));
    CHECK_FALSE(k.terminal_key("no such key", true));
}

TEST_CASE("Esc and the toolbar Attn share set-3 05 without blocking each other (122-key)") {
    // Both GUI paths end at the same terminal key; a reference left behind by
    // one would silently swallow the other.
    Set3Keyboard k(KeyboardType::Terminal122, 0xBF, 0xBF);
    k.power_on();
    drain(k);
    std::string error;
    REQUIRE(k.set_host_keymap("pcomm", false, error));
    for (int round = 0; round < 2; ++round) {
        press(k, 0x29, true);   // Esc
        press(k, 0x29, false);
        CHECK(drain(k) == Bytes{0x05});
        REQUIRE(k.terminal_key("attn", true));
        REQUIRE(k.terminal_key("attn", false));
        CHECK(drain(k) == Bytes{0x05});
    }
    // Toolbar Attn while the host Esc is still down: the key is already made.
    press(k, 0x29, true);
    CHECK(drain(k) == Bytes{0x05});
    REQUIRE(k.terminal_key("attn", true));
    REQUIRE(k.terminal_key("attn", false));
    press(k, 0x29, false);
    drain(k);
    REQUIRE(k.terminal_key("attn", true));
    REQUIRE(k.terminal_key("attn", false));
    CHECK(drain(k) == Bytes{0x05});
}

TEST_CASE("host keymap replaced at run time") {
    Set3Keyboard k(KeyboardType::Enhanced, 0x7F, 0x7F);
    k.power_on();
    drain(k);
    std::string err;
    REQUIRE(k.set_host_keymap("pcomm", true, err));
    press(k, 0x28, true);   // Enter -> Field Exit (5A) under pcomm
    press(k, 0x28, false);
    const Bytes pcomm = drain(k);
    REQUIRE_FALSE(pcomm.empty());
    CHECK(pcomm[0] == 0x5A);
    CHECK_FALSE(k.set_host_keymap("/no/such/keymap.toml", true, err));
    CHECK_FALSE(err.empty());
}


TEST_CASE("clipboard paste: supported printable US ASCII maps to unique keyboard strokes") {
    std::set<std::pair<uint32_t, bool>> seen;
    for (unsigned c = 0x20; c <= 0x7e; ++c) {
        const auto s = paste_stroke(c);
        INFO(c);
        if (c == '^') { CHECK(s.hid == 0); continue; }
        REQUIRE(s.hid != 0);
        CHECK(seen.emplace(s.hid, s.shift).second);
        CHECK(Set3Keyboard::hid_to_set3(KeyboardType::Terminal122, s.hid) != 0);
        CHECK(Set3Keyboard::hid_to_set3(KeyboardType::Enhanced, s.hid) != 0);
    }
    CHECK(seen.size() == 94);
    CHECK(paste_stroke('A').hid == 0x04);
    CHECK(paste_stroke('A').shift);
    CHECK(paste_stroke('a').hid == 0x04);
    CHECK_FALSE(paste_stroke('a').shift);
    CHECK(paste_stroke('*').hid == 0x25);
    CHECK(paste_stroke('*').shift);
    CHECK(paste_stroke('(').hid == 0x26);
    CHECK(paste_stroke(')').hid == 0x27);
    CHECK(paste_stroke('\'').hid == 0x34);
    CHECK_FALSE(paste_stroke('\'').shift);
    CHECK(paste_stroke('"').hid == 0x34);
    CHECK(paste_stroke('"').shift);
    for (unsigned c = 0; c < 0x20; ++c) CHECK(paste_stroke(c).hid == 0);
    CHECK(paste_stroke(0x7f).hid == 0);
    CHECK(paste_stroke(0x100).hid == 0);
}

TEST_CASE("clipboard paste: validate, queue, replace and cancel without Enter") {
    ClipboardPaste p;
    REQUIRE(p.start(std::u16string_view(u"A*\r\n")));
    auto a = p.next();
    REQUIRE(a);
    CHECK(a->hid == 0x04);
    CHECK(a->shift);
    auto star = p.next();
    REQUIRE(star);
    CHECK(star->hid == 0x25);
    CHECK(star->shift);
    CHECK(p.empty());
    CHECK_FALSE(p.next().has_value());

    REQUIRE(p.start(std::wstring_view(L"ABC")));
    CHECK_FALSE(p.start(std::string_view("X\n^")));
    CHECK(p.empty());
    CHECK_FALSE(p.start(std::string_view("ABC^DEF")));
    CHECK(p.empty());
    CHECK_FALSE(p.start(std::u16string_view(u"A\u00e9")));
    CHECK_FALSE(p.start(std::string_view("A\0B", 3)));
    CHECK_FALSE(p.start(std::string_view(std::string(kClipboardPasteMaxChars + 1, 'x'))));
    CHECK(p.empty());
    REQUIRE(p.start(std::string_view("ABC")));
    REQUIRE(p.next());
    p.cancel();
    CHECK(p.empty());
    REQUIRE(p.start(std::string_view("\r\n")));
    CHECK(p.empty());
}

TEST_CASE("clipboard paste: keyboard positions generate explicit Shift without host actions") {
    for (auto type : {KeyboardType::Terminal122, KeyboardType::Enhanced}) {
        uint8_t id1 = 0, id2 = 0;
        REQUIRE(keyboard_id_bytes(type, "us", id1, id2));
        Set3Keyboard k(type, id1, id2);
        k.power_on();
        drain(k);
        std::string error;
        REQUIRE(k.set_host_keymap("pcomm", true, error));
        const auto upper = paste_stroke('A'), lower = paste_stroke('a'), star = paste_stroke('*');
        REQUIRE(k.paste_key(upper.hid, upper.shift));
        CHECK(drain(k) == Bytes{0x12, 0x1c, 0xf0, 0x12});
        REQUIRE(k.paste_key(lower.hid, lower.shift));
        CHECK(drain(k) == Bytes{0x1c});
        REQUIRE(k.paste_key(star.hid, star.shift));
        CHECK(drain(k) == Bytes{0x12, 0x3e, 0xf0, 0x12});
        k.advance_us(1000000);
        CHECK(drain(k).empty());

        // An application shortcut releases held Ctrl without Enter or Reset.
        for (uint32_t hid : {0xe0u, 0xe4u}) {
            k.host_key(HostKeyEvent{hid, true, ""});
            k.host_key(HostKeyEvent{hid, false, "", true});
            CHECK(drain(k).empty());
        }
        // A real Right Ctrl tap still performs Enter.
        press(k, 0xe4, true);
        press(k, 0xe4, false);
        CHECK(drain(k) == Bytes{0x58});
    }
}


TEST_CASE("clipboard paste: twinax keyboard interface forwards typing to the keyboard") {
    KeyboardInterface interface(12000000, KeyboardType::Terminal122, 0xBF, 0xBF);
    interface.keyboard().power_on();
    drain(interface.keyboard());
    KeyboardSink& sink = interface;
    const auto s = paste_stroke('A');
    REQUIRE(sink.paste_key(s.hid, s.shift));
    CHECK(drain(interface.keyboard()) == Bytes{0x12, 0x1c, 0xf0, 0x12});
}

TEST_CASE("clipboard paste: reserve a complete stroke before queuing bytes") {
    Set3Keyboard k;
    k.power_on();
    drain(k);
    // Thirteen ordinary makes leave too little space for Shift + A + break.
    for (size_t i = 0; i < 13; ++i) REQUIRE(k.paste_key(0x04, false));
    CHECK_FALSE(k.paste_key(0x04, true));
    CHECK(drain(k) == Bytes(13, 0x1c));
    // Exactly enough space is accepted, but nothing more.
    for (size_t i = 0; i < 12; ++i) REQUIRE(k.paste_key(0x04, false));
    REQUIRE(k.paste_key(0x04, true));
    CHECK_FALSE(k.paste_key(0x04, false));
    Bytes expected(12, 0x1c);
    expected.insert(expected.end(), {0x12, 0x1c, 0xf0, 0x12});
    CHECK(drain(k) == expected);
    // Firmware may also require a break for the character.
    k.host_write(0xf8);
    drain(k);
    for (size_t i = 0; i < 4; ++i) REQUIRE(k.paste_key(0x04, false));
    CHECK_FALSE(k.paste_key(0x04, true));
    CHECK(k.output_size() == 12);
    drain(k);
    REQUIRE(k.paste_key(0x04, true));
    CHECK(drain(k) == Bytes{0x12, 0x1c, 0xf0, 0x1c, 0xf0, 0x12});
}

TEST_CASE("clipboard paste: reject unavailable keyboards without emitting bytes") {
    for (auto type : {KeyboardType::Terminal122, KeyboardType::Enhanced}) {
        uint8_t id1 = 0, id2 = 0;
        REQUIRE(keyboard_id_bytes(type, "de", id1, id2));
        Set3Keyboard k(type, id1, id2);
        k.power_on();
        drain(k);
        CHECK_FALSE(k.paste_key(0x04, true));
        CHECK(drain(k).empty());
        REQUIRE(keyboard_id_bytes(type, "us", id1, id2));
        k.set_id(id1, id2);
        k.host_write(0xf5);
        drain(k);
        CHECK_FALSE(k.paste_key(0x04, true));
        CHECK(drain(k).empty());
        k.host_write(0xf4);
        drain(k);
        press(k, 0xe1, true);
        drain(k);
        CHECK_FALSE(k.paste_key(0x04, false));
        CHECK(drain(k).empty());
        press(k, 0xe1, false);
        drain(k);
        REQUIRE(k.paste_key(0x04, true));
        CHECK(drain(k) == Bytes{0x12, 0x1c, 0xf0, 0x12});
    }
}

TEST_CASE("clipboard paste: bypass custom host key assignments") {
    Set3Keyboard k;
    k.power_on();
    drain(k);
    auto km = std::make_shared<Keymap>();
    std::string error;
    REQUIRE(parse_keymap("base = \"none\"\n[[map]]\nhost = \"a\"\nto = \"enter\"\n",
                         "paste-test.toml", true, *km, error));
    k.set_keymap(km);
    press(k, 0x04, true);
    press(k, 0x04, false);
    const auto normal = drain(k);
    REQUIRE_FALSE(normal.empty());
    CHECK(normal[0] != 0x1c);
    REQUIRE(k.paste_key(0x04, false));
    CHECK(drain(k) == Bytes{0x1c});
}


TEST_CASE("adaptive clipboard paste waits for actual acceptance and modifier drain") {
    ClipboardPaste q;
    REQUIRE(q.start(std::string_view("AAa")));
    PasteFlow flow;
    PasteFeedback f;
    f.supported = f.online = f.modifiers_clear = true;
    f.inhibited = false;
    f.session = 1;
    std::vector<PasteStroke> injected;
    const auto pos = [](uint32_t hid) { return Set3Keyboard::hid_to_set3(KeyboardType::Terminal122, hid); };
    const auto inject = [&](PasteStroke s) { injected.push_back(s); return true; };
    REQUIRE(flow.start(std::move(q), 0, f));
    flow.advance(39, f, true, pos, inject);
    CHECK(injected.empty());
    flow.advance(40, f, true, pos, inject);
    REQUIRE(injected.size() == 1);
    flow.advance(100, f, true, pos, inject);
    CHECK(injected.size() == 1);   // no timer-based advance
    ++f.events; f.accepted = true; f.position = 0x1c; f.shift = true;
    f.modifiers_clear = false;
    flow.advance(101, f, true, pos, inject);
    CHECK(injected.size() == 1);
    f.modifiers_clear = true;
    flow.advance(102, f, false, pos, inject);
    CHECK(injected.size() == 1);
    flow.advance(103, f, true, pos, inject);
    REQUIRE(injected.size() == 2);
    ++f.events;
    flow.advance(104, f, true, pos, inject);
    REQUIRE(injected.size() == 3);
    CHECK_FALSE(injected.back().shift);
    CHECK(flow.status() == PasteStatus::Running);
    ++f.events; f.shift = false;
    flow.advance(105, f, true, pos, inject);
    CHECK(flow.status() == PasteStatus::Complete);
    CHECK_FALSE(flow.working());
}

TEST_CASE("adaptive clipboard paste never retries unconfirmed or rejected strokes") {
    for (int failure = 0; failure < 5; ++failure) {
        ClipboardPaste q;
        REQUIRE(q.start(std::string_view("ab")));
        PasteFlow flow;
        PasteFeedback f;
        f.supported = f.online = f.modifiers_clear = true;
        f.inhibited = false;
        f.session = 1;
        unsigned count = 0;
        const auto pos = [](uint32_t hid) { return Set3Keyboard::hid_to_set3(KeyboardType::Terminal122, hid); };
        const auto inject = [&](PasteStroke) { ++count; return true; };
        REQUIRE(flow.start(std::move(q), 0, f));
        flow.advance(40, f, true, pos, inject);
        REQUIRE(count == 1);
        if (failure == 0) {
            flow.advance(5040, f, true, pos, inject); // timeout
        } else {
            ++f.events; f.accepted = true; f.position = 0x1c;
            if (failure == 1) f.accepted = false;
            if (failure == 2) f.position = 0x32;
            if (failure == 3) ++f.events;
            if (failure == 4) ++f.session;
            flow.advance(41, f, true, pos, inject);
        }
        CHECK(flow.status() == PasteStatus::Failed);
        CHECK_FALSE(flow.working());
        flow.advance(10000, f, true, pos, inject);
        CHECK(count == 1);
    }
}

TEST_CASE("adaptive clipboard paste drains a cancelled stroke before restart") {
    ClipboardPaste q;
    REQUIRE(q.start(std::string_view("ab")));
    PasteFlow flow;
    PasteFeedback f;
    f.supported = f.online = f.modifiers_clear = true;
    f.inhibited = false;
    f.session = 1;
    unsigned count = 0;
    const auto pos = [](uint32_t hid) { return Set3Keyboard::hid_to_set3(KeyboardType::Terminal122, hid); };
    const auto inject = [&](PasteStroke) { ++count; return true; };
    REQUIRE(flow.start(q, 0, f));
    flow.advance(40, f, true, pos, inject);
    flow.cancel();
    CHECK(flow.status() == PasteStatus::Idle);
    CHECK(flow.working());
    REQUIRE(flow.start(q, 41, f));
    CHECK(flow.status() == PasteStatus::Running);
    flow.advance(41, f, true, pos, inject);
    CHECK(count == 1);
    ++f.events; f.accepted = true; f.position = 0x1c;
    f.modifiers_clear = false;
    flow.advance(42, f, true, pos, inject);
    CHECK(count == 1);
    f.modifiers_clear = true;
    flow.advance(43, f, true, pos, inject);
    flow.advance(82, f, true, pos, inject);
    CHECK(count == 1);
    flow.advance(83, f, true, pos, inject);
    CHECK(count == 2);
    ++f.events;
    flow.advance(84, f, true, pos, inject);
    CHECK(count == 3);
    ++f.events; f.position = 0x32;
    flow.advance(85, f, true, pos, inject);
    CHECK(flow.status() == PasteStatus::Complete);
    CHECK_FALSE(flow.working());
}

TEST_CASE("clipboard paste timed fallback uses emulated time without catch-up bursts") {
    ClipboardPaste q;
    REQUIRE(q.start(std::string_view("abc")));
    PasteFlow flow;
    PasteFeedback f;
    unsigned count = 0;
    const auto pos = [](uint32_t) { return uint8_t(0); };
    const auto inject = [&](PasteStroke) { ++count; return true; };
    REQUIRE(flow.start(std::move(q), 0, f));
    flow.advance(1000, f, true, pos, inject);
    CHECK(count == 1);
    flow.advance(1000, f, true, pos, inject);
    CHECK(count == 1);
    flow.advance(1040, f, true, pos, inject);
    CHECK(count == 2);
    flow.advance(1080, f, true, pos, inject);
    CHECK(count == 3);
    CHECK(flow.status() == PasteStatus::Complete);
}

TEST_CASE("queued paste is discarded when the outstanding stroke is rejected or session changes") {
    for (bool changed : {false, true}) {
        ClipboardPaste q;
        REQUIRE(q.start(std::string_view("ab")));
        PasteFlow flow;
        PasteFeedback f;
        f.supported = f.online = f.modifiers_clear = true;
        f.inhibited = false;
        f.session = 1;
        unsigned count = 0;
        const auto pos = [](uint32_t hid) { return Set3Keyboard::hid_to_set3(KeyboardType::Terminal122, hid); };
        const auto inject = [&](PasteStroke) { ++count; return true; };
        REQUIRE(flow.start(q, 0, f));
        flow.advance(40, f, true, pos, inject);
        flow.cancel();
        REQUIRE(flow.start(q, 41, f));
        if (changed) ++f.session;
        else { ++f.events; f.accepted = false; }
        flow.advance(42, f, true, pos, inject);
        CHECK(flow.status() == PasteStatus::Failed);
        CHECK_FALSE(flow.working());
        CHECK(count == 1);
    }
}

TEST_CASE("multiline clipboard normalizes CRLF and never queues Enter") {
    ClipboardPaste q;
    REQUIRE(q.start(std::u16string_view(u"A\r\nB\rC\n\nD\tE\r\n"), PasteMode::Field));
    CHECK(q.needs_navigation());
    CHECK(q.needs_newline());
    q.resolve_newlines(0x4c, false);
    const PasteAction expected[] = {PasteAction::Character, PasteAction::NewLine,
        PasteAction::Character, PasteAction::NewLine, PasteAction::Character,
        PasteAction::NewLine, PasteAction::NewLine, PasteAction::Character,
        PasteAction::Tab, PasteAction::Character};
    for (auto action : expected) {
        auto s = q.next();
        REQUIRE(s);
        CHECK(s->action == action);
        CHECK(s->hid != 0xe4);
        if (action == PasteAction::NewLine) CHECK(s->hid == 0x4c);
        if (action == PasteAction::Tab) CHECK(s->hid == 0x2b);
    }
    CHECK(q.empty());
    CHECK_FALSE(q.start(std::string_view("A\nB^")));
    CHECK(q.empty());
    REQUIRE(q.start(std::string_view("A\nB")));
    PasteFlow flow;
    CHECK_FALSE(flow.start(std::move(q), 0, PasteFeedback{}));
    CHECK_FALSE(flow.working());
}

TEST_CASE("multiline clipboard resolves the physical New Line key for both keyboards") {
    for (auto type : {KeyboardType::Terminal122, KeyboardType::Enhanced}) {
        uint8_t id1 = 0, id2 = 0;
        REQUIRE(keyboard_id_bytes(type, "us", id1, id2));
        KeyboardInterface interface(12000000, type, id1, id2);
        auto& k = interface.keyboard();
        k.power_on();
        drain(k);
        uint32_t hid = 0;
        bool shift = false;
        REQUIRE(interface.paste_newline(hid, shift));
        REQUIRE(interface.paste_key(hid, shift));
        if (type == KeyboardType::Enhanced)
            CHECK(drain(k) == Bytes{0x12, 0x5a, 0xf0, 0x12});
        else
            CHECK(drain(k) == Bytes{0x64});
    }
}

TEST_CASE("navigation requires the correct accepted operator action") {
    for (bool wrong : {false, true}) {
        ClipboardPaste q;
        REQUIRE(q.start(std::string_view("\tB")));
        PasteFlow flow;
        PasteFeedback f;
        f.supported = f.online = f.modifiers_clear = true;
        f.inhibited = false;
        f.rows = 3; f.cols = 20; f.cursor = 5;
        f.form_start = 5; f.form_end = 15; f.form_next = 25; f.form_newline = 25;
        REQUIRE(flow.start(std::move(q), 0, f));
        unsigned count = 0;
        auto pos = [](uint32_t hid) -> uint8_t { return hid == 0x2b ? 0x0d : 0x32; };
        auto inject = [&](PasteStroke) { ++count; return true; };
        flow.advance(40, f, true, pos, inject);
        REQUIRE(count == 1);
        f.events++;
        f.accepted = true;
        f.position = 0x0d;
        f.action = wrong ? PasteAction::Character : PasteAction::Tab;
        f.cursor = f.form_start = 25; f.form_end = 35; f.form_next = 45;
        flow.advance(41, f, true, pos, inject);
        if (wrong) {
            CHECK(flow.status() == PasteStatus::Failed);
            CHECK(count == 1);
        } else {
            REQUIRE(count == 2);
            f.events++;
            f.position = 0x32;
            f.shift = true; // uppercase B requires the Shift acknowledgment
            f.action = PasteAction::Character;
            ++f.cursor;
            flow.advance(42, f, true, pos, inject);
            CHECK(flow.status() == PasteStatus::Complete);
        }
    }
}

TEST_CASE("block clipboard keeps the starting column and leaves line commands untouched") {
    ClipboardPaste q;
    REQUIRE(q.start(std::string_view("aa\r\n b\n\nc")));
    REQUIRE(q.block());
    PasteFlow flow;
    PasteFeedback f;
    f.supported = f.online = f.modifiers_clear = true;
    f.inhibited = false;
    f.rows = 5; f.cols = 20; f.cursor = 5;
    auto field = [&] {
        const int row = f.cursor / f.cols, col = f.cursor % f.cols;
        f.field_start = col >= 5 && col < 18 ? row * f.cols + 5 : -1;
        f.field_end = f.field_start < 0 ? -1 : row * f.cols + 18;
    };
    field();
    REQUIRE(flow.start(std::move(q), 0, f));
    std::vector<int> written;
    auto pos = [](uint32_t hid) { return uint8_t(hid); };
    auto inject = [&](PasteStroke s) {
        f.events++;
        f.position = uint8_t(s.hid);
        f.shift = s.shift;
        f.action = s.action;
        f.accepted = true;
        switch (s.action) {
        case PasteAction::Character: written.push_back(f.cursor++); break;
        case PasteAction::Left: --f.cursor; break;
        case PasteAction::Right: ++f.cursor; break;
        case PasteAction::Down: f.cursor += f.cols; break;
        default: return false;
        }
        field();
        return true;
    };
    // Feedback is sampled by value, as in Machine::tick_paste.
    for (uint64_t now = 40; now < 200 && flow.working(); ++now) {
        const auto snapshot = f;
        flow.advance(now, snapshot, true, pos, inject);
    }
    CHECK(flow.status() == PasteStatus::Complete);
    CHECK(written == std::vector<int>{5, 6, 25, 26, 65});
}

TEST_CASE("block paste rejects field overflow and stops on a new host record") {
    for (int scenario = 0; scenario < 3; ++scenario) {
        ClipboardPaste q;
        REQUIRE(q.start(std::string_view("abc\nx")));
        PasteFlow flow;
        PasteFeedback f;
        f.supported = f.online = f.modifiers_clear = true;
        f.inhibited = false;
        f.rows = 2; f.cols = 20; f.cursor = 5;
        f.field_start = 5; f.field_end = scenario == 0 ? 7 : 15;
        REQUIRE(flow.start(std::move(q), 0, f));
        unsigned count = 0;
        auto pos = [](uint32_t hid) { return uint8_t(hid); };
        auto inject = [&](PasteStroke s) {
            ++count;
            f.events++; f.position = uint8_t(s.hid); f.shift = s.shift;
            f.action = s.action; f.accepted = true; ++f.cursor;
            return true;
        };
        auto snapshot = f;
        flow.advance(40, snapshot, true, pos, inject);
        if (scenario != 0) {
            REQUIRE(count == 1);
            if (scenario == 1) ++f.host_epoch;
            else f.cursor = 0; // unexpected auto-advance
            snapshot = f;
            flow.advance(41, snapshot, true, pos, inject);
        }
        CHECK(flow.status() == PasteStatus::Failed);
        CHECK(count == (scenario == 0 ? 0 : 1));
    }
}

TEST_CASE("field mode remains explicit and tabs retain field navigation") {
    ClipboardPaste q;
    REQUIRE(q.start(std::string_view("A\nB"), PasteMode::Field));
    CHECK_FALSE(q.block());
    CHECK_FALSE(q.start(std::string_view("A\tB\nC")));
    CHECK(q.empty());
    REQUIRE(q.start(std::string_view("A\tB\nC"), PasteMode::Field));
    CHECK_FALSE(q.block());
    REQUIRE(q.start(std::string_view("A\tB")));
    CHECK_FALSE(q.block());
    REQUIRE(q.start(std::string_view("A\nB")));
    CHECK(q.block());
}

namespace {
QcmdObservation qcmd_ready() {
    QcmdObservation o;
    o.recognized = true;
    o.request_level = 1;
    o.command_start = 1200;
    o.command_end = 1320;
    auto& f = o.input;
    f.supported = f.online = f.modifiers_clear = f.input_read_pending = true;
    f.inhibited = false;
    f.session = 7; f.host_epoch = 10; f.input_read_epoch = 3;
    f.rows = 24; f.cols = 80;
    f.cursor = f.field_start = o.command_start;
    f.field_end = o.command_end;
    return o;
}
void qcmd_typed(QcmdObservation& o, std::string_view text) {
    o.command_text = text;
    o.typing_complete = true;
    o.input.events += text.size();
    o.input.cursor = o.command_start + int(text.size());
}
void qcmd_return(QcmdObservation& o, QcmdResult result) {
    o.command_text = {};
    o.typing_complete = false;
    o.input.cursor = o.command_start;
    o.input.inhibited = false;
    o.input.input_read_pending = true;
    ++o.input.host_epoch;
    ++o.input.input_read_epoch;
    o.result = result;
}
}

TEST_CASE("QCMD parses commands without silently changing case or joining lines") {
    std::vector<std::string> commands;
    REQUIRE(parse_qcmd_commands("CMD1\r\n\rCMD2\n   \nCMD3 'Mixed case'", commands));
    CHECK(commands == std::vector<std::string>{"CMD1", "CMD2", "CMD3 'Mixed case'"});
    for (auto invalid : {"", "   \r\n", "VALID\nBAD^", "CMD\tX", "CMD\x01"}) {
        CHECK_FALSE(parse_qcmd_commands(invalid, commands));
        CHECK(commands.empty());
    }
}

TEST_CASE("QCMD requires verified typing, acknowledged Enter and fresh host input read") {
    QcmdQueue q;
    auto o = qcmd_ready();
    REQUIRE(q.start("CMD1\nCMD2", o, 0));
    CHECK(q.advance(o, 1) == QcmdAction::TypeCommand);
    CHECK(q.advance(o, 2) == QcmdAction::None);
    qcmd_typed(o, "CMD1");
    CHECK(q.advance(o, 3) == QcmdAction::SubmitEnter);
    CHECK(q.advance(o, 4) == QcmdAction::None);
    ++o.input.events;
    o.input.enter_accepted = true;
    o.input.input_read_pending = false;
    o.input.inhibited = true;
    CHECK(q.advance(o, 5) == QcmdAction::None);
    CHECK(q.state() == QcmdState::Waiting);
    // A host record and unlock alone are insufficient.
    ++o.input.host_epoch;
    o.input.inhibited = false;
    CHECK(q.advance(o, 6) == QcmdAction::None);
    CHECK(q.state() == QcmdState::Waiting);
    qcmd_return(o, QcmdResult::Success);
    CHECK(q.advance(o, 7) == QcmdAction::None);
    CHECK(q.state() == QcmdState::Ready);
    CHECK(q.advance(o, 8) == QcmdAction::TypeCommand);
    qcmd_typed(o, "CMD2");
    CHECK(q.advance(o, 9) == QcmdAction::SubmitEnter);
    // Fast host: the lock transition is not visible to the scheduler.
    ++o.input.events;
    o.input.enter_accepted = true;
    qcmd_return(o, QcmdResult::Success);
    CHECK(q.advance(o, 10) == QcmdAction::None);
    CHECK(q.state() == QcmdState::Complete);
    CHECK(q.entries()[0] == QcmdEntry::Returned);
    CHECK(q.entries()[1] == QcmdEntry::Returned);
}

TEST_CASE("QCMD stops before Enter on stale layout or mismatched typed text") {
    for (int scenario = 0; scenario < 4; ++scenario) {
        QcmdQueue q;
        auto o = qcmd_ready();
        REQUIRE(q.start("CMD1", o, 0));
        REQUIRE(q.advance(o, 1) == QcmdAction::TypeCommand);
        qcmd_typed(o, scenario == 0 ? "CMDX" : "CMD1");
        if (scenario == 1) ++o.input.host_epoch;
        if (scenario == 2) ++o.input.session;
        if (scenario == 3) ++o.request_level;
        CHECK(q.advance(o, 2) == QcmdAction::None);
        CHECK(q.state() == QcmdState::Stopped);
    }
}

TEST_CASE("QCMD pauses on failure, ambiguity or interactive screen and never repeats Enter") {
    for (int scenario = 0; scenario < 3; ++scenario) {
        QcmdQueue q;
        auto o = qcmd_ready();
        REQUIRE(q.start("CMD1\nCMD2", o, 0));
        REQUIRE(q.advance(o, 1) == QcmdAction::TypeCommand);
        qcmd_typed(o, "CMD1");
        REQUIRE(q.advance(o, 2) == QcmdAction::SubmitEnter);
        ++o.input.events;
        o.input.enter_accepted = true;
        qcmd_return(o, scenario == 0 ? QcmdResult::Failure : QcmdResult::Unknown);
        if (scenario == 2) o.recognized = false;
        CHECK(q.advance(o, 3) == QcmdAction::None);
        CHECK(q.state() == QcmdState::Paused);
        CHECK(q.advance(o, 4) == QcmdAction::None);
        if (scenario == 2) {
            CHECK_FALSE(q.resume(o, 5));
            o.recognized = true;
            qcmd_return(o, QcmdResult::Unknown);
        }
        REQUIRE(q.resume(o, 6));
        CHECK(q.index() == 1);
        CHECK(q.advance(o, 7) == QcmdAction::TypeCommand);
    }
}

TEST_CASE("QCMD refuses ambiguous start and never retries an uncertain submission") {
    QcmdQueue q;
    auto o = qcmd_ready();
    o.input.input_read_pending = false;
    CHECK_FALSE(q.start("CMD1", o, 0));
    o = qcmd_ready();
    o.command_text = "OLD";
    CHECK_FALSE(q.start("CMD1", o, 0));
    o = qcmd_ready();
    REQUIRE(q.start("CMD1\nCMD2", o, 0));
    REQUIRE(q.advance(o, 1) == QcmdAction::TypeCommand);
    qcmd_typed(o, "CMD1");
    REQUIRE(q.advance(o, 2) == QcmdAction::SubmitEnter);
    CHECK(q.advance(o, 2 + QcmdQueue::kAckMs) == QcmdAction::None);
    CHECK(q.state() == QcmdState::Stopped);
    CHECK(q.entries()[0] == QcmdEntry::SubmissionUnknown);
    CHECK_FALSE(q.resume(o, 6000));
    CHECK(q.advance(o, 6001) == QcmdAction::None);
}

namespace {
QcmdRows qcmd_panel_rows() {
    QcmdRows rows;
    for (auto& row : rows) row.assign(80, ' ');
    auto put = [&](int r, int col, std::string_view text) {
        rows[r].replace(size_t(col), text.size(), text);
    };
    put(0, 33, "Command Entry");
    put(1, 59, "Request level:"); put(1, 76, "4");
    put(2, 1, "All previous commands and messages:");
    put(3, 2, "4 > WRKACTJOB");
    put(4, 2, "4 > CRTLIB LIB(QCMDTEST) TEXT('Command queue test library')");
    put(5, 6, "Library QCMDTEST created.");
    put(15, 73, "Bottom");
    put(16, 1, "Type command, press Enter.");
    put(17, 1, "===>");
    put(21, 1, "F3=Exit"); put(21, 37, "F10=Exclude detailed messages");
    put(22, 1, "F11=Display full"); put(22, 23, "F12=Cancel");
    return rows;
}
PasteFeedback qcmd_panel_feedback() {
    auto f = qcmd_ready().input;
    f.cursor = f.field_start = f.form_start = 17 * 80 + 6;
    f.field_end = f.form_end = 21 * 80 - 1;
    return f;
}
}

TEST_CASE("QCMD V2R3 partial detailed layout requires visible safe field and history bottom") {
    const auto rows = qcmd_panel_rows();
    const auto f = qcmd_panel_feedback();
    auto p = recognize_qcmd_rows(rows, f);
    REQUIRE(p.recognized);
    CHECK(p.level == 4);
    CHECK(p.command.empty());
    CHECK(p.limit == 73);
    CHECK(p.history.size() == 3);
    for (int scenario = 0; scenario < 9; ++scenario) {
        auto bad = rows;
        auto feedback = f;
        if (scenario == 0) bad[0].replace(33, 13, "Other Display");
        if (scenario == 1) bad[15].replace(73, 6, "More..");
        if (scenario == 2) bad[2].replace(1, 34, 34, ' ');
        if (scenario == 3) --feedback.field_start;
        if (scenario == 4) feedback.form_start = -1;
        if (scenario == 5) bad[18][10] = 'X';
        if (scenario == 6) feedback.cols = 132;
        if (scenario == 7) --feedback.field_end, --feedback.form_end;
        if (scenario == 8) ++feedback.field_end, ++feedback.form_end;
        CHECK_FALSE(recognize_qcmd_rows(bad, feedback).recognized);
    }
    QcmdRows inquiry;
    for (auto& row : inquiry) row.assign(80, ' ');
    inquiry[0].replace(27, 24, "Display Program Messages");
    inquiry[18].replace(1, 24, "Type reply, press Enter.");
    inquiry[19].replace(3, 11, "Reply . . .");
    const auto i = recognize_qcmd_rows(inquiry, f);
    CHECK(i.inquiry);
    CHECK_FALSE(i.recognized);
}

TEST_CASE("QCMD history distinguishes duplicate commands with different outcomes and scrolling") {
    auto rows = qcmd_panel_rows();
    auto f = qcmd_panel_feedback();
    const std::string command = "CRTLIB LIB(QCMDTEST) TEXT('Command queue test library')";
    auto before = recognize_qcmd_rows(rows, f);
    auto success_before = before;
    success_before.history.resize(1);
    auto r = classify_qcmd_history(success_before, before, command);
    CHECK(r.matched);
    CHECK(r.result == QcmdResult::Success);
    auto after = before;
    after.history.erase(after.history.begin());
    after.history.push_back("  4 > " + command);
    after.history.push_back("      Library QCMDTEST already exists.");
    after.command = command;
    r = classify_qcmd_history(before, after, command);
    CHECK(r.matched);
    CHECK(r.result == QcmdResult::Failure);
    REQUIRE(r.messages.size() == 1);
    CHECK(r.messages[0] == "Library QCMDTEST already exists.");
    CHECK_FALSE(classify_qcmd_history(before, before, command).matched);
    CHECK_FALSE(qcmd_history_delta({"A", "A"}, {"A", "A", "B"}).certain);
    CHECK_FALSE(qcmd_history_delta({"A"}, {"B"}).certain);
    CHECK(qcmd_history_delta({}, {"B"}).certain);
}

TEST_CASE("QCMD history rejects unrelated request levels, unknown messages and inquiry replies") {
    const auto f = qcmd_panel_feedback();
    auto before = recognize_qcmd_rows(qcmd_panel_rows(), f);
    auto after = before;
    after.history.push_back("  4 > CALL PGM(PASTETEST/INQTEST)");
    after.history.push_back("      COMMAND QUEUE INQUIRY TEST");
    after.history.push_back("    ? y");
    auto r = classify_qcmd_history(before, after, "CALL PGM(PASTETEST/INQTEST)");
    CHECK(r.matched);
    CHECK(r.operator_reply);
    CHECK(r.result == QcmdResult::Unknown);
    after.history.back() = "      Some other diagnostic";
    r = classify_qcmd_history(before, after, "CALL PGM(PASTETEST/INQTEST)");
    CHECK(r.matched);
    CHECK(r.result == QcmdResult::Unknown);
    after.history[before.history.size()] = "  3 > CALL PGM(PASTETEST/INQTEST)";
    CHECK_FALSE(classify_qcmd_history(before, after, "CALL PGM(PASTETEST/INQTEST)").matched);
}

TEST_CASE("QCMD records retained failure and requires clearing the command before resume") {
    QcmdQueue q;
    auto o = qcmd_ready();
    REQUIRE(q.start("CMD1\nCMD2", o, 0));
    REQUIRE(q.advance(o, 1) == QcmdAction::TypeCommand);
    qcmd_typed(o, "CMD1");
    REQUIRE(q.advance(o, 2) == QcmdAction::SubmitEnter);
    ++o.input.events;
    o.input.enter_accepted = true;
    qcmd_return(o, QcmdResult::Failure);
    o.command_text = "CMD1";
    CHECK(q.advance(o, 3) == QcmdAction::None);
    CHECK(q.state() == QcmdState::Paused);
    CHECK(q.entries()[0] == QcmdEntry::Failed);
    // The UI uses dispatching() for incidental focus/menu interruption.
    // A paused queue must survive that interruption and remain resumable.
    if (q.dispatching()) q.cancel();
    CHECK(q.state() == QcmdState::Paused);
    CHECK_FALSE(q.can_resume(o));
    CHECK_FALSE(q.resume(o, 4));
    o.command_text = {};
    CHECK(q.can_resume(o));
    REQUIRE(q.resume(o, 5));
    CHECK_FALSE(q.can_resume(o));
    CHECK(q.index() == 1);
}

TEST_CASE("QCMD V2R3 live geometry through decoded EBCDIC snapshot") {
    const auto rows = qcmd_panel_rows();
    auto f = qcmd_panel_feedback();
    const auto* cp = ebcdic::CodePage::find("37");
    REQUIRE(cp);
    tn5250::ScreenSnapshot s;
    s.rows = 24; s.cols = 80; s.cursor_row = 17; s.cursor_col = 6;
    for (const auto& row : rows) {
        for (unsigned char ch : row) {
            tn5250::Cell cell;
            REQUIRE(cp->from_unicode(ch, cell.ch));
            s.cells.push_back(cell);
        }
    }
    auto panel = recognize_qcmd(s, f, *cp);
    REQUIRE(panel.recognized);
    CHECK(panel.start == 1366);
    CHECK(panel.end == 1679);
    CHECK(panel.end - panel.start == 313);
    CHECK(panel.limit == 73);
    // An attribute and a hidden data cell must never expose hidden text.
    s.cells[1366].attr = 0x27;
    CHECK_FALSE(recognize_qcmd(s, f, *cp).recognized);
    s.cells[1366].attr = 0x24;
    s.cells[1366].ch = 0;
    REQUIRE(recognize_qcmd(s, f, *cp).recognized);
    // Same panel, but cursor and metadata disagree.
    ++s.cursor_col;
    CHECK_FALSE(recognize_qcmd(s, f, *cp).recognized);
}

TEST_CASE("QCMD waits across partial inquiry writes before pausing for a reply") {
    QcmdQueue q;
    auto o = qcmd_ready();
    REQUIRE(q.start("CALL PGM(PASTETEST/INQTEST)\nDLYJOB DLY(5)", o, 0));
    REQUIRE(q.advance(o, 1) == QcmdAction::TypeCommand);
    qcmd_typed(o, "CALL PGM(PASTETEST/INQTEST)");
    REQUIRE(q.advance(o, 2) == QcmdAction::SubmitEnter);
    ++o.input.events;
    o.input.enter_accepted = true;
    o.input.input_read_pending = false;
    o.input.inhibited = true;
    CHECK(q.advance(o, 3) == QcmdAction::None);
    CHECK(q.state() == QcmdState::Waiting);
    // Live log: two partial host writes before a new input read.
    o.recognized = false;
    for (uint64_t now : {4, 5}) {
        ++o.input.host_epoch;
        CHECK(q.advance(o, now) == QcmdAction::None);
        CHECK(q.state() == QcmdState::Waiting);
    }
    ++o.input.host_epoch;
    ++o.input.input_read_epoch;
    o.input.input_read_pending = true;
    o.input.inhibited = false;
    o.input.cursor = o.input.field_start = 1537;
    o.input.field_end = 1679;
    CHECK(q.advance(o, 6) == QcmdAction::None);
    CHECK(q.state() == QcmdState::Paused);
    CHECK_FALSE(q.resume(o, 7));
    CHECK(q.advance(o, 8) == QcmdAction::None);
    CHECK(q.index() == 0);
}

TEST_CASE("QCMD physical Enter is distinct from ordinary clipboard characters on both keyboards") {
    for (auto type : {KeyboardType::Terminal122, KeyboardType::Enhanced}) {
        uint8_t id1 = 0, id2 = 0;
        REQUIRE(keyboard_id_bytes(type, "us", id1, id2));
        Set3Keyboard k(type, id1, id2);
        k.power_on();
        drain(k);
        CHECK(Set3Keyboard::hid_to_set3(type, 0xe4) == 0x58);
        CHECK(Set3Keyboard::hid_to_set3(type, 0x28) == 0x5a);
        REQUIRE(k.paste_key(0xe4, false));
        CHECK(drain(k) == Bytes{0x58});
        ClipboardPaste p;
        REQUIRE(p.start(std::string_view("A\nB\tC"), PasteMode::Field));
        while (const auto stroke = p.next()) CHECK(stroke->hid != 0xe4);
    }
}

TEST_CASE("QCMD validates every command before starting and stops after cancellation") {
    QcmdQueue q;
    auto o = qcmd_ready();
    o.command_limit = 5;
    CHECK_FALSE(q.start("CMD1\nTOOLONG", o, 0));
    CHECK_FALSE(q.start("CMD1\n CMD2", o, 0));
    CHECK_FALSE(q.start("CMD1\nCMD2 ", o, 0));
    REQUIRE(q.start("CMD1\nCMD2", o, 0));
    REQUIRE(q.advance(o, 1) == QcmdAction::TypeCommand);
    q.cancel();
    qcmd_typed(o, "CMD1");
    CHECK(q.advance(o, 2) == QcmdAction::None);
    CHECK(q.state() == QcmdState::Stopped);
    CHECK_FALSE(q.resume(o, 3));
}

TEST_CASE("QCMD single submission disambiguates repeated inquiry history in live V2R3 test") {
    const std::string cmd = "CHKOBJ OBJ(PASTETEST/TEST) OBJTYPE(*PGM)";
    QcmdPanel before, after;
    before.recognized = after.recognized = true;
    before.level = after.level = 4;
    // Reconstructed preceding page from the live screenshot: the final
    // CHKOBJ is new, and one old row has scrolled out of view.
    after.history = {
        "  4 > CALL PGM(PASTETEST/INQTEST)",
        "      COMMAND QUEUE INQUIRY TEST",
        "    ? y",
        "  4 > " + cmd,
        "  4 > DLYJOB DLY(5)",
        "  4 > CHKOBJ OBJ(PASTETEST/ZZQCMDTEST) OBJTYPE(*PGM)",
        "      Object ZZQCMDTEST in library PASTETEST not found.",
        "  4 > WRKACTJOB",
        "  4 > CALL PGM(PASTETEST/INQTEST)",
        "      COMMAND QUEUE INQUIRY TEST",
        "    ? y",
        "  4 > " + cmd
    };
    before.history = after.history;
    before.history.pop_back();
    before.history.insert(before.history.begin(), "      Earlier history");
    CHECK_FALSE(qcmd_history_delta(before.history, after.history).certain);
    const auto d = qcmd_submission_delta(before.history, after.history, 4, cmd);
    REQUIRE(d.certain);
    REQUIRE(d.appended.size() == 1);
    CHECK(d.appended[0] == "  4 > " + cmd);
    const auto r = classify_qcmd_history(before, after, cmd);
    CHECK(r.matched);
    CHECK(r.result == QcmdResult::Success);
    CHECK_FALSE(classify_qcmd_history(after, after, cmd).matched);
    CHECK_FALSE(qcmd_submission_delta(before.history, after.history, 3, cmd).certain);
}

TEST_CASE("QCMD submission alignment still refuses lost history and extra command echoes") {
    const std::string cmd = "DLYJOB DLY(5)";
    const std::string echo = "  4 > " + cmd;
    CHECK_FALSE(qcmd_submission_delta({"Old"}, {echo}, 4, cmd).certain);
    CHECK_FALSE(qcmd_submission_delta({"Old"}, {"Old", echo, echo}, 4, cmd).certain);
    CHECK_FALSE(qcmd_submission_delta({echo, echo}, {echo, echo}, 4, cmd).certain);
    auto d = qcmd_submission_delta({"Old"}, {"Old", echo, "      Unknown diagnostic"}, 4, cmd);
    REQUIRE(d.certain);
    CHECK(d.appended.size() == 2);
}

TEST_CASE("QCMD incidental interruptions stop dispatch but preserve paused recovery") {
    QcmdQueue q;
    auto o = qcmd_ready();
    REQUIRE(q.start("CMD1\nCMD2", o, 0));
    CHECK(q.dispatching());
    if (q.dispatching()) q.cancel();
    CHECK(q.state() == QcmdState::Stopped);
    CHECK_FALSE(q.dispatching());
    REQUIRE(q.start("CMD1\nCMD2", o, 1));
    REQUIRE(q.advance(o, 2) == QcmdAction::TypeCommand);
    CHECK(q.dispatching());
    qcmd_typed(o, "CMD1");
    REQUIRE(q.advance(o, 3) == QcmdAction::SubmitEnter);
    ++o.input.events;
    o.input.enter_accepted = true;
    qcmd_return(o, QcmdResult::Unknown);
    CHECK(q.advance(o, 4) == QcmdAction::None);
    REQUIRE(q.state() == QcmdState::Paused);
    CHECK_FALSE(q.dispatching());
    if (q.dispatching()) q.cancel();
    CHECK(q.state() == QcmdState::Paused);
    q.cancel(); // explicit Cancel is still honored while paused
    CHECK(q.state() == QcmdState::Stopped);
    CHECK_FALSE(q.resume(o, 5));
}
