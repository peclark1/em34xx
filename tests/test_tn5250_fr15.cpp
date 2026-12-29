// SPDX-License-Identifier: GPL-3.0-or-later
// The engine against the 5494 Functions Reference (SC30-3533-04) chapter
// 15, one case per point where an audit found the engine differing from it.
// Page numbers are the manual's.
#include "tn5250_test_util.hpp"

#include <doctest/doctest.h>

#include <functional>

using namespace tn5250_test;

namespace {

uint32_t sense_of(const Record& r) {
    REQUIRE(r.data.size() == 4);
    return (uint32_t(r.data[0]) << 24) | (uint32_t(r.data[1]) << 16) | (uint32_t(r.data[2]) << 8) | r.data[3];
}

// Clear Unit, then a WTD with an SOH and one input field of 5 at row 2
// column 2 (1-based), FFW 4000 (alpha shift), and CC1 08: the keyboard is
// unlocked and no read is outstanding.
Bytes unlocked_field_screen(uint16_t ffw = 0x4000) {
    return {0x04, 0x40,
            0x04, 0x11, 0x00, 0x08,
            0x01, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x11, 0x02, 0x01, 0x1D, uint8_t(ffw >> 8), uint8_t(ffw), 0x20, 0x00, 0x05};
}

} // namespace

TEST_CASE("FR 15-105/106: a read's control characters act after the held AID is answered") {
    Host h;
    h.write(unlocked_field_screen());
    REQUIRE(h.out.empty());
    REQUIRE_FALSE(h.e.read_pending());
    h.type("ABC");
    CHECK(h.e.key_aid(Aid::Enter) == KeyResult::Accepted);   // held: no read yet
    CHECK(h.out.empty());
    // Read MDT with CC0 = reset MDT of non-bypass fields and null them
    // (110) and CC1 = alarm.
    h.write({0x04, 0x52, 0xC0, 0x04});
    REQUIRE(h.out.size() == 1);
    // The reply still carries the field as the operator typed it.
    CHECK(h.take().data == cat({{0x02, 0x05, 0xF1}, {0x11, 0x02, 0x02}, eb("ABC")}));
    // Then CC0 nulled the field and reset its MDT, and CC1 sounded the alarm.
    CHECK(h.e.cell(1, 1).ch == 0x00);
    CHECK_FALSE(h.e.fields()[0].mdt());
    CHECK(h.e.take_alarms() == 1);
}

TEST_CASE("FR 15.10, 15.11: a read with no AID held keeps its control characters until it is serviced") {
    // SST's Hardware Service Manager (OS/400 V4R4) unlocks with the WTD and
    // then sends Read MDT Fields with CC0 20 (reset pending AID, lock
    // keyboard) [observed: issue #25]. The lock waits for the AID; applied
    // when the read arrived, it locked out the AID the read needs.
    Host h;
    h.write(unlocked_field_screen());
    h.write({0x04, 0x52, 0x20, 0x00});
    CHECK(h.out.empty());
    CHECK(h.e.read_pending());
    CHECK_FALSE(h.e.indicators().keyboard_locked);
    h.type("ABC");
    CHECK(h.e.key_aid(Aid::Enter) == KeyResult::Accepted);
    REQUIRE(h.out.size() == 1);
    CHECK(h.take().data == cat({{0x02, 0x05, 0xF1}, {0x11, 0x02, 0x02}, eb("ABC")}));
    CHECK_FALSE(h.e.read_pending());
    CHECK(h.e.indicators().keyboard_locked);
}

TEST_CASE("FR 15.10, 15.11: a pending read's CC0 and CC1 act after the AID's reply, both of them") {
    Host h;
    h.write(unlocked_field_screen());
    // Read MDT, CC0 = reset MDT of non-bypass fields and null them (110),
    // CC1 = unlock keyboard, alarm.
    h.write({0x04, 0x52, 0xC0, 0x0C});
    CHECK(h.e.take_alarms() == 0);            // nothing yet
    h.type("ABC");
    CHECK(h.e.cell(1, 1).ch != 0x00);
    CHECK(h.e.key_aid(Aid::Enter) == KeyResult::Accepted);
    REQUIRE(h.out.size() == 1);
    // The reply carries the field as typed; then CC0 nulls it and resets
    // its MDT, and CC1 sounds the alarm and unlocks the keyboard that the
    // AID locked.
    CHECK(h.take().data == cat({{0x02, 0x05, 0xF1}, {0x11, 0x02, 0x02}, eb("ABC")}));
    CHECK(h.e.cell(1, 1).ch == 0x00);
    CHECK_FALSE(h.e.fields()[0].mdt());
    CHECK(h.e.take_alarms() == 1);
    CHECK_FALSE(h.e.indicators().keyboard_locked);
}

TEST_CASE("FR 15.3, 15.21: Clear Unit drops a pending read's control characters; Save/Restore keeps them") {
    Host h;
    h.write(unlocked_field_screen());
    h.write({0x04, 0x52, 0x00, 0x04});        // pending, CC1 = alarm
    h.write({0x04, 0x02});                    // Save Screen
    REQUIRE(h.out.size() == 1);
    const Bytes img(h.out.front().data.begin() + 2, h.out.front().data.end());
    h.out.clear();
    h.write(unlocked_field_screen());         // Clear Unit: the read is gone
    CHECK_FALSE(h.e.read_pending());
    h.write({0x04, 0x42, 0x00, 0x00});        // a new read without an alarm
    h.e.key_aid(Aid::Enter);
    h.out.clear();
    CHECK(h.e.take_alarms() == 0);
    h.write(cat({{0x04, 0x12}, img}));        // Restore: the first read is back
    REQUIRE(h.e.read_pending());
    h.e.key_aid(Aid::Enter);
    CHECK(h.out.size() == 1);
    CHECK(h.e.take_alarms() == 1);
}

