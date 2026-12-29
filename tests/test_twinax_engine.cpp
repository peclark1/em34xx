// SPDX-License-Identifier: GPL-3.0-or-later
// Twinax link engine: programs, descriptors, data movers, events and the
// 3477 loopback test registers. The engine programs below are written for
// these tests from the opcode set documented in docs/bringup-3477.md.
#include "bus/bus.hpp"
#include "hw/twinax_engine.hpp"
#include "host/twinax/twinax_link.hpp"

#include "models/board_3477.hpp"
#include "models/board_3486.hpp"
#include <doctest/doctest.h>

#include <algorithm>
#include <initializer_list>
#include <memory>
#include <utility>

using namespace em34xx;

namespace {

constexpr uint64_t kClock = 8000000;

// Test programs (one per class: queue, write, poll, read).
const std::initializer_list<uint8_t> kQueue = {0x55, 0x22, 0x56, 0x20, 0x57, 0x21, 0x5F, 0x23, 0x82,
                                               0xA2, 0x40, 0x36, 0x41, 0x37, 0x42, 0x35, 0x84};
const std::initializer_list<uint8_t> kWrite = {0x54, 0x88, 0x5F, 0x34, 0x50, 0x20, 0x51, 0x21, 0x52, 0x22,
                                               0x53, 0x23, 0xA2, 0x40, 0x30, 0x41, 0x31, 0x90, 0x84};
const std::initializer_list<uint8_t> kRead = {0x54, 0x88, 0x5F, 0x34, 0x50, 0x20, 0x51, 0x21, 0x52, 0x22,
                                              0x53, 0x23, 0xC0, 0xA1, 0x40, 0x30, 0x41, 0x31, 0x90, 0x84};

struct Rig {
    Bus bus{20};
    std::unique_ptr<TwinaxEngine> eng;
    uint16_t req = 0;   // request bits, channel n in byte n

    explicit Rig(unsigned channels = 2) {
        bus.map_ram("ram", 0, 0x10000);
        eng = std::make_unique<TwinaxEngine>(bus, channels, kClock, channels == 3 ? kLinkLayout3486 : kLinkLayout3477);
        eng->set_raise([this](unsigned ch, uint8_t bits) { req = uint16_t(req | (bits << (8 * ch))); });
        eng->set_pending([this](unsigned ch) { return uint8_t((req >> (8 * ch)) & 0x7F); });
        eng->reset();
        // Class table: Read Activate 00 -> C0, Write Activate 01 -> 40,
        // Poll 10 -> 80, everything else 00 (queue).
        bus.poke8(0x60 + 0x00, 0xC0);
        bus.poke8(0x60 + 0x01, 0x40);
        bus.poke8(0x60 + 0x10, 0x80);
        for (unsigned ch = 0; ch < channels && ch < 2; ++ch) {
            load(ch, 0, kQueue);
            load(ch, 1, kWrite);
            load(ch, 2, {0x58, 0x24, 0x5A, 0x25, 0x5C, 0x26, 0x5D, uint8_t(0x27 + ch), 0xC0, 0x5F, 0x3B, 0x84});
            load(ch, 3, kRead);
            eng->set_station_address(ch, uint8_t(ch ? 5 : 2));
            eng->set_channel_enabled(ch, true);
            desc(ch, 0x0C, 0x0E);   // power-on exception
            desc(ch, 0x0A, 0x02);
        }
        eng->set_running(true);
    }
    void load(unsigned ch, unsigned prog, std::initializer_list<uint8_t> bytes) {
        uint32_t a = 0x80 + 0x80 * ch + 32 * prog;
        for (uint8_t b : bytes) bus.poke8(a++, b);
    }
    void desc(unsigned ch, unsigned off, uint8_t v) { bus.poke8(0x180 + 16 * ch + off, v); }
    uint8_t desc(unsigned ch, unsigned off) const { return bus.peek8(0x180 + 16 * ch + off); }
    uint16_t desc16(unsigned ch, unsigned off) const {
        return uint16_t(desc(ch, off) | (desc(ch, off + 1) << 8));
    }
    void desc16(unsigned ch, unsigned off, uint16_t v) {
        desc(ch, off, uint8_t(v));
        desc(ch, off + 1, uint8_t(v >> 8));
    }
    // Send a message as the controller and return the station's response.
    TwinaxMessage send(TwinaxMessage msg) {
        auto host = std::make_unique<ScriptTwinaxHost>();
        ScriptTwinaxHost* h = host.get();
        eng->set_host([h]() -> TwinaxHost* { return h; });
        // 20 ms of line time, or more for a long message.
        const uint64_t cycles = std::max<uint64_t>(160000, 2 * eng->message_cycles(msg.size()));
        h->queue(std::move(msg));
        for (uint64_t t = 0; t < cycles; t += 80) eng->tick(80);
        auto got = h->take_received();
        eng->set_host(nullptr);
        return got.empty() ? TwinaxMessage{} : got.front();
    }
};

TwinaxMessage poll(uint8_t addr, uint8_t cmd = 0x30) { return {TwinaxFrame{cmd, addr}}; }

} // namespace

