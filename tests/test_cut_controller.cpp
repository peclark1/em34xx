// SPDX-License-Identifier: GPL-3.0-or-later
// The coax CUT controller (host/coax/cut_controller.hpp): key bytes from
// the terminal's poll responses.
#include "ebcdic/codepage.hpp"
#include "host/coax/cut_controller.hpp"
#include "input/set3_keyboard.hpp"
#include "machine/clipboard_paste.hpp"
#include "machine/qcmd_screen.hpp"
#include "tn3270/engine.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <functional>
#include <initializer_list>
#include <thread>

using namespace em34xx;

namespace {
// Answers the controller as a terminal with the given ID and feature 7,
// until it has completed identification and loaded its control byte.
bool identify(CutController& cut, uint64_t& t, uint8_t id, uint8_t eab) {
    for (int i = 0; i < 2000; ++i) {
        t += 4'000'000;
        cut.advance(t);
        CoaxMessage msg;
        if (!cut.to_terminal(msg)) continue;
        const CoaxWord w = msg.front();
        const uint8_t c = w.byte();
        if (w.bits == CoaxWord::command(0x01).bits) cut.from_terminal({CoaxWord::turnaround()});
        else if (w.bits == CoaxWord::command(0x02).bits) {
            cut.from_terminal({CoaxWord::turnaround()});
            // The next poll gets the power-on-reset status.
            t += 4'000'000;
            cut.advance(t);
            CoaxMessage p;
            if (cut.to_terminal(p)) cut.from_terminal({CoaxWord{uint16_t(0x02 << 2 | 2)}});
        } else if (w.bits == CoaxWord::command(0x09).bits) cut.from_terminal({CoaxWord::data(id)});
        else if ((c & 0x0F) == 0x07 && w.is_command())
            cut.from_terminal({CoaxWord::data((c >> 4) == 7 ? eab : 0x00)});
        else {
            cut.from_terminal({CoaxWord::turnaround()});
            if (w.bits == CoaxWord::command(0x0A).bits) return true;   // load control: running
        }
    }
    return false;
}

} // namespace

TEST_CASE("3483 on coax: set-3 key bytes with F0 breaks, Shift releases Caps Lock") {
    // The 3483 forwards its keyboard's bytes: Shift 12 ... F0 12, Caps
    // Lock 14 ... F0 14 [observed]. Typing after a released Shift or a
    // Caps Lock pressed twice must give lower case.
    using K = CoaxKey::Kind;
    CutController cut(nullptr);
    CoaxKey a;
    auto type = [&](std::initializer_list<uint8_t> bytes) {
        uint8_t ch = 0;
        for (uint8_t b : bytes)
            if (cut.decode_key(b, a) && a.kind == K::Character) ch = a.ebcdic;
        return ch;
    };
    CHECK(type({0x1C}) == 0x81);                          // a
    CHECK(type({0x12, 0x1C, 0xF0, 0x12}) == 0xC1);        // Shift+a: A
    CHECK_FALSE(cut.keyboard().shift());
    CHECK(type({0x1C}) == 0x81);                          // a again
    CHECK(type({0x14, 0xF0, 0x14, 0x1C}) == 0xC1);        // Caps Lock: A
    CHECK(cut.keyboard().caps_lock());
    CHECK(type({0x14, 0xF0, 0x14, 0x1C}) == 0x81);        // Caps Lock again: a
    CHECK(type({0x14, 0xF0, 0x14}) == 0);
    CHECK(type({0x12, 0xF0, 0x12, 0x1C}) == 0x81);        // Shift releases the lock
    CHECK_FALSE(cut.keyboard().caps_lock());
    CHECK(type({0x59, 0x1E}) == 0x7C);                    // right Shift+2: @
    CHECK(type({0xF0, 0x59, 0x1E}) == 0xF2);              // released: 2
    CHECK(type({0x53}) == 0xE0);                          // \ left of New Line
}