TEST_CASE("FR 15-8, 15-17: a keyboard lock the host sets during an operator error survives Reset") {
    Host h;
    h.write(unlocked_field_screen());
    CHECK(h.e.key_function(Key::FieldMinus) == KeyResult::Error);   // alpha field: operator error
    REQUIRE(h.e.indicators().error == ErrorState::PreHelp);
    h.write({0x04, 0x11, 0x20, 0x00});                               // WTD, CC0 001: lock
    CHECK(h.out.empty());
    CHECK(h.e.key_function(Key::Reset) == KeyResult::Accepted);
    CHECK(h.e.indicators().error == ErrorState::None);
    CHECK(h.e.indicators().keyboard_locked);                         // the host's lock stands
}

TEST_CASE("FR 15-8: host text written to the error row during an error shows after Reset") {
    Host h;
    h.write(unlocked_field_screen());
    h.e.key_function(Key::FieldMinus);
    REQUIRE(h.e.indicators().error == ErrorState::PreHelp);
    const uint8_t code_digit = h.e.cell(23, 1).ch;
    h.write(cat({{0x04, 0x11, 0x00, 0x00, 0x11, 0x18, 0x0A}, eb("HOST")}));   // row 24 col 10
    CHECK(h.e.cell(23, 1).ch == code_digit);    // the error still shows
    CHECK(h.row(23).find("HOST") == std::string::npos);
    h.e.key_function(Key::Reset);
    CHECK(h.row(23) == "         HOST");
}

TEST_CASE("FR 15-8: an SOH does not move the error row while an error shows") {
    Host h;
    h.write(unlocked_field_screen());
    h.e.key_function(Key::FieldMinus);
    REQUIRE(h.e.error_row() == 23);
    // A new SOH selecting row 10 as the error row (and keeping the keyboard
    // as it is: CC0 0, CC1 0).
    h.write({0x04, 0x11, 0x00, 0x00, 0x01, 0x04, 0x00, 0x00, 0x00, 0x0A});
    CHECK(h.e.error_row() == 23);
    CHECK(h.e.cell(23, 0).ch == 0x21);          // the error is still on row 24
    h.e.key_function(Key::Reset);
    CHECK(h.row(23).empty());                   // row 24 restored, not row 10
    CHECK(h.e.error_row() == 9);                // from now on the SOH's row
}

TEST_CASE("FR 15-10 note 3: an unlock deferred by an error moves the cursor on Reset") {
    Host h;
    h.write(unlocked_field_screen());
    h.type("AB");
    h.e.key_function(Key::FieldMinus);
    REQUIRE(h.e.indicators().error == ErrorState::PreHelp);
    h.write({0x04, 0x11, 0x20, 0x08, 0x13, 0x05, 0x05});   // lock, IC 5,5, unlock (deferred)
    CHECK(h.e.indicators().error == ErrorState::PreHelp);
    h.e.key_function(Key::Reset);
    CHECK_FALSE(h.e.indicators().keyboard_locked);
    CHECK(h.e.cursor_row() == 4);
    CHECK(h.e.cursor_col() == 4);
}

TEST_CASE("FR 15-103: Help after WRITE ERROR CODE stops the message blinking") {
    Host h;
    h.write(signon_stream());
    // High intensity blink attribute, text, non-display attribute.
    h.write(cat({{0x04, 0x21, 0x2A}, eb("BAD"), {0x27}}));
    CHECK(h.e.cell(23, 0).ch == 0x2A);
    CHECK(h.e.key_function(Key::Help) == KeyResult::Accepted);
    CHECK(h.e.cell(23, 0).ch == 0x22);          // high intensity, not blinking
    CHECK(h.e.cell(23, 2).attr == 0x22);
}

TEST_CASE("FR 15-103, 16.1.6: Help after a keying error highlights the error line's leading attribute") {
    // The pre-help error state is the same after a keying error as after
    // WRITE ERROR CODE (FR 15-102), and in post-help the leading attribute
    // on the error line is highlighted (FR 16.1.6).
    Host h;
    h.write(unlocked_field_screen());
    h.e.key_function(Key::FieldMinus);
    CHECK(h.e.cell(23, 0).ch == 0x21);
    h.e.key_function(Key::Help);
    CHECK(h.e.cell(23, 0).ch == 0x22);
    h.e.key_function(Key::Reset);
    CHECK(h.row(23).empty());
}

TEST_CASE("FR 15-103 step 1: WRITE ERROR CODE to a locked station unlocks it for after Reset") {
    Host h;
    h.write(signon_stream());
    h.type("X");
    h.e.key_aid(Aid::Enter);                    // answered; the keyboard locks
    REQUIRE(h.e.indicators().keyboard_locked);
    h.out.clear();
    h.write(cat({{0x04, 0x21}, eb("BAD")}));
    h.e.key_function(Key::Reset);
    CHECK_FALSE(h.e.indicators().keyboard_locked);
}

TEST_CASE("FR 15-103 step 3: in WRITE ERROR CODE the IC order may follow the data; it is not shown") {
    Host h;
    h.write(signon_stream());
    h.write({0x04, 0x21, 0xC1, 0x13, 0x02, 0x02, 0xC2});
    CHECK(h.e.cell(23, 0).ch == 0xC1);
    CHECK(h.e.cell(23, 1).ch == 0xC2);          // the order is not data
    CHECK(h.e.cursor_row() == 1);
    CHECK(h.e.cursor_col() == 1);
}