TEST_CASE("twinax engine: poll is answered from the descriptor") {
    Rig r;
    // Before the two-frame response is enabled: one frame, address 7.
    TwinaxMessage resp = r.send(poll(2));
    REQUIRE(resp.size() == 1);
    CHECK(resp[0].address == 7);
    CHECK((resp[0].data & 0x1E) == 0x0E);   // power-on exception
    CHECK((resp[0].data & 0x80) == 0);      // not busy
    CHECK((r.req & 0x01) != 0);             // event: response sent
    CHECK(r.desc(0, 0x0B) == 0x00);         // program cleared the polled flag
    r.req = 0;

    // Two-frame response: status with the station address, then byte 2.
    r.desc(0, 0x0A, 0x06);
    r.desc(0, 0x0C, 0x00);
    r.desc(0, 0x0D, 0x45);
    r.eng->write_control(0, 0x10);   // the firmware posts the byte
    resp = r.send(poll(2));
    REQUIRE(resp.size() == 2);
    CHECK(resp[0].address == 2);
    CHECK((resp[0].data & 0x9E) == 0);
    CHECK(resp[1].data == 0x45);
    CHECK(resp[1].address == 7);
    // The next poll's ACK confirms the response that carried the byte: 00 at
    // the same level from then on.
    r.req = 0;
    const TwinaxMessage after = r.send(poll(2));
    CHECK(after[1].data == 0x00);
    CHECK(((after[0].data ^ resp[0].data) & 0x01) == 0);
    // Once a poll with ACK took the next byte, polls without leave it in place.
    r.req = 0;
    r.eng->write_control(0, 0x10);
    CHECK(r.send(poll(2, 0x30))[1].data == 0x45);
    r.req = 0;
    CHECK(r.send(poll(2, 0x10))[1].data == 0x45);

    // Messages for other addresses get no response.
    CHECK(r.send(poll(3)).empty());
}

TEST_CASE("twinax engine: byte 2 goes out until a response carrying it is acknowledged") {
    Rig r;
    r.desc(0, 0x0A, 0x06);
    r.desc(0, 0x0C, 0x00);
    r.desc(0, 0x0D, 0x45);
    const auto byte2 = [&](uint8_t cmd = 0x30) {
        r.req = 0;
        return r.send(poll(2, cmd))[1].data;
    };

    SUBCASE("ACK confirms the previous response, not the one it asks for") {
        r.eng->write_control(0, 0x10);
        CHECK(byte2() == 0x45);   // its ACK is for an earlier response
        CHECK(byte2() == 0x00);   // this ACK confirms the response that carried it
        CHECK(byte2() == 0x00);
    }
    SUBCASE("a response the controller threw away is not acknowledged") {
        r.eng->write_control(0, 0x10);
        CHECK(byte2() == 0x45);       // lost: line parity error, exception
        CHECK(byte2(0x10) == 0x45);   // no ACK: the key goes out again
        CHECK(byte2(0x50) == 0x45);   // reset-LPE poll without ACK, the same
        CHECK(byte2() == 0x00);
    }
    SUBCASE("a response answered busy carries it too") {
        r.eng->write_control(0, 0x10);
        r.req = 0x02;   // an event the firmware has not taken: busy
        TwinaxMessage resp = r.send(poll(2));
        CHECK((resp[0].data & 0x80) != 0);
        CHECK(resp[1].data == 0x45);
        r.req = 0x02;
        resp = r.send(poll(2));   // its ACK confirms the busy response
        CHECK((resp[0].data & 0x80) != 0);
        CHECK(resp[1].data == 0x00);
        CHECK(byte2() == 0x00);
    }
    SUBCASE("a byte the firmware never posts reads as the register holds it") {
        r.desc(0, 0x0D, 0x81);   // no control bit 4
        for (int i = 0; i < 4; ++i) CHECK(byte2() == 0x81);
    }
    SUBCASE("a byte written without a post after an acknowledged one reads as held") {
        r.eng->write_control(0, 0x10);
        CHECK(byte2() == 0x45);
        CHECK(byte2() == 0x00);   // acknowledged
        r.desc(0, 0x0D, 0x81);    // no control bit 4
        for (int i = 0; i < 3; ++i) CHECK(byte2() == 0x81);
        r.desc(0, 0x0D, 0x45);    // the acknowledged value again, still unposted
        CHECK(byte2() == 0x45);
    }
    SUBCASE("a byte written after a post but before its first poll is the posted byte") {
        // The poll program loads the register when the poll arrives, so the
        // post sends what the register holds then.
        r.eng->write_control(0, 0x10);
        r.desc(0, 0x0D, 0x81);    // no control bit 4
        CHECK(byte2() == 0x81);
        CHECK(byte2() == 0x00);   // acknowledged like any posted byte
        CHECK(byte2() == 0x00);
    }
    SUBCASE("loop-back reads the register as it is") {
        r.eng->write_control(0, 0x10);
        r.eng->set_wrap(true);
        for (int i = 0; i < 3; ++i) {
            r.req = 0;
            r.eng->inject(poll(2), false);
            CHECK(r.eng->loopback_latch() == 0x45);
        }
    }
}