TEST_CASE("3483 on coax: the 122-key keyboard's 3270 keys") {
    // PCOMM/3270's 122-key layout (S20H-1773 5.1.1) by set-3 position.
    using K = CoaxKey::Kind;
    using tn3270::Aid;
    using tn3270::Key;
    CutController cut(nullptr);
    // Presses `pos` with Shift (12) or Alt (19) held as asked.
    auto press = [&](uint8_t pos, bool shift = false, bool alt = false) {
        CoaxKey k, out;
        if (shift) cut.decode_key(0x12, k);
        if (alt) cut.decode_key(0x19, k);
        cut.decode_key(pos, out);
        if (alt) { cut.decode_key(0xF0, k); cut.decode_key(0x19, k); }
        if (shift) { cut.decode_key(0xF0, k); cut.decode_key(0x12, k); }
        return out;
    };
    auto is_aid = [](const CoaxKey& k, uint8_t aid) { return k.kind == K::Aid && k.aid == aid; };
    auto is_key = [](const CoaxKey& k, Key key) { return k.kind == K::Key && k.key == key; };
    CHECK(press(0x05).kind == K::Attn);
    CHECK(press(0x05, false, true).kind == K::SysReq);
    CHECK(press(0x05, true).kind == K::SysReq);
    CHECK(is_aid(press(0x06), uint8_t(Aid::Clear)));
    CHECK(is_key(press(0x0C), Key::EraseInput));
    CHECK(is_key(press(0x0B), Key::EraseEOF));
    CHECK(is_aid(press(0x67), uint8_t(Aid::PA1)));
    CHECK(is_key(press(0x67, true), Key::Dup));
    CHECK(is_aid(press(0x6E), uint8_t(Aid::PA2)));
    CHECK(is_key(press(0x6E, true), Key::FieldMark));
    CHECK(is_aid(press(0x6F, false, true), uint8_t(Aid::PA3)));
    CHECK(press(0x6F).kind == K::None);
    CHECK(is_key(press(0x64), Key::BackTab));
    CHECK(is_key(press(0x65), Key::Insert));
    CHECK(is_key(press(0x6D), Key::Delete));
    CHECK(is_key(press(0x62, false, true), Key::Home));
    CHECK(press(0x62).kind == K::None);   // Rule: local
    CHECK(is_key(press(0x0D, true), Key::BackTab));
    CHECK(is_key(press(0x5A), Key::NewLine));
    CHECK(is_aid(press(0x58), uint8_t(Aid::Enter)));
    CHECK(is_key(press(0x11), Key::Reset));
    CHECK(is_aid(press(0x07), tn3270::pf_aid(1)));
    CHECK(is_aid(press(0x5E), tn3270::pf_aid(12)));
    CHECK(is_aid(press(0x08), tn3270::pf_aid(13)));   // the upper row
    CHECK(is_aid(press(0x5F), tn3270::pf_aid(24)));
    CHECK(press(0x83).kind == K::None);
}

TEST_CASE("CUT controller: a terminal is reset only after two seconds of answers") {
    // A terminal that has just come on line is still starting up; a RESET
    // then left the 3472's keyboard disabled [observed in emulation].
    CutController cut(nullptr);
    uint64_t t = 0;
    // One poll: the controller's next message, answered with TT/AR (or
    // nothing); returns that message's first word.
    auto poll = [&](bool answer) {
        t += 4'000'000;
        cut.advance(t);
        CoaxMessage msg;
        if (!cut.to_terminal(msg)) return CoaxWord{0xFFFF};
        if (answer) cut.from_terminal({CoaxWord::turnaround()});
        else cut.no_response();
        return msg.front();
    };
    auto sent_reset = [&](unsigned polls, bool answer) {
        for (unsigned i = 0; i < polls; ++i)
            if (poll(answer).bits == CoaxWord::command(0x02).bits) return true;
        return false;
    };
    CHECK_FALSE(sent_reset(100, false));   // nobody there
    CHECK_FALSE(sent_reset(400, true));    // 1.6 s of answers: still waiting
    CHECK_FALSE(sent_reset(3, false));     // silent again: start over
    CHECK_FALSE(sent_reset(400, true));
    CHECK(sent_reset(200, true));          // past 2 s: RESET
}

TEST_CASE("CUT controller: feature 79 is an EAB with colour, 78 one without") {
    // The 3483 answers 79 at feature address 7; the 3472 answers 78 for its
    // display type 1 [observed in emulation]. Identify runs again for a
    // terminal that replaces another.
    CutController cut(nullptr);
    uint64_t t = 0;
    REQUIRE(identify(cut, t, 0x04, 0x79));
    CHECK(cut.has_eab());
    CHECK(cut.has_eab_colour());
    cut.terminal_reset();
    REQUIRE(identify(cut, t, 0x04, 0x78));
    CHECK(cut.has_eab());
    CHECK_FALSE(cut.has_eab_colour());
    cut.terminal_reset();
    REQUIRE(identify(cut, t, 0x04, 0x00));
    CHECK_FALSE(cut.has_eab());
}