TEST_CASE("FR 15-103 step 3: an IC order after the data in WRITE ERROR CODE moves the cursor (OS/400 V4R5 ERRMSG)") {
    // Recorded from OS/400 V4R5: a DDS display file (fields at rows 3 to 8,
    // column 14), then ERRMSG on the field at 3,14 -- WTD reversing that
    // field's attribute, then WRITE ERROR CODE with the 80-column message
    // first and the IC order after it.
    const Bytes screen{0x04, 0x40, 0x04, 0x11, 0x00, 0x28, 0x01, 0x07, 0x00, 0x00, 0x00, 0x18, 0x00, 0x00, 0x14, 0x11, 0x01, 0x1D, 0x20, 0xC6, 0xD9, 0xF1, 0xF5, 0x40, 0xC6, 0xC9, 0xC5, 0xD3, 0xC4, 0x40, 0xE3, 0xC5, 0xE2, 0xE3, 0xE2, 0x20, 0x11, 0x03, 0x01, 0x20, 0xD4, 0xF1, 0xF0, 0x40, 0x4D, 0xF6, 0x5D, 0x7A, 0x20, 0x11, 0x03, 0x0D, 0x1D, 0x40, 0x20, 0x24, 0x00, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x11, 0x04, 0x01, 0x20, 0xD4, 0xF1, 0xF1, 0x40, 0x4D, 0xF6, 0x5D, 0x7A, 0x20, 0x11, 0x04, 0x0D, 0x1D, 0x40, 0x20, 0x24, 0x00, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x11, 0x05, 0x01, 0x20, 0xD9, 0xC2, 0x40, 0x40, 0x4D, 0xF7, 0x5D, 0x7A, 0x20, 0x11, 0x05, 0x0D, 0x1D, 0x40, 0x26, 0x24, 0x00, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x11, 0x06, 0x01, 0x20, 0xD9, 0xE9, 0x40, 0x40, 0x4D, 0xF7, 0x5D, 0x7A, 0x20, 0x11, 0x06, 0x0D, 0x1D, 0x47, 0x05, 0x24, 0x00, 0x08, 0xF0, 0xF0, 0xF0, 0xF0, 0xF0, 0xF0, 0xF0, 0x00, 0x11, 0x07, 0x01, 0x20, 0xD4, 0xC6, 0x40, 0x40, 0x4D, 0xF4, 0x5D, 0x7A, 0x20, 0x11, 0x07, 0x0D, 0x1D, 0x40, 0x27, 0x24, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x11, 0x08, 0x01, 0x20, 0xD4, 0xC5, 0x40, 0x40, 0x4D, 0xF4, 0x5D, 0x7A, 0x20, 0x11, 0x08, 0x0D, 0x1D, 0x40, 0x28, 0x24, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x11, 0x09, 0x01, 0x20, 0xE3, 0xA8, 0x97, 0x85, 0x40, 0xC5, 0xD9, 0xD9, 0x40, 0x89, 0x95, 0x40, 0xD4, 0xC5, 0x40, 0x86, 0x96, 0x99, 0x40, 0xC5, 0xD9, 0xD9, 0xD4, 0xE2, 0xC7, 0x20, 0x11, 0x17, 0x01, 0x20, 0xC6, 0xF3, 0x7E, 0xC5, 0xA7, 0x89, 0xA3, 0x40, 0x40, 0xC6, 0xF5, 0x7E, 0xC8, 0x96, 0xA2, 0xA3, 0x40, 0xA6, 0x99, 0x89, 0xA3, 0x85, 0xA2, 0x20, 0x11, 0x0B, 0x01, 0x20, 0x02, 0x0B, 0x29, 0x00, 0x20, 0x04, 0x52, 0x00, 0x00};
    Bytes err{0x04, 0x11, 0x00, 0x08, 0x11, 0x03, 0x0D, 0x25, 0x04, 0x21, 0x22, 0xC8, 0xD6, 0xE2, 0xE3, 0x40, 0xC5, 0xD9, 0xD9, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x20, 0x13, 0x03, 0x0E, 0x04, 0x52, 0x00, 0x00};
    // Point the trailing IC at the ME field (8,14) instead of 3,14, so the
    // WTD's own cursor placement cannot hide whether the IC was obeyed.
    REQUIRE(err[err.size() - 7] == 0x13);
    err[err.size() - 6] = 0x08;
    Host h;
    h.write(screen);
    h.write(err);
    CHECK(h.e.cursor_row() == 7);
    CHECK(h.e.cursor_col() == 13);
    CHECK(h.e.cell(23, 79).ch == 0x20);          // the closing attribute, not the IC order
}

TEST_CASE("UG 9-5 to 9-9: operator error codes the 5494 User's Guide gives") {
    auto code_after = [](uint16_t ffw, const std::function<void(Host&)>& act) {
        Host h;
        h.write(unlocked_field_screen(ffw));
        act(h);
        return h.e.indicators().error_code;
    };
    // Digits-only field, a letter: 0024; signed numeric: 0010; I/O field: 0004.
    CHECK(code_after(0x4500, [](Host& h) { h.e.key_data(0xC1); }) == 0x0024);
    CHECK(code_after(0x4700, [](Host& h) { h.e.key_data(0xC1); }) == 0x0010);
    CHECK(code_after(0x4600, [](Host& h) { h.e.key_data(0xF1); }) == 0x0004);
    // Field- on an alpha field: 0016; on numeric-only ending in a symbol: 0026.
    CHECK(code_after(0x4000, [](Host& h) { h.e.key_function(Key::FieldMinus); }) == 0x0016);
    CHECK(code_after(0x4300, [](Host& h) { h.type("1+"); h.e.key_function(Key::FieldMinus); }) == 0x0026);
    // Mandatory fill left with Field Exit: 0017.
    CHECK(code_after(0x4007, [](Host& h) { h.type("AB"); h.e.key_function(Key::FieldExit); }) == 0x0017);
}