TEST_CASE("twinax engine: a new response level goes out on a poll with ACK only") {
    Rig r;
    r.desc(0, 0x0A, 0x06);
    r.desc(0, 0x0C, 0x00);
    const auto ask = [&](uint8_t cmd) {
        r.req = 0;
        const TwinaxMessage resp = r.send(poll(2, cmd));
        REQUIRE(resp.size() == 2);
        return std::make_pair(resp[0].data & 0x01, int(resp[1].data));
    };
    const auto idle = ask(0x30);
    r.desc(0, 0x0D, 0x45);
    r.eng->write_control(0, 0x10);
    // Without ACK: the former response, and no event that would tell the
    // firmware that its byte is out. Busy is not part of the level.
    CHECK(ask(0x10) == idle);
    CHECK((r.req & 0x01) == 0);
    r.req = 0x02;
    CHECK((r.send(poll(2, 0x10))[0].data & 0x80) != 0);
    CHECK(ask(0x10) == idle);
    const auto key = ask(0x30);
    CHECK((r.req & 0x01) != 0);
    CHECK(key.first != idle.first);
    CHECK(key.second == 0x45);
    CHECK(ask(0x10) == key);

    // The next byte, posted before the last one was acknowledged: that one
    // stays in place until the poll with ACK, which takes the new one.
    r.desc(0, 0x0D, 0x46);
    r.eng->write_control(0, 0x10);
    CHECK(ask(0x10) == key);
    const auto next = ask(0x30);
    CHECK(next.first != key.first);
    CHECK(next.second == 0x46);

    // Acknowledged, then a new post: still 00 at the old level without ACK.
    CHECK(ask(0x30) == std::make_pair(next.first, 0));
    r.desc(0, 0x0D, 0x47);
    r.eng->write_control(0, 0x10);
    CHECK(ask(0x10) == std::make_pair(next.first, 0));
    CHECK(ask(0x30) == std::make_pair(next.first ^ 1, 0x47));
}

TEST_CASE("twinax engine: a printer session (register 5 bit 0) on the second channel reads byte 2 as held") {
    // The 3477 in Display-Printer mode: the printer is on the second channel,
    // whose poll loads register 5 with 0B; a second display loads 0A
    // [observed].
    Rig r;
    r.desc(1, 0x0C, 0x00);
    r.desc(1, 0x0D, 0x10);   // print complete
    const auto byte2 = [&]() {
        r.req = 0;
        const TwinaxMessage resp = r.send(poll(5, 0x30));
        REQUIRE(resp.size() == 2);
        return resp[1].data;
    };
    SUBCASE("printer: 10 on every poll, ACK or not, as the firmware re-posts it") {
        r.desc(1, 0x0A, 0x0B);
        r.eng->write_control(1, 0x10);
        for (int i = 0; i < 3; ++i) CHECK(byte2() == 0x10);
        r.eng->write_control(1, 0x10);
        CHECK(byte2() == 0x10);
        CHECK(byte2() == 0x10);
    }
    SUBCASE("display: the ACK rule") {
        r.desc(1, 0x0A, 0x0A);
        r.eng->write_control(1, 0x10);
        CHECK(byte2() == 0x10);
        CHECK(byte2() == 0x00);
    }
}