namespace {
// A host that accepts the connection and closes it at once.
class ClosingTransport : public telnet::Transport {
public:
    bool connect(const std::string&, uint16_t, std::string&) override { return true; }
    int recv(uint8_t*, size_t, int) override { return -1; }
    bool send(const uint8_t*, size_t) override { return true; }
    void close() override {}
    std::string describe() const override { return "closing"; }
};
} // namespace

TEST_CASE("CUT controller: a session the host closes is opened again; a hold lasts until reset") {
    TelnetConfig cfg;
    cfg.host = "host.example";
    cfg.tls = true;
    CutController::ClientFactory make = [](const TelnetConfig& cfg, int rows, int cols) {
        return std::make_unique<tn3270::Client>(
            cfg, [](std::string&) { return std::unique_ptr<telnet::Transport>(new ClosingTransport); }, rows, cols);
    };
    SessionCycleOptions opt;
    opt.reconnect_min_ms = 1;
    opt.reconnect_max_ms = 1;
    CutController cut(make, cfg, opt);
    CHECK(cut.bridges_sessions());
    uint64_t t = 0;
    CHECK(cut.sessions_started() == 0);
    REQUIRE(identify(cut, t, 0x04, 0x79));
    auto run_until = [&](const std::function<bool()>& done) {
        for (int i = 0; i < 400 && !done(); ++i) {
            cut.advance(t += 4'000'000);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return done();
    };
    CHECK(run_until([&] { return cut.sessions_started() >= 3; }));   // redialled
    auto st = cut.session_status();
    REQUIRE(st.size() == 1);
    CHECK(st[0].tls);
    CHECK(st[0].peer == "host.example:23");
    CHECK(cut.disconnect_station(0));                // a refused certificate
    const unsigned held_at = cut.sessions_started();
    run_until([] { return false; });
    CHECK(cut.sessions_started() == held_at);
    CHECK(cut.session_status()[0].held);
    cut.terminal_reset();                            // lifts the hold
    REQUIRE(identify(cut, t, 0x04, 0x79));
    CHECK(run_until([&] { return cut.sessions_started() > held_at; }));
}


TEST_CASE("CUT controller negotiates the detected screen model before opening each TN3270 session") {
    TelnetConfig cfg;
    cfg.host = "host.example";
    struct Geometry {
        uint8_t id;
        int rows, cols;
        const char* type;
    };
    const Geometry models[] = {{0x04, 24, 80, "IBM-3279-2-E"}, {0x06, 32, 80, "IBM-3279-3-E"},
                               {0x0E, 43, 80, "IBM-3279-4-E"}, {0x0C, 27, 132, "IBM-3279-5-E"}};
    unsigned opened = 0;
    CutController::ClientFactory make = [&](const TelnetConfig& actual, int rows, int cols) {
        REQUIRE(opened < 4);
        const Geometry& m = models[opened++];
        CHECK(actual.terminal_type == m.type);
        CHECK(rows == m.rows);
        CHECK(cols == m.cols);
        return std::make_unique<tn3270::Client>(
            actual, [](std::string&) { return std::make_unique<ClosingTransport>(); }, rows, cols);
    };
    SessionCycleOptions opt;
    opt.reconnect = false;
    CutController cut(make, cfg, opt);
    uint64_t t = 0;
    cut.advance(t);
    CHECK(opened == 0);   // no host connection while the firmware is booting
    for (const auto& m : models) {
        CAPTURE(m.id);
        REQUIRE(identify(cut, t, m.id, 0x79));
        CHECK(cut.rows() == m.rows);
        cut.terminal_reset();
        cut.advance(t += 4'000'000);
    }
    CHECK(opened == 4);
}

TEST_CASE("CUT controller preserves a terminal type override and the monochrome variant") {
    const auto run = [](const std::string& override_type, const std::string& expected) {
        TelnetConfig cfg;
        cfg.host = "host.example";
        cfg.terminal_type = override_type;
        bool opened = false;
        CutController::ClientFactory make = [&](const TelnetConfig& actual, int rows, int cols) {
            CHECK(actual.terminal_type == expected);
            CHECK(rows == 43);
            CHECK(cols == 80);
            opened = true;
            return std::make_unique<tn3270::Client>(
                actual, [](std::string&) { return std::make_unique<ClosingTransport>(); }, rows, cols);
        };
        CutController cut(make, cfg, SessionCycleOptions(), "IBM-3278-2-E");
        uint64_t t = 0;
        REQUIRE(identify(cut, t, 0x0E, 0x78));
        CHECK(opened);
    };
    run("", "IBM-3278-4-E");
    run("IBM-3279-4-E", "IBM-3279-4-E");
}


namespace {

class ReadyTransport : public telnet::Transport {
public:
    bool connect(const std::string&, uint16_t, std::string&) override { return true; }
    int recv(uint8_t* buf, size_t len, int) override {
        const auto n = std::min(len, hello_.size() - received_);
        if (n == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::copy_n(hello_.data() + received_, n, buf);
        received_ += n;
        return int(n);
    }
    bool send(const uint8_t*, size_t) override { return true; }
    void close() override {}
    std::string describe() const override { return "scripted TN3270"; }

private:
    const std::vector<uint8_t> hello_{
        telnet::IAC, telnet::DO, telnet::OPT_TTYPE, telnet::IAC, telnet::SB,
        telnet::OPT_TTYPE, telnet::TT_SEND, telnet::IAC, telnet::SE,
        telnet::IAC, telnet::DO, telnet::OPT_BINARY, telnet::IAC, telnet::WILL, telnet::OPT_BINARY,
        telnet::IAC, telnet::DO, telnet::OPT_EOR, telnet::IAC, telnet::WILL, telnet::OPT_EOR,
    };
    size_t received_ = 0;
};

} // namespace

TEST_CASE("TN3270 block paste confirms coax keys and respects ISPF-style edit fields") {
    TelnetConfig cfg;
    cfg.host = "host.example";
    tn3270::Client* client = nullptr;
    CutController cut([&](const TelnetConfig& c, int rows, int cols) {
        auto session = std::make_unique<tn3270::Client>(
            c, [](std::string&) { return std::make_unique<ReadyTransport>(); }, rows, cols);
        client = session.get();
        return session;
    }, cfg);
    uint64_t t = 0;
    REQUIRE(identify(cut, t, 0x0E, 0x79));
    for (int i = 0; i < 1000 && !cut.paste_feedback().online; ++i) {
        cut.advance(t += 4'000'000);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(cut.paste_feedback().online);
    REQUIRE(client);
    auto& engine = client->engine();

    // Model-4 presentation space with separate line-command and source
    // fields. Place the input past row 24 to exercise alternate geometry.
    constexpr int row = 27, cols = 80, margin = 8;
    constexpr int start = row * cols + margin;
    std::vector<uint8_t> panel{0x7E, 0x02};
    auto at = [&](int a) {
        uint8_t hi, lo;
        tn3270::encode_address(a, hi, lo);
        panel.insert(panel.end(), {0x11, hi, lo});
    };
    for (int r = row; r < row + 4; ++r) {
        at(r * cols);
        panel.insert(panel.end(), {0x1D, 0x40});   // line-command field
        at(r * cols + margin - 1);
        panel.insert(panel.end(), {0x1D, 0x40});   // source field
    }
    at((row + 4) * cols);
    panel.insert(panel.end(), {0x1D, 0x60});       // protected bottom marker
    at(start);
    panel.push_back(0x13);                        // Insert Cursor

    std::vector<std::vector<uint8_t>> out;
    engine.process(panel, out);
    REQUIRE(cut.paste_feedback().rows == 43);
    REQUIRE(cut.paste_feedback().field_start == start);

    Set3Keyboard keyboard(KeyboardType::Terminal122);
    keyboard.power_on();
    while (keyboard.has_output()) keyboard.read_output();
    keyboard.host_write(0xF8);                    // exercise Shift and key breaks
    REQUIRE(keyboard.read_output() == 0xFA);
    std::optional<uint8_t> key;
    const auto position = [&](uint32_t hid) { return keyboard.paste_position(hid); };
    const auto inject = [&](PasteStroke stroke) {
        CHECK(stroke.hid != 0x28);                // Return must stay manual
        CHECK(stroke.hid != 0xE4);                // terminal Enter
        return keyboard.paste_key(stroke.hid, stroke.shift);
    };
    const auto tick = [&](PasteFlow& flow) {
        if (!key && keyboard.has_output()) key = keyboard.read_output();
        cut.advance(t += 4'000'000);
        CoaxMessage msg;
        if (cut.to_terminal(msg)) {
            const bool poll = msg.front().bits == CoaxWord::command(0x01).bits;
            if (poll && key) {
                cut.from_terminal({CoaxWord{uint16_t(*key << 2 | 2)}});
                key.reset();
            } else {
                cut.from_terminal({CoaxWord::turnaround()});
            }
        }
        flow.advance(t / 1'000'000, cut.paste_feedback(), !key && keyboard.paste_idle(), position, inject);
    };
    const auto run = [&](PasteFlow& flow, std::string_view text) {
        ClipboardPaste queue;
        REQUIRE(queue.start(text));
        REQUIRE(flow.start(std::move(queue), t / 1'000'000, cut.paste_feedback()));
        for (int i = 0; i < 1500 && flow.working(); ++i) tick(flow);
    };

    SUBCASE("single-line paste keeps timed pacing and field paste is refused") {
        ClipboardPaste queue;
        PasteFlow flow;
        REQUIRE(queue.start(std::string_view("A\tB")));
        CHECK_FALSE(flow.start(std::move(queue), t / 1'000'000, cut.paste_feedback()));
        REQUIRE(queue.start(std::string_view("A")));
        REQUIRE(flow.start(std::move(queue), t / 1'000'000, cut.paste_feedback()));
        CHECK_FALSE(flow.adaptive());
    }
    SUBCASE("preserve indentation and blank rows") {
        PasteFlow flow;
        run(flow, "Ab\r\n  C;\n\nD");
        CHECK(flow.status() == PasteStatus::Complete);
        CHECK(engine.cell(start).ch == 0xC1);
        CHECK(engine.cell(start + 1).ch == 0x82);
        CHECK(engine.cell(start + cols).ch == 0x40);
        CHECK(engine.cell(start + cols + 1).ch == 0x40);
        CHECK(engine.cell(start + cols + 2).ch == 0xC3);
        CHECK(engine.cell(start + cols + 3).ch == 0x5E);
        CHECK(engine.cell(start + 2 * cols).ch == 0);
        CHECK(engine.cell(start + 3 * cols).ch == 0xC4);
        CHECK(engine.cell((row + 1) * cols + 1).ch == 0); // line-command field
        CHECK_FALSE(engine.keyboard_locked());          // no AID was sent
    }
    SUBCASE("stop before a protected row") {
        PasteFlow flow;
        run(flow, "A\nB\nC\nD\nE");
        CHECK(flow.status() == PasteStatus::Failed);
        CHECK(engine.cell(start + 3 * cols).ch == 0xC4);
        CHECK(engine.cell(start + 4 * cols).ch == 0);
        CHECK_FALSE(engine.operator_error());
    }
    SUBCASE("stop if the host replaces the edit panel during paste") {
        ClipboardPaste queue;
        REQUIRE(queue.start(std::string_view("A\nB")));
        PasteFlow flow;
        REQUIRE(flow.start(std::move(queue), t / 1'000'000, cut.paste_feedback()));
        for (int i = 0; i < 500 && engine.cell(start).ch == 0; ++i) tick(flow);
        REQUIRE(engine.cell(start).ch == 0xC1);
        engine.process(panel, out);
        for (int i = 0; i < 500 && flow.working(); ++i) tick(flow);
        CHECK(flow.status() == PasteStatus::Failed);
        CHECK(engine.cell(start + cols).ch == 0);
    }
}


TEST_CASE("ISPF clipboard queue submits once and waits for operator review on TN3270") {
    TelnetConfig cfg;
    cfg.host = "host.example";
    tn3270::Client* client = nullptr;
    CutController cut([&](const TelnetConfig& c, int rows, int cols) {
        auto session = std::make_unique<tn3270::Client>(
            c, [](std::string&) { return std::make_unique<ReadyTransport>(); }, rows, cols);
        client = session.get();
        return session;
    }, cfg);
    uint64_t t = 0;
    REQUIRE(identify(cut, t, 0x0E, 0x79));
    for (int i = 0; i < 1000 && !cut.paste_feedback().online; ++i) {
        cut.advance(t += 4'000'000);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(cut.paste_feedback().online);
    REQUIRE(client);

    std::vector<uint8_t> shell{0x7E, 0x02, 0x1D, 0x60};
    auto at = [&](int addr) {
        uint8_t hi, lo;
        tn3270::encode_address(addr, hi, lo);
        shell.insert(shell.end(), {0x11, hi, lo});
    };
    const auto& cp = *ebcdic::CodePage::find("37");
    auto label = [&](int addr, std::string_view s) {
        at(addr);
        for (char ch : s) {
            uint8_t e;
            REQUIRE(cp.from_unicode(ch, e));
            shell.push_back(e);
        }
    };
    label(2 * 80 + 31, "ISPF Command Shell");
    label(3 * 80 + 1, "Enter TSO or Workstation commands below:");
    label(5 * 80 + 1, "===>");
    constexpr int start = 5 * 80 + 7;
    at(start - 1);
    shell.insert(shell.end(), {0x1D, 0x40, 0x13});
    at(8 * 80 - 1);
    shell.insert(shell.end(), {0x1D, 0x60});
    label(9 * 80 + 1, "Place cursor on choice and press enter to Retrieve command");
    label(11 * 80 + 1, "=> LISTCAT ENTRIES(MFS) ALL");

    auto& engine = client->engine();
    std::vector<std::vector<uint8_t>> out;
    engine.process(shell, out);
    QcmdPanel panel;
    auto observation = [&] {
        cut.qcmd_panel(panel);
        return qcmd_observation(panel, cut.paste_feedback());
    };
    auto send_key = [&](uint8_t key) {
        for (int i = 0; i < 500; ++i) {
            cut.advance(t += 4'000'000);
            CoaxMessage msg;
            if (!cut.to_terminal(msg)) continue;
            if (msg.front().bits == CoaxWord::command(0x01).bits) {
                cut.from_terminal({CoaxWord{uint16_t(key << 2 | 2)}});
                return true;
            }
            cut.from_terminal({CoaxWord::turnaround()});
        }
        return false;
    };
    auto o = observation();
    REQUIRE(o.recognized);
    CHECK(o.ispf);
    CHECK(o.command_start == start);
    CHECK(o.command_limit == 72);

    QcmdQueue queue;
    CHECK_FALSE(queue.start(std::string(73, 'a'), o, t / 1'000'000));
    REQUIRE(queue.start("a\nb", o, t / 1'000'000));
    REQUIRE(queue.advance(o, t / 1'000'000) == QcmdAction::TypeCommand);
    REQUIRE(send_key(0x1C)); // a
    o = observation();
    CHECK(o.command_text == "a");
    o.typing_complete = true;
    REQUIRE(queue.advance(o, t / 1'000'000) == QcmdAction::SubmitEnter);
    REQUIRE(send_key(0x58)); // terminal Enter
    CHECK(engine.keyboard_locked());
    CHECK(cut.paste_feedback().enter_accepted);

    SUBCASE("unlock alone is not a fresh host response") {
        queue.advance(observation(), t / 1'000'000);
        CHECK(queue.state() == QcmdState::Waiting);
        engine.key(tn3270::Key::Reset);
        CHECK(queue.advance(observation(), t / 1'000'000) == QcmdAction::None);
        CHECK(queue.state() == QcmdState::Waiting);
    }
    SUBCASE("a fresh shell pauses even when the command field is empty") {
        engine.process(shell, out);
        CHECK(queue.advance(observation(), t / 1'000'000) == QcmdAction::None);
        CHECK(queue.state() == QcmdState::Paused);
        CHECK(queue.entries()[0] == QcmdEntry::Returned);
        CHECK(queue.entries()[1] == QcmdEntry::Queued);
        REQUIRE(queue.resume(observation(), t / 1'000'000));
        CHECK(queue.index() == 1);
        CHECK(queue.advance(observation(), t / 1'000'000) == QcmdAction::TypeCommand);
    }
    SUBCASE("a different screen pauses and resume requires returning to the shell") {
        engine.process({0xF5, 0x00}, out);
        CHECK(queue.advance(observation(), t / 1'000'000) == QcmdAction::None);
        CHECK(queue.state() == QcmdState::Paused);
        CHECK_FALSE(queue.can_resume(observation()));
        engine.process(shell, out);
        REQUIRE(queue.resume(observation(), t / 1'000'000));
        CHECK(queue.index() == 1);
    }
}