TEST_CASE("UG 0016: Field- is valid in a digits-only field and sets the D zone") {
    Host h;
    h.write(unlocked_field_screen(0x4500));
    h.type("42");
    CHECK(h.e.key_function(Key::FieldMinus) == KeyResult::Accepted);
    CHECK(h.e.cell(1, 2).ch == 0xD2);
}

namespace {
// One unlocked input field of `len` at row 2 column 2 with an FFW and FCWs.
Bytes field_with_fcws(uint16_t ffw, std::initializer_list<uint16_t> fcws, uint8_t len) {
    Bytes b{0x04, 0x40, 0x04, 0x11, 0x00, 0x08,
            0x01, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x11, 0x02, 0x01, 0x1D, uint8_t(ffw >> 8), uint8_t(ffw)};
    for (uint16_t w : fcws) {
        b.push_back(uint8_t(w >> 8));
        b.push_back(uint8_t(w));
    }
    b.insert(b.end(), {0x20, 0x00, len});
    return b;
}
} // namespace

TEST_CASE("FR 15-24: self-check modulus 10 and 11 on leaving the field (UG 0015)") {
    SUBCASE("M10: 61248 has check digit 1 (the DDS Reference's example)") {
        Host ok;
        ok.write(field_with_fcws(0x4500, {0xB1A0}, 6));
        ok.type("612481");                        // the last position exits the field
        CHECK(ok.e.indicators().error == ErrorState::None);
        Host bad;
        bad.write(field_with_fcws(0x4500, {0xB1A0}, 6));
        bad.type("612482");
        CHECK(bad.e.indicators().error_code == kErrSelfCheck);
        CHECK(bad.e.cursor_col() == 6);           // still on the last position
    }
    SUBCASE("M11: 13739 has check digit 1; 10003 has none") {
        Host ok;
        ok.write(field_with_fcws(0x4500, {0xB140}, 6));
        ok.type("137391");
        CHECK(ok.e.indicators().error == ErrorState::None);
        for (char c = '0'; c <= '9'; ++c) {
            Host none;
            none.write(field_with_fcws(0x4500, {0xB140}, 6));
            none.type(std::string("10003") + c);
            CHECK(none.e.indicators().error_code == kErrSelfCheck);
        }
    }
    SUBCASE("Field Exit checks the field as it leaves it; an all-null field checks") {
        // Right adjust, zero fill: Field Exit makes 2481 into 002481, whose
        // base 00248 needs check digit 5; 2485 becomes 002485, which checks.
        Host r;
        r.write(field_with_fcws(0x4505, {0xB1A0}, 6));
        r.type("2481");
        CHECK(r.e.key_function(Key::FieldExit) == KeyResult::Error);
        CHECK(r.e.indicators().error_code == kErrSelfCheck);
        Host g;
        g.write(field_with_fcws(0x4505, {0xB1A0}, 6));
        g.type("2485");
        CHECK(g.e.key_function(Key::FieldExit) == KeyResult::Accepted);
        Host n;
        n.write(field_with_fcws(0x4500, {0xB1A0}, 6));
        CHECK(n.e.key_function(Key::FieldExit) == KeyResult::Accepted);   // nothing keyed
    }
}

TEST_CASE("FR 15-20: leaving an unfilled mandatory-fill field with a cursor key is an error (UG 0014)") {
    Host h;
    h.write(field_with_fcws(0x4007, {}, 4));
    h.type("AB");
    CHECK(h.e.key_function(Key::CursorDown) == KeyResult::Error);
    CHECK(h.e.indicators().error_code == kErrMandatoryFill);
    h.e.key_function(Key::Reset);
    CHECK(h.e.cursor_row() == 1);                 // the cursor did not leave
    CHECK(h.e.key_function(Key::CursorLeft) == KeyResult::Accepted);    // moving inside the field is fine
    CHECK(h.e.key_function(Key::CursorRight) == KeyResult::Accepted);
    h.type("CD");                                 // filled: may leave now
    CHECK(h.e.indicators().error == ErrorState::None);
}

TEST_CASE("FR 16-6, UG 0020: an AID key in an active right-adjust field is an error") {
    Host h;
    h.write(cat({field_with_fcws(0x4006, {}, 5), {0x04, 0x52, 0x00, 0x00}}));
    h.type("12");
    CHECK(h.e.key_aid(Aid::Enter) == KeyResult::Error);
    CHECK(h.e.indicators().error_code == kErrRightAdjustKey);
    CHECK(h.out.empty());
    h.e.key_function(Key::Reset);
    CHECK(h.e.key_function(Key::FieldExit) == KeyResult::Accepted);
    CHECK(h.e.key_aid(Aid::Enter) == KeyResult::Accepted);
    REQUIRE(h.out.size() == 1);
}

TEST_CASE("FR 16-6 step 3: auto-enter checks mandatory entry fields like Enter") {
    Host h;
    // Field 1: auto enter, 2 positions. Field 2: mandatory entry, unentered.
    h.write({0x04, 0x40, 0x04, 0x11, 0x00, 0x08,
             0x01, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
             0x11, 0x02, 0x01, 0x1D, 0x40, 0x80, 0x20, 0x00, 0x02,
             0x11, 0x03, 0x01, 0x1D, 0x40, 0x08, 0x20, 0x00, 0x02,
             0x04, 0x52, 0x00, 0x00});
    h.type("AB");                                 // fills field 1: auto enter
    CHECK(h.out.empty());
    CHECK(h.e.indicators().error_code == kErrMandatoryEnterAid);
    CHECK(h.e.cursor_row() == 2);                 // on the field that needs data
}