TEST_CASE("twinax engine: the third channel (the printer's) reads byte 2 as held") {
    Rig r(3);
    // The third channel's poll program as the 3487 installs it
    // (kLinkLayout3486.third_programs, class 80 = program 2): byte 2 in
    // register 0A [observed].
    const uint8_t prog[] = {0x5A, 0x25, 0x5D, 0x2A, 0x5C, 0x26, 0x58, 0x24, 0xC0, 0x5F, 0x3B, 0x84};
    for (size_t i = 0; i < sizeof prog; ++i) r.bus.poke8(uint32_t(0x200 + 32 * 2 + i), prog[i]);
    r.eng->set_station_address(2, 6);
    r.eng->set_channel_enabled(2, true);
    r.desc(2, 0x0A, 0x43);
    r.desc(2, 0x0C, 0x00);
    r.desc(2, 0x0D, 0x10);   // print complete
    const auto poll_byte2 = [&](uint8_t cmd = 0x30) {
        r.req = 0;
        const TwinaxMessage resp = r.send(poll(6, cmd));
        REQUIRE(resp.size() == 2);
        return std::make_pair(resp[0].data & 0x01, resp[1].data);
    };
    // Posted, then re-posted unchanged, as the 3487 firmware does: every
    // poll reads 10, ACK or not; each post flips the level.
    r.eng->write_control(2, 0x10);
    const auto first = poll_byte2();
    CHECK(first.second == 0x10);
    CHECK(poll_byte2().second == 0x10);
    CHECK(poll_byte2().second == 0x10);
    r.eng->write_control(2, 0x10);
    const auto again = poll_byte2();
    CHECK(again.second == 0x10);
    CHECK(again.first != first.first);
    CHECK(poll_byte2().second == 0x10);
    // Printing: 00, then print complete again.
    r.desc(2, 0x0D, 0x00);
    r.eng->write_control(2, 0x10);
    CHECK(poll_byte2().second == 0x00);
    r.desc(2, 0x0D, 0x10);
    r.eng->write_control(2, 0x10);
    CHECK(poll_byte2().second == 0x10);
    CHECK(poll_byte2().second == 0x10);
}

TEST_CASE("twinax engine: activate write and read move data by DMA") {
    Rig r;
    // Write Activate into 0x3000, room for 4 bytes.
    r.desc16(0, 0, 0x3000);
    r.desc16(0, 2, 4);
    r.desc(0, 4, 1);
    CHECK(r.send({{0x01, 2}, {0xC1, 2}, {0xC2, 2}, {0xC3, 7}}).empty());
    CHECK(r.bus.peek8(0x3000) == 0xC1);
    CHECK(r.bus.peek8(0x3002) == 0xC3);
    CHECK(r.desc16(0, 0) == 0x3003);   // address after the last byte
    CHECK(r.desc16(0, 2) == 4);        // the program writes back only the address
    CHECK(r.desc(0, 4) == 0);          // disarmed
    CHECK((r.req & 0x04) != 0);        // activate done
    CHECK((r.req & 0x08) != 0);        // end of message
    CHECK((r.req & 0x12) == 0);        // no overrun, nothing queued
    CHECK(r.eng->busy(0));
    CHECK(r.eng->read_control(0) == 0x80);
    r.eng->write_control(0, 0x80);
    CHECK_FALSE(r.eng->busy(0));
    r.req = 0;

    // Read Activate: three bytes out, the last one addressed 7.
    r.bus.poke8(0x3100, 0xC2);
    r.bus.poke8(0x3101, 0x24);
    r.bus.poke8(0x3102, 0x50);
    r.desc16(0, 0, 0x3100);
    r.desc16(0, 2, 3);
    r.desc(0, 4, 2);
    TwinaxMessage resp = r.send({{0x00, 2}});
    REQUIRE(resp.size() == 3);
    CHECK(resp[0].data == 0xC2);
    CHECK(resp[0].address == 2);
    CHECK(resp[2].data == 0x50);
    CHECK(resp[2].address == 7);
    CHECK(r.desc16(0, 0) == 0x3103);
    CHECK((r.req & 0x04) != 0);
    // Sending leaves the station ready: the firmware does not drop busy after a read.
    CHECK_FALSE(r.eng->busy(0));

    // An activate with nothing armed is invalid.
    r.req = 0;
    CHECK(r.send({{0x01, 2}, {0x11, 7}}).empty());
    CHECK((r.req & 0x20) != 0);
    CHECK(r.bus.peek8(0x3103) == 0);
}

namespace {

// An Activate Write message: the command, then `n` data bytes, the last
// frame addressed 7 (a lone command frame keeps the station address).
TwinaxMessage activate_write(uint8_t addr, size_t n, uint8_t first = 0x40) {
    TwinaxMessage m{TwinaxFrame{0x01, addr}};
    for (size_t i = 0; i < n; ++i) m.push_back(TwinaxFrame{uint8_t(first + i), addr});
    if (n) m.back().address = 7;
    return m;
}

void arm_write(Rig& r, uint16_t addr, uint16_t count) {
    r.desc16(0, 0, addr);
    r.desc16(0, 2, count);
    r.desc(0, 4, 1);
}

// What the 3477 firmware does with the requests that follow an Activate
// Write: activate done first, then end of message, which resets its queue
// and drops busy.
void firmware_after_write(Rig& r) {
    REQUIRE((r.req & 0x04) != 0);
    r.req = uint16_t(r.req & ~0x04);
    REQUIRE((r.req & 0x08) != 0);
    r.req = uint16_t(r.req & ~0x08);
    r.eng->write_control(0, 0x80);
}

} // namespace

TEST_CASE("twinax engine: large and odd-sized Activate Writes") {
    for (size_t n : {size_t(0), size_t(1), size_t(2), size_t(15), size_t(255), size_t(256), size_t(257),
                     size_t(1919), size_t(3564)}) {
        CAPTURE(n);
        Rig r;
        const uint16_t base = 0x4011;   // odd address: no alignment
        arm_write(r, base, uint16_t(n));
        CHECK(r.send(activate_write(2, n)).empty());
        for (size_t i = 0; i < n; ++i) REQUIRE(r.bus.peek8(uint32_t(base + i)) == uint8_t(0x40 + i));
        CHECK(r.bus.peek8(uint32_t(base + n)) == 0);   // nothing past the data
        CHECK(r.desc16(0, 0) == uint16_t(base + n));
        CHECK((r.req & 0xFF) == 0x0C);   // activate done + end of message, nothing else
        CHECK(r.eng->busy(0));
        firmware_after_write(r);
        CHECK_FALSE(r.eng->busy(0));
    }
}

TEST_CASE("twinax engine: an Activate Write shorter or longer than the armed count") {
    Rig r;
    // Fewer bytes than armed (Write Data arms the rest of the screen).
    arm_write(r, 0x5000, 3564);
    r.send(activate_write(2, 100));
    CHECK(r.desc16(0, 0) == 0x5064);
    CHECK((r.req & 0xFF) == 0x0C);
    firmware_after_write(r);

    // More bytes than armed: the count is stored, the rest overruns, and the
    // end of the message is still reported.
    arm_write(r, 0x6000, 10);
    r.send(activate_write(2, 12, 0x80));
    CHECK(r.bus.peek8(0x6009) == 0x89);
    CHECK(r.bus.peek8(0x600A) == 0x00);
    CHECK(r.desc16(0, 0) == 0x600A);
    CHECK((r.req & 0xFF) == 0x1C);
}

TEST_CASE("twinax engine: back-to-back Activate Writes, each followed by polls") {
    Rig r;
    r.desc(0, 0x0C, 0x00);
    r.desc(0, 0x0A, 0x06);
    uint16_t at = 0x2000;
    for (int round = 0; round < 3; ++round) {
        CAPTURE(round);
        arm_write(r, at, 600);
        r.send(activate_write(2, 600, uint8_t(round * 3)));
        CHECK(r.desc16(0, 0) == uint16_t(at + 600));
        // Polled at once, before the firmware has seen the requests: busy.
        TwinaxMessage p = r.send(poll(2));
        REQUIRE(p.size() == 2);
        CHECK((p[0].data & 0x80) != 0);
        r.req = uint16_t(r.req & ~0x01);
        firmware_after_write(r);
        p = r.send(poll(2));
        CHECK((p[0].data & 0x80) == 0);
        r.req = uint16_t(r.req & ~0x01);
        at = uint16_t(at + 600);
    }
    CHECK(r.bus.peek8(0x2000) == 0x00);
    CHECK(r.bus.peek8(0x2000 + 600) == 0x03);
    CHECK(r.bus.peek8(0x2000 + 1200 + 599) == uint8_t((6 + 599) & 0xFF));

    // A second Activate Write without a new Write Data is invalid: nothing
    // is stored and no end of message is reported.
    arm_write(r, 0x3000, 4);
    r.send(activate_write(2, 4));
    firmware_after_write(r);
    r.send(activate_write(2, 4, 0x90));
    CHECK((r.req & 0xFF) == 0x20);
    CHECK(r.bus.peek8(0x3000) == 0x40);
}