TEST_CASE("FR 15-27, 15-30/31: cursor progression for Field Advance and backward field exit") {
    Host h;
    // Fields 1, 2, 3 on rows 2, 3, 4; field 1 progresses to field 3.
    h.write({0x04, 0x40, 0x04, 0x11, 0x00, 0x08,
             0x01, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
             0x11, 0x02, 0x01, 0x1D, 0x40, 0x00, 0x88, 0x03, 0x20, 0x00, 0x03,
             0x11, 0x03, 0x01, 0x1D, 0x40, 0x00, 0x20, 0x00, 0x03,
             0x11, 0x04, 0x01, 0x1D, 0x40, 0x00, 0x20, 0x00, 0x03});
    REQUIRE(h.e.cursor_row() == 1);
    CHECK(h.e.key_function(Key::FieldAdvance) == KeyResult::Accepted);
    CHECK(h.e.cursor_row() == 3);                 // to field 3, not field 2
    CHECK(h.e.key_function(Key::FieldBackspace) == KeyResult::Accepted);
    CHECK(h.e.cursor_row() == 1);                 // back to the field that targets it
    h.e.key_function(Key::CursorDown);            // field 2
    CHECK(h.e.key_function(Key::FieldBackspace) == KeyResult::Accepted);
    CHECK(h.e.cursor_row() == 1);                 // no progression to it: previous field
}

TEST_CASE("FR 15-13: SOH flag bit 3 keeps the cursor keys on input-capable positions") {
    auto screen = [](uint8_t flags) {
        return Bytes{0x04, 0x40, 0x04, 0x11, 0x00, 0x08,
                     0x01, 0x07, flags, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                     0x11, 0x02, 0x0A, 0x1D, 0x40, 0x00, 0x20, 0x00, 0x03,     // row 2 cols 11-13
                     0x11, 0x05, 0x14, 0x1D, 0x40, 0x00, 0x20, 0x00, 0x03};    // row 5 cols 21-23
    };
    Host h;
    h.write(screen(0x10));
    REQUIRE(h.e.cursor_row() == 1);
    REQUIRE(h.e.cursor_col() == 10);
    for (int k = 0; k < 3; ++k) h.e.key_function(Key::CursorRight);
    CHECK(h.e.cursor_row() == 4);                 // past the field's end: the next input position
    CHECK(h.e.cursor_col() == 20);
    h.e.key_function(Key::CursorUp);
    CHECK(h.e.cursor_row() == 1);                 // rows without input are passed over
    CHECK(h.e.cursor_col() == 12);                // nearest input column on that row
    Host free;
    free.write(screen(0x00));
    free.e.key_function(Key::CursorUp);
    CHECK(free.e.cursor_row() == 0);              // without the flag: anywhere
}

TEST_CASE("FR 15-19/20: monocase translates World Trade letters; alpha-only accepts them") {
    EngineOptions o;
    o.codepage = em34xx::ebcdic::CodePage::find("273");             // German EBCDIC
    REQUIRE(o.codepage != nullptr);
    uint8_t ae = 0, AE = 0, apos = 0;
    REQUIRE(o.codepage->from_unicode(U'ä', ae));
    REQUIRE(o.codepage->from_unicode(U'Ä', AE));
    REQUIRE(o.codepage->from_unicode(U'\'', apos));
    Host h(o);
    h.write(unlocked_field_screen(0x4020));          // alpha shift, monocase
    h.e.key_data(ae);
    CHECK(h.e.cell(1, 1).ch == AE);
    Host a(o);
    a.write(unlocked_field_screen(0x4100));          // alphabetic only
    CHECK(a.e.key_data(ae) == KeyResult::Accepted);
    CHECK(a.e.key_data(apos) == KeyResult::Accepted);
    CHECK(a.e.key_data(0xF1) == KeyResult::Error);
}

TEST_CASE("FR 15-105/106: Roll Left/Right return field data to Read Input, not to Read MDT") {
    for (const uint8_t cmd : {uint8_t(0x42), uint8_t(0x52)}) {
        Host h;
        h.write(cat({unlocked_field_screen(), {0x04, cmd, 0x00, 0x00}}));
        h.type("A");
        h.e.key_aid(Aid::RollLeft);
        REQUIRE(h.out.size() == 1);
        const Bytes d = h.take().data;
        CHECK(d[2] == 0xD9);
        if (cmd == 0x42) CHECK(d.size() > 3);   // the field's data
        else CHECK(d.size() == 3);              // cursor and AID only
    }
}

TEST_CASE("FR 15-105: a negative signed numeric field's second-to-last position gets zone D, whatever it is") {
    Host h;
    // Signed numeric, MDT on (FFW 4F00), length 3, holding X A - from the host.
    h.write(cat({{0x04, 0x40, 0x04, 0x11, 0x00, 0x08,
                  0x01, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                  0x11, 0x02, 0x01, 0x1D, 0x4F, 0x00, 0x20, 0x00, 0x03},
                 eb("XA-"), {0x04, 0x52, 0x00, 0x00}}));
    h.e.key_aid(Aid::Enter);
    REQUIRE(h.out.size() == 1);
    CHECK(h.take().data == cat({{0x02, 0x02, 0xF1, 0x11, 0x02, 0x02}, eb("X"), {0xD1}}));
}

TEST_CASE("FR 15-23: a resequencing loop is an error, not a short read") {
    Host h;
    // SOH resequencing from field 1; field 1 -> 2 -> 1.
    h.write({0x04, 0x40, 0x04, 0x11, 0x00, 0x08,
             0x01, 0x07, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
             0x11, 0x02, 0x01, 0x1D, 0x40, 0x00, 0x80, 0x02, 0x20, 0x00, 0x03,
             0x11, 0x03, 0x01, 0x1D, 0x40, 0x00, 0x80, 0x01, 0x20, 0x00, 0x03,
             0x04, 0x42, 0x00, 0x00});
    h.type("A");
    h.e.key_aid(Aid::Enter);
    REQUIRE(h.out.size() == 1);
    CHECK(sense_of(h.take()) == kSenseResequence);
}

TEST_CASE("FR 15-107/112/113: Read Screen, the immediate reads and Save Screen must be last") {
    for (const uint8_t cmd : {uint8_t(0x62), uint8_t(0x72), uint8_t(0x83), uint8_t(0x02)}) {
        Host h;
        h.write(signon_stream());
        h.write({0x04, cmd, 0x04, 0x11, 0x00, 0x00});
        REQUIRE(h.out.size() == 1);
        CHECK(sense_of(h.take()) == kSenseInvalidCommand);
        h.write({0x04, cmd});                     // alone it is fine
        REQUIRE(h.out.size() == 1);
        CHECK((h.take().flags & kFlagErr) == 0);
    }
}

TEST_CASE("FR 15-114: SAVE PARTIAL SCREEN answers after the stream; no save or immediate read may follow") {
    Host h;
    h.write(signon_stream());
    // Save partial, then a WTD that writes on row 1: the data goes back
    // after the WTD, and holds the screen as it was before it.
    h.write(cat({{0x04, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x04, 0x11, 0x00, 0x00, 0x11, 0x01, 0x01}, eb("NEW")}));
    REQUIRE(h.out.size() == 1);
    CHECK(h.row(0).substr(0, 3) == "NEW");
    const Record saved = h.take();
    CHECK(saved.opcode == kOpSaveScreen);
    h.write(cat({{0x04, 0x13}, Bytes(saved.data.begin() + 2, saved.data.end())}));
    CHECK(h.row(0).substr(0, 3) == "   ");      // restored: before the WTD
    for (const uint8_t next : {uint8_t(0x02), uint8_t(0x03), uint8_t(0x72), uint8_t(0x83)}) {
        h.out.clear();
        Bytes d{0x04, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, next};
        if (next == 0x03) d.insert(d.end(), {0x00, 0x00, 0x00, 0x00, 0x00});
        h.write(d);
        REQUIRE(h.out.size() == 1);
        CHECK(sense_of(h.take()) == kSenseAfterSavePartial);
    }
}

TEST_CASE("FR 15-116: RESTORE SCREEN with commands after its data is rejected, screen untouched") {
    Host h;
    h.write(signon_stream());
    h.write({0x04, 0x02});
    const Bytes img(h.out.front().data.begin() + 2, h.out.front().data.end());
    h.out.clear();
    h.write(cat({{0x04, 0x11, 0x00, 0x00, 0x11, 0x01, 0x01}, eb("CHANGED")}));
    h.write(cat({{0x04, 0x12}, img, {0x04, 0x11, 0x00, 0x00}}));
    REQUIRE(h.out.size() == 1);
    CHECK(sense_of(h.take()) == kSenseInvalidCommand);
    CHECK(h.row(0).substr(0, 7) == "CHANGED");
}

TEST_CASE("FR 15-118 to 15-154: structured fields and commands this display does not have are refused") {
    Host h;
    auto sense_after = [&](const Bytes& d) {
        h.out.clear();
        h.write(d);
        REQUIRE(h.out.size() == 1);
        return sense_of(h.take());
    };
    CHECK(sense_after({0x04, 0xF3, 0x00, 0x05, 0xD9, 0x72, 0x00}) == kSenseSfClassType);   // Query Station State
    CHECK(sense_after({0x04, 0xF3, 0x00, 0x06, 0xD9, 0x70, 0x00, 0x00}) == kSenseSfLength); // QUERY, LL 6
    CHECK(sense_after({0x04, 0xF3, 0x00, 0x05, 0xD9, 0x70, 0x01}) == kSenseSfParameter);    // QUERY, F1 01
    CHECK(sense_after({0x04, 0xF4, 0x00, 0x04, 0xD9, 0x66}) == kSenseFaxNotSupported);      // image/fax
    CHECK(sense_after({0x04, 0xF4, 0x00, 0x04, 0xD9, 0x71}) == kSenseSfClassType);          // WSC customization
    // True Transparency Write (FR Appendix B): unsupported by the 5494.
    CHECK(sense_after({0x04, 0xF4, 0x00, 0x06, 0xD9, 0x6A, 0x01, 0x41}) == kSenseSfClassType);
    CHECK(sense_after({0x04, 0x16, 0x01, 0x00}) == kSenseLsidNotAssigned);                  // copy to printer
}