TEST_CASE("twinax engine: a late command waits while the firmware ends an Activate Write") {
    struct Host : ScriptTwinaxHost {
        bool untimed_line = true;
        bool untimed() const override { return untimed_line; }
    };
    Rig r;
    Host host;
    r.eng->set_host([&host]() -> TwinaxHost* { return &host; });
    r.desc(0, 0x0C, 0x00);
    r.desc16(0, 6, 0x1F10);
    r.desc(0, 5, 0x10);
    const auto run_ms = [&](unsigned ms) {
        for (uint64_t t = 0; t < ms * (kClock / 1000); t += 80) r.eng->tick(80);
    };
    const auto queued = [&]() { return (r.req & 0x02) != 0; };
    arm_write(r, 0x2000, 4);
    host.queue(activate_write(2, 4));
    run_ms(2);
    REQUIRE((r.req & 0x04) != 0);

    SUBCASE("at once, \"activate done\" still to be served: taken") {
        host.queue({{0x12, 2}});
        run_ms(2);
        CHECK(queued());
    }
    SUBCASE("later: after busy is dropped and the queue program is back") {
        r.req = 0;
        host.queue({{0x12, 2}});
        run_ms(5);
        CHECK_FALSE(queued());
        r.bus.poke8(0x80, 0x84);   // the firmware's queue reset
        r.eng->write_control(0, 0x80);
        run_ms(5);
        CHECK_FALSE(queued());
        r.bus.poke8(0x80, 0x55);
        run_ms(1);
        CHECK(queued());
        CHECK(r.bus.peek8(0x1F10) == 0x12);
    }
    SUBCASE("not for ever") {
        r.req = 0;
        host.queue({{0x12, 2}});
        run_ms(25);
        CHECK(queued());
    }
    SUBCASE("polls and the other station do not wait") {
        r.req = 0;
        host.queue(poll(2));
        run_ms(2);
        CHECK(host.take_received().size() == 1);
        r.desc16(1, 6, 0x3910);
        r.desc(1, 5, 0x10);
        host.queue({{0x12, 5}});
        run_ms(2);
        CHECK((r.req & 0x0200) != 0);
    }
    SUBCASE("a host with the cable's timing: no wait") {
        host.untimed_line = false;
        r.req = 0;
        host.queue({{0x12, 2}});
        run_ms(2);
        CHECK(queued());
    }
    r.eng->set_host(nullptr);
}

TEST_CASE("twinax engine: other commands are queued for the firmware") {
    Rig r;
    r.desc16(0, 6, 0x1F10);
    r.desc(0, 5, 0x10);
    CHECK(r.send({{0x13, 2}, {0x00, 7}}).empty());   // Set Mode, 2 bytes
    CHECK(r.bus.peek8(0x1F10) == 0x13);
    CHECK(r.bus.peek8(0x1F11) == 0x00);
    CHECK(r.desc16(0, 6) == 0x1F12);
    CHECK(r.desc(0, 5) == 0x0E);
    CHECK((r.req & 0x0A) == 0x0A);   // queued + end of message
    // Busy until the firmware has dealt with the queue.
    TwinaxMessage resp = r.send(poll(2));
    REQUIRE(resp.size() == 1);
    CHECK((resp[0].data & 0x80) != 0);
    r.req = 0;
    r.eng->write_control(0, 0x80);
    resp = r.send(poll(2));
    CHECK((resp[0].data & 0x80) == 0);

    // Overrun: more frames than room.
    r.req = 0;
    r.desc(0, 5, 2);
    r.send({{0x11, 2}, {0x03, 2}, {0xC1, 2}, {0xC2, 7}});
    CHECK((r.req & 0x10) != 0);
    CHECK(r.desc(0, 5) == 0);
}

TEST_CASE("twinax engine: the two channels are independent") {
    Rig r;
    r.desc16(0, 6, 0x1F10);
    r.desc(0, 5, 0x10);
    r.desc16(1, 6, 0x3910);
    r.desc(1, 5, 0x10);
    r.send({{0x12, 5}});   // Clear to channel B
    CHECK(r.bus.peek8(0x3910) == 0x12);
    CHECK(r.desc16(1, 6) == 0x3911);
    CHECK(r.desc16(0, 6) == 0x1F10);
    CHECK((r.req & 0x00FF) == 0);
    CHECK((r.req & 0x0200) != 0);
    CHECK(r.eng->busy(1));
    CHECK_FALSE(r.eng->busy(0));

    // Each channel answers with its own byte 2 register.
    r.req = 0;
    r.desc(0, 0x0A, 0x06);
    r.desc(1, 0x0A, 0x0A);
    r.desc(0, 0x0D, 0x11);
    r.desc(1, 0x0D, 0x22);
    r.eng->write_control(0, 0x10);
    r.eng->write_control(1, 0x10);
    CHECK(r.send(poll(2))[1].data == 0x11);
    CHECK(r.send(poll(5))[1].data == 0x22);

    // A disabled channel does not answer.
    r.eng->set_channel_enabled(1, false);
    CHECK(r.send(poll(5)).empty());

    // The channel count is a parameter.
    Rig four(4);
    CHECK(four.eng->channels() == 4);
}

TEST_CASE("twinax engine: response level and busy from pending events; bit 5 stays clear on the line") {
    Rig r;
    r.desc(0, 0x0C, 0x00);
    const uint8_t a = r.send(poll(2))[0].data;
    // The previous response's event is still pending: busy.
    const uint8_t b = r.send(poll(2))[0].data;
    CHECK(((a | b) & 0x20) == 0);
    CHECK((a & 0x80) == 0);
    CHECK((b & 0x80) != 0);
    r.req = 0;
    // A new keyboard byte flips the response level on the next poll.
    r.eng->write_control(0, 0x10);
    const uint8_t c = r.send(poll(2))[0].data;
    CHECK(((b ^ c) & 0x01) != 0);
    CHECK((c & 0x20) == 0);
    r.req = 0;
    const uint8_t d = r.send(poll(2))[0].data;
    CHECK(((c ^ d) & 0x01) == 0);
}