TEST_CASE("FR 15-11, 15-17/18, 15-20, 15-34: SBA column 0, SF addresses, field order and lengths") {
    Host h;
    auto sense_after = [&](const Bytes& d) {
        h.out.clear();
        h.write(d);
        REQUIRE(h.out.size() == 1);
        return sense_of(h.take());
    };
    // Column 0 is valid only as row 1 column 0 before an SF.
    CHECK(sense_after({0x04, 0x11, 0x00, 0x00, 0x11, 0x05, 0x00, 0x1D, 0x40, 0x00, 0x20, 0x00, 0x03}) == kSenseRowCol);
    h.write({0x04, 0x40, 0x04, 0x11, 0x00, 0x00, 0x11, 0x01, 0x00, 0x1D, 0x40, 0x00, 0x20, 0x00, 0x03});
    CHECK(h.out.empty());
    REQUIRE(h.e.fields().size() == 1);
    CHECK(h.e.fields()[0].start == 0);
    // A field defined above the last one: SF address not valid.
    h.write({0x04, 0x40, 0x04, 0x11, 0x00, 0x00, 0x11, 0x07, 0x0A, 0x1D, 0x40, 0x00, 0x20, 0x00, 0x05});
    CHECK(sense_after({0x04, 0x11, 0x00, 0x00, 0x11, 0x05, 0x0A, 0x1D, 0x40, 0x00, 0x20, 0x00, 0x05}) == kSenseFieldAddress);
    // A signed numeric field of 1: SF length not valid.
    CHECK(sense_after({0x04, 0x40, 0x04, 0x11, 0x00, 0x00, 0x11, 0x02, 0x02, 0x1D, 0x47, 0x00, 0x20, 0x00, 0x01}) == kSenseFieldLength);
    // A WDSF shorter than length + class + type.
    CHECK(sense_after({0x04, 0x11, 0x00, 0x00, 0x15, 0x00, 0x03, 0xD9}) == kSenseSfLength);
}

TEST_CASE("FR 15-17: without an SBA, an SF starts where the last SF's field ended") {
    Host h;
    // SF of 5 at row 2 col 2, two data characters, then an SF with no SBA.
    h.write(cat({{0x04, 0x40, 0x04, 0x11, 0x00, 0x00, 0x11, 0x02, 0x01, 0x1D, 0x40, 0x00, 0x20, 0x00, 0x05},
                 eb("AB"), {0x1D, 0x40, 0x00, 0x20, 0x00, 0x03}}));
    CHECK(h.out.empty());
    REQUIRE(h.e.fields().size() == 2);
    CHECK(h.e.fields()[1].start == h.e.fields()[0].end() + 1);   // after the first field's ending attribute
}

TEST_CASE("FR 15-4 to 15-19: Clear Unit's attribute, CFT's message line, SOH lock, FER blink") {
    Host h;
    h.write({0x04, 0x40});
    CHECK(h.e.cell(0, 1).ch == 0x20);                 // normal attribute at row 1 column 2
    // CFT puts the message line back to its default (row 24).
    h.write({0x04, 0x11, 0x00, 0x00, 0x01, 0x04, 0x00, 0x00, 0x00, 0x0A});
    REQUIRE(h.e.error_row() == 9);
    h.write({0x04, 0x50});
    CHECK(h.e.error_row() == 23);
    // An SOH locks the keyboard (here it was unlocked by the screen first).
    Host s;
    s.write(unlocked_field_screen());
    REQUIRE_FALSE(s.e.indicators().keyboard_locked);
    s.write({0x04, 0x11, 0x00, 0x00, 0x01, 0x01, 0x00});
    CHECK(s.e.indicators().keyboard_locked);
    // Field Exit required: the cursor blinks while it waits.
    Host f;
    f.write(unlocked_field_screen(0x4040));
    f.type("ABCDE");
    CHECK(f.e.indicators().cursor_blink);
    f.e.key_function(Key::FieldExit);
    CHECK_FALSE(f.e.indicators().cursor_blink);
}

// The cases below come from a second reading of chapter 15 and are named
// after its topics (15.n) instead of pages.

TEST_CASE("FR 15.27: a structured field whose length starts with 04 is not run as a command") {
    Host h;
    h.write(signon_stream());
    const int fields = int(h.e.fields().size());
    REQUIRE(fields > 0);
    h.out.clear();
    // LL 0440, class D9, an unclaimed type. Read as a command, 04 40 would
    // be Clear Unit.
    Bytes d{0x04, 0xF3, 0x04, 0x40, 0xD9, 0x3F};
    d.resize(2 + 0x0440, 0x00);
    h.write(d);
    REQUIRE(h.out.size() == 1);
    CHECK(sense_of(h.take()) == kSenseSfClassType);
    CHECK(int(h.e.fields().size()) == fields);     // the screen was not cleared
}

TEST_CASE("FR 15.6.12.2: forward edge trigger makes the checks auto enter makes") {
    Host h;
    // Field 1: forward edge trigger (FCW 8501), 2 positions. Field 2:
    // mandatory entry, unentered.
    h.write({0x04, 0x40, 0x04, 0x11, 0x00, 0x08,
             0x01, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
             0x11, 0x02, 0x01, 0x1D, 0x40, 0x00, 0x85, 0x01, 0x20, 0x00, 0x02,
             0x11, 0x03, 0x01, 0x1D, 0x40, 0x08, 0x20, 0x00, 0x02,
             0x04, 0x42, 0x00, 0x00});
    h.type("AB");                                 // fills field 1: the trigger
    CHECK(h.out.empty());
    CHECK(h.e.indicators().error_code == kErrMandatoryEnterAid);
    CHECK(h.e.cursor_row() == 2);
}

TEST_CASE("FR 15.8: WRITE ERROR CODE with nothing after it is refused and changes nothing") {
    Host h;
    h.write(unlocked_field_screen());
    h.write(cat({{0x04, 0x11, 0x00, 0x00, 0x11, 0x18, 0x01}, eb("STATUS")}));
    h.out.clear();
    h.write({0x04, 0x21});
    REQUIRE(h.out.size() == 1);
    CHECK(sense_of(h.take()) == kSensePrematureEnd);
    CHECK(h.e.indicators().error == ErrorState::None);
    CHECK(h.row(23) == "STATUS");
    CHECK_FALSE(h.e.indicators().keyboard_locked);
}