TEST_CASE("twinax engine: poll status bit 5 alternates in loop-back") {
    // The firmware's loop-back self-test needs it to; on the line it stays
    // clear (docs/twinax-link.md).
    Rig r;
    r.desc(0, 0x0C, 0x00);
    r.eng->set_wrap(true);
    uint8_t seen[4];
    for (uint8_t& s : seen) {
        r.req = 0;
        r.eng->inject(poll(2), false);
        s = r.eng->loopback_latch();
    }
    CHECK(((seen[0] ^ seen[1]) & 0x20) != 0);
    CHECK(((seen[1] ^ seen[2]) & 0x20) != 0);
    CHECK(((seen[2] ^ seen[3]) & 0x20) != 0);
}

TEST_CASE("twinax engine: host line timing follows the CPU clock") {
    Rig r;
    ScriptTwinaxHost host;
    r.eng->set_host([&host]() -> TwinaxHost* { return &host; });
    host.queue(poll(2));
    host.queue(poll(6));
    // A poll takes its transmit time, the turnaround and the response time.
    const uint64_t need = r.eng->message_cycles(1) * 2 + r.eng->turnaround_cycles();
    uint64_t t = 0;
    while (t < need - 8) {
        r.eng->tick(8);
        t += 8;
    }
    CHECK(host.take_received().empty());
    for (int i = 0; i < 400; ++i) r.eng->tick(8);
    CHECK(host.take_received().size() == 1);
    for (int i = 0; i < 2000; ++i) r.eng->tick(8);
    CHECK(host.describe().find("1 without response") != std::string::npos);
    // A held receiver: the controller still transmits on the cable, but
    // the terminal does not answer.
    r.eng->set_running(false);
    host.queue(poll(2));
    for (int i = 0; i < 2000; ++i) r.eng->tick(8);
    CHECK(host.take_received().empty());
    CHECK(host.describe().find("2 without response") != std::string::npos);
}

TEST_CASE("twinax engine: the controller's clock runs while the terminal's receiver is held") {
    // A controller that only starts polling once it has been advanced must
    // not depend on the terminal arming its receiver (e.g. firmware halted
    // in a self-test): it keeps polling and sees no response.
    struct ClockHost : ScriptTwinaxHost {
        uint64_t last_ns = 0;
        void advance(uint64_t ns) override { last_ns = ns; }
    };
    Rig r;
    ClockHost host;
    r.eng->set_running(false);
    r.eng->set_host([&host]() -> TwinaxHost* { return &host; });
    for (int i = 0; i < 20000; ++i) r.eng->tick(8);
    CHECK(host.last_ns > 0);
    host.queue(poll(2));
    for (int i = 0; i < 4000; ++i) r.eng->tick(8);
    CHECK(host.take_received().empty());
    CHECK(host.describe().find("1 without response") != std::string::npos);
}

TEST_CASE("twinax engine: the controller's clock keeps running across a terminal reset") {
    // Terminal > Reboot resets the machine with the controller on the line:
    // the controller's time must not go back to 0 (its timers would stop
    // until the terminal's uptime caught up, and it would never see the
    // terminal go away and come back).
    struct ClockHost : ScriptTwinaxHost {
        uint64_t last_ns = 0;
        bool went_back = false;
        void advance(uint64_t ns) override {
            if (ns < last_ns) went_back = true;
            last_ns = ns;
        }
    };
    Rig r;
    ClockHost host;
    r.eng->set_host([&host]() -> TwinaxHost* { return &host; });
    for (int i = 0; i < 20000; ++i) r.eng->tick(8);
    const uint64_t before = host.last_ns;
    REQUIRE(before > 0);
    r.eng->reset();
    for (int i = 0; i < 20000; ++i) r.eng->tick(8);
    CHECK_FALSE(host.went_back);
    CHECK(host.last_ns > before);
}

TEST_CASE("twinax engine: 3477 loopback test registers") {
    Rig r;
    TwinaxRegisters regs(*r.eng);
    regs.reset();
    r.eng->set_channel_enabled(1, false);
    // Station addresses A = 2, B = 5; channel A enabled, engine running.
    regs.twinax_write(0x08, 0x2A);
    CHECK(r.eng->station_address(0) == 2);
    CHECK(r.eng->station_address(1) == 5);
    regs.twinax_write(0x09, 0x7B);
    CHECK_FALSE(r.eng->running());
    CHECK(r.eng->channel_enabled(0));
    CHECK_FALSE(r.eng->channel_enabled(1));

    // A two-frame message from the frame generator is queued.
    r.desc16(0, 6, 0x3FFF);
    r.desc(0, 5, 0x80);
    regs.twinax_write(0x24, 0x02);
    regs.twinax_write(0x25, 0x06);
    regs.twinax_write(0x26, 0x14);
    regs.twinax_write(0x27, 0xEE);
    regs.twinax_write(0x28, 0xEE);
    regs.twinax_write(0x09, 0xFB);
    regs.twinax_write(0x15, 0x48);   // loopback, path select: transmit
    CHECK(r.eng->wrap());
    CHECK(r.desc(0, 5) == 0x7E);
    CHECK(r.desc16(0, 6) == 0x4001);
    CHECK(r.bus.peek8(0x4000) == 0xEE);

    // Poll: the response's status byte lands in the receive latch.
    r.req = 0;
    regs.twinax_write(0x00, 0x80);
    r.desc(0, 0x0A, 0x02);
    r.desc(0, 0x0C, 0x00);
    regs.twinax_write(0x25, 0x02);
    regs.twinax_write(0x26, 0x10);
    regs.twinax_write(0x15, 0x48);
    CHECK((regs.twinax_read(0x2B) & 0x80) == 0);
    regs.twinax_write(0x15, 0x48);
    CHECK((regs.twinax_read(0x2B) & 0x80) != 0);   // previous event pending

    // Forced parity error: no response, LPE latched, then shown and reset.
    regs.twinax_write(0x15, 0x58);
    CHECK(r.eng->line_parity_error(0));
    CHECK((r.req & 0x40) != 0);
    regs.twinax_write(0x15, 0x48);
    CHECK((regs.twinax_read(0x2B) & 0x40) != 0);
    regs.twinax_write(0x26, 0x50);
    regs.twinax_write(0x15, 0x48);
    CHECK((regs.twinax_read(0x2B) & 0x40) == 0);

    // Transmit DMA loops a RAM buffer back; the latch keeps the last byte.
    for (unsigned i = 0; i < 8; ++i) r.bus.poke8(0x3FFC + i, uint8_t(0x61 + i));
    r.bus.poke8(0x60 + 0x01, 0x00);   // 0x61 & 1F = 01: make it a queued command
    r.desc16(0, 6, 0x2000);
    r.desc(0, 5, 0x10);
    regs.twinax_write(0x20, 0xFC);
    regs.twinax_write(0x21, 0x3F);
    regs.twinax_write(0x22, 0x08);
    regs.twinax_write(0x23, 0x00);
    regs.twinax_write(0x25, 0x20);
    regs.twinax_write(0x15, 0xC8);
    CHECK(regs.twinax_read(0x2B) == 0x68);
    CHECK(r.desc16(0, 6) == 0x2008);

    // Normal operation: no loopback, the frame generator is quiet.
    regs.twinax_write(0x15, 0x0C);
    CHECK_FALSE(r.eng->wrap());
    r.desc16(0, 6, 0x2100);
    regs.twinax_write(0x15, 0x0C);
    CHECK(r.desc16(0, 6) == 0x2100);
}

TEST_CASE("twinax engine: the third channel answers with two frames for bit 6") {
    Rig r(3);
    // The third channel's poll program as the 3487 installs it
    // (kLinkLayout3486.third_programs, class 80 = program 2): byte 2 in
    // register 0A [observed]; its descriptor follows the first two.
    const uint8_t prog[] = {0x5A, 0x25, 0x5D, 0x2A, 0x5C, 0x26, 0x58, 0x24, 0xC0, 0x5F, 0x3B, 0x84};
    for (size_t i = 0; i < sizeof prog; ++i) r.bus.poke8(uint32_t(0x200 + 32 * 2 + i), prog[i]);
    r.eng->set_station_address(2, 1);
    r.eng->set_channel_enabled(2, true);
    r.desc(2, 0x0C, 0x00);
    r.desc(2, 0x0D, 0x10);   // a printer's status: print complete
    // 03: one frame, as before Set Mode.
    r.desc(2, 0x0A, 0x03);
    CHECK(r.send(poll(1)).size() == 1);
    // 43, a 3487's printer on line [observed]: two frames.
    r.desc(2, 0x0A, 0x43);
    const TwinaxMessage resp = r.send(poll(1));
    REQUIRE(resp.size() == 2);
    CHECK(resp[0].address == 1);
    CHECK(resp[1].data == 0x10);
}

TEST_CASE("twinax engine: bit 6 is not a two-frame bit on a two-channel board") {
    Rig r;
    r.desc(0, 0x0C, 0x00);
    r.desc(0, 0x0A, 0x42);
    CHECK(r.send(poll(2)).size() == 1);
}