TEST_CASE("FR 15.8: an IC order in WRITE ERROR CODE forgets the field that was being keyed") {
    Host h;
    // Field 1: mandatory fill, 4 positions at 2,2. Field 2: 2 positions at 3,2.
    h.write({0x04, 0x40, 0x04, 0x11, 0x00, 0x08,
             0x01, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
             0x11, 0x02, 0x01, 0x1D, 0x40, 0x07, 0x20, 0x00, 0x04,
             0x11, 0x03, 0x01, 0x1D, 0x40, 0x00, 0x20, 0x00, 0x02});
    h.type("AB");                                 // field 1 is active and unfilled
    h.write(cat({{0x04, 0x21, 0x13, 0x03, 0x02}, eb("BAD")}));
    h.e.key_function(Key::Reset);
    REQUIRE(h.e.cursor_row() == 2);
    // Field 1's exit check does not run: the cursor was taken out of it.
    CHECK(h.e.key_function(Key::CursorDown) == KeyResult::Accepted);
    CHECK(h.e.indicators().error == ErrorState::None);
}

TEST_CASE("FR 15.6.6: a cursor the host moves out of the field being keyed ends it, whichever key comes next") {
    // Field 1: mandatory fill, 4 positions at 2,2. Field 2: 2 positions at 3,2.
    const Bytes screen{0x04, 0x40, 0x04, 0x11, 0x00, 0x08,
                       0x01, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                       0x11, 0x02, 0x01, 0x1D, 0x40, 0x07, 0x20, 0x00, 0x04,
                       0x11, 0x03, 0x01, 0x1D, 0x40, 0x00, 0x20, 0x00, 0x02};
    SUBCASE("a cursor key") {
        Host h;
        h.write(screen);
        h.type("AB");                                 // field 1 is active and unfilled
        h.write({0x04, 0x11, 0x00, 0x00, 0x14, 0x0A, 0x0A});   // WTD, MC 10,10
        REQUIRE(h.out.empty());
        CHECK(h.e.key_function(Key::CursorRight) == KeyResult::Accepted);
        CHECK(h.e.indicators().error == ErrorState::None);
        CHECK(h.e.cursor_row() == 9);
        CHECK(h.e.cursor_col() == 10);
    }
    SUBCASE("a data key in another field") {
        Host h;
        h.write(screen);
        h.type("AB");
        h.write({0x04, 0x11, 0x00, 0x00, 0x14, 0x03, 0x02});   // WTD, MC to field 2
        REQUIRE(h.out.empty());
        h.type("X");
        CHECK(h.e.indicators().error == ErrorState::None);
        // Field 2 is now the one being keyed; field 1 is not checked again.
        CHECK(h.e.key_function(Key::CursorUp) == KeyResult::Accepted);
        CHECK(h.e.indicators().error == ErrorState::None);
    }
    SUBCASE("a cursor the host leaves inside the field keeps it active") {
        Host h;
        h.write(screen);
        h.type("AB");
        h.write({0x04, 0x11, 0x00, 0x00, 0x14, 0x02, 0x03});   // WTD, MC 2,3: still in field 1
        REQUIRE(h.out.empty());
        CHECK(h.e.key_function(Key::CursorDown) == KeyResult::Error);
        CHECK(h.e.indicators().error_code == kErrMandatoryFill);
    }
}

TEST_CASE("FR 15.6.12.2: a signed numeric self-check field is checked up to 32 digits") {
    auto errors = [](uint8_t len) {
        int n = 0;
        for (char c = '0'; c <= '9'; ++c) {
            Host h;
            h.write(field_with_fcws(0x4700, {0xB1A0}, len));
            h.type(std::string(size_t(len) - 2, '7') + c);   // every digit position
            if (h.e.indicators().error_code == kErrSelfCheck) ++n;
        }
        return n;
    };
    CHECK(errors(33) == 9);     // 32 digits and the sign: one check digit fits
    CHECK(errors(34) == 0);     // 33 digits and the sign: not checked
}

TEST_CASE("FR 15.21, 15.23: Save Screen keeps the field being keyed, and Restore brings it back") {
    Host h;
    h.write(field_with_fcws(0x4007, {}, 4));      // mandatory fill
    h.type("AB");
    h.write({0x04, 0x02});
    REQUIRE(h.out.size() == 1);
    const Bytes img(h.out.front().data.begin() + 2, h.out.front().data.end());
    h.out.clear();
    h.write({0x04, 0x40});                        // another screen in between
    h.write(cat({{0x04, 0x12}, img}));
    REQUIRE(h.out.empty());
    REQUIRE_FALSE(h.e.indicators().keyboard_locked);
    // Back in the half-filled field: leaving it is still an error.
    CHECK(h.e.key_function(Key::CursorDown) == KeyResult::Error);
    CHECK(h.e.indicators().error_code == kErrMandatoryFill);
}

TEST_CASE("FR 15.3: Clear Unit forgets the field that was being keyed") {
    Host h;
    h.write(field_with_fcws(0x4007, {}, 4));      // mandatory fill at 2,2
    h.type("AB");
    // The same format again, with the host's own data half filling the field.
    h.write(cat({field_with_fcws(0x4007, {}, 4), {0x11, 0x02, 0x02}, eb("XY"), {0x13, 0x02, 0x02}}));
    // The operator has keyed nothing in it: the cursor may leave.
    CHECK(h.e.key_function(Key::CursorDown) == KeyResult::Accepted);
    CHECK(h.e.indicators().error == ErrorState::None);
}
