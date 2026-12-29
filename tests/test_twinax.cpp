// SPDX-License-Identifier: GPL-3.0-or-later
#include "config/config.hpp"
#include "host/remote/remote_host.hpp"
#include "host/twinax/twinax_link.hpp"
#include "host/twinax/twx1.hpp"
#include "telnet/socket.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <thread>

#include <doctest/doctest.h>

using namespace em34xx;

TEST_CASE("twinax frame encoding round-trips") {
    for (unsigned addr = 0; addr < 8; ++addr) {
        for (unsigned d = 0; d < 256; ++d) {
            TwinaxFrame f{uint8_t(d), uint8_t(addr)};
            const uint16_t w = f.encode();
            CHECK((w & 0x8000) != 0);          // sync bit
            CHECK((w & 0x0007) == 0);          // fill
            unsigned ones = 0;
            for (uint16_t x = w; x; x &= uint16_t(x - 1)) ++ones;
            CHECK(ones % 2 == 0);              // even parity
            TwinaxFrame g;
            bool parity_ok = false;
            REQUIRE(TwinaxFrame::decode(w, g, parity_ok));
            CHECK(parity_ok);
            CHECK(g.data == f.data);
            CHECK(g.address == f.address);
        }
    }
}

TEST_CASE("data byte is sent least significant bit first") {
    TwinaxFrame f{0x01, 0};
    CHECK((f.encode() & 0x4000) != 0);   // data bit 0 follows the sync bit
    TwinaxFrame g{0x80, 0};
    CHECK((g.encode() & 0x0080) != 0);   // data bit 7 is the last data cell
}

TEST_CASE("station address is sent least significant bit first") {
    // IBM 5250 Product Attachment Information: the address follows the data
    // in the same LSB-first order, so address bit 0 is frame bit 6.
    CHECK((TwinaxFrame{0x00, 1}.encode() & 0x0070) == 0x0040);
    CHECK((TwinaxFrame{0x00, 4}.encode() & 0x0070) == 0x0010);
    CHECK((TwinaxFrame{0x00, 6}.encode() & 0x0070) == 0x0030);
}

TEST_CASE("parity errors and missing sync are reported") {
    TwinaxFrame f{0x5A, 3};
    TwinaxFrame g;
    bool parity_ok = true;
    REQUIRE(TwinaxFrame::decode(uint16_t(f.encode() ^ 0x0008), g, parity_ok));
    CHECK_FALSE(parity_ok);
    CHECK_FALSE(TwinaxFrame::decode(0x0000, g, parity_ok));
}

TEST_CASE("script host queues and records") {
    ScriptTwinaxHost h;
    TwinaxMessage out;
    CHECK_FALSE(h.to_station(out));
    h.queue({{0x01, 0}, {0x00, 7}});
    REQUIRE(h.to_station(out));
    CHECK(out.size() == 2);
    CHECK(out[1].end_of_message());
    h.from_station({{0x42, 0}});
    auto rx = h.take_received();
    REQUIRE(rx.size() == 1);
    CHECK(rx[0][0].data == 0x42);
    CHECK(format_twinax_message(rx[0]) == "42/0");
}

TEST_CASE("message station and host events") {
    CHECK(twinax_message_station({{0x10, 3}}) == 3);
    CHECK(twinax_message_station({{0x13, 1}, {0x00, 7}}) == 1);
    CHECK(twinax_message_station({}) == 7);
    ScriptTwinaxHost h;
    h.advance(1000);
    h.no_response();
    CHECK(h.describe().find("1 without response") != std::string::npos);
}

TEST_CASE("station list from the command line") {
    const char* argv[] = {"em34xx", "--station", "0:display", "--station", "1:printer:PRT01", "--station", "3"};
    AppConfig cfg;
    std::string err;
    REQUIRE(parse_command_line(7, const_cast<char**>(argv), cfg, err));
    const auto st = cfg.twinax.effective_stations();
    REQUIRE(st.size() == 3);
    CHECK(st[0].address == 0);
    CHECK(st[0].type == StationType::Display);
    CHECK(st[1].address == 1);
    CHECK(st[1].type == StationType::Printer);
    CHECK(st[1].device_name == "PRT01");
    CHECK(st[2].type == StationType::Display);
    CHECK(cfg.twinax.validate(4).empty());
    CHECK_FALSE(cfg.twinax.validate(2).empty());   // a 3477 has two sessions
    CHECK(cfg.twinax.validate(4, 1).empty());
    CHECK(cfg.twinax.validate(4, 0).find("no printer") != std::string::npos);   // a 3486

    // A 3477: display + printer on its two sessions.
    TwinaxConfig dp;
    dp.stations = {StationConfig{0, StationType::Display, "", ""}, StationConfig{1, StationType::Printer, "PRT01", ""}};
    CHECK(dp.validate(2, 1).empty());
    dp.stations[0].type = StationType::Printer;
    CHECK(dp.validate(2, 1).find("at most 1") != std::string::npos);

    const char* bad[] = {"em34xx", "--station", "7:display"};
    AppConfig b;
    CHECK_FALSE(parse_command_line(3, const_cast<char**>(bad), b, err));
    const char* badtype[] = {"em34xx", "--station", "2:plotter"};
    CHECK_FALSE(parse_command_line(3, const_cast<char**>(badtype), b, err));
}

TEST_CASE("legacy station address and duplicate addresses") {
    const char* argv[] = {"em34xx", "--station-address", "5"};
    AppConfig cfg;
    std::string err;
    REQUIRE(parse_command_line(3, const_cast<char**>(argv), cfg, err));
    const auto st = cfg.twinax.effective_stations();
    REQUIRE(st.size() == 1);
    CHECK(st[0].address == 5);
    CHECK(st[0].type == StationType::Display);
    CHECK(cfg.twinax.validate(1).empty());

    TwinaxConfig dup;
    dup.stations = {StationConfig{1, StationType::Display, "", ""}, StationConfig{1, StationType::Printer, "", ""}};
    CHECK(dup.validate(4).find("twice") != std::string::npos);
}

TEST_CASE("station list from TOML") {
    const auto path = std::filesystem::temp_directory_path() / "em34xx_test_stations.toml";
    {
        std::ofstream f(path);
        f << "[twinax]\nhost = \"script\"\n"
             "[[twinax.station]]\naddress = 0\ntype = \"display\"\ntn5250_device_name = \"DSP01\"\n"
             "[[twinax.station]]\naddress = 4\ntype = \"printer\"\nprofile = \"IBM-3812-1\"\n";
    }
    AppConfig cfg;
    std::string err;
    REQUIRE(load_config_file(path.string(), cfg, err));
    REQUIRE(cfg.twinax.stations.size() == 2);
    CHECK(cfg.twinax.stations[0].device_name == "DSP01");
    CHECK(cfg.twinax.stations[1].address == 4);
    CHECK(cfg.twinax.stations[1].type == StationType::Printer);
    CHECK(cfg.twinax.stations[1].profile == "IBM-3812-1");

    // Round trip through --dump-config, and the command line replaces the list.
    const std::string toml = config_to_toml(cfg);
    CHECK(toml.find("[[twinax.station]]") != std::string::npos);
    const std::string arg = "--config=" + path.string();
    const char* argv[] = {"em34xx", arg.c_str(), "--station", "2"};
    AppConfig c2;
    REQUIRE(parse_command_line(4, const_cast<char**>(argv), c2, err));
    REQUIRE(c2.twinax.stations.size() == 1);
    CHECK(c2.twinax.stations[0].address == 2);
    std::remove(path.string().c_str());
}

TEST_CASE("--twinax-remote and twinax.remote") {
    const char* argv[] = {"em34xx", "--attachment", "twx1", "--twinax-remote", "ctl.example:9720"};
    AppConfig cfg;
    std::string err;
    REQUIRE(parse_command_line(5, const_cast<char**>(argv), cfg, err));
    CHECK(cfg.attachment == "twx1");
    CHECK(cfg.twinax.remote_host == "ctl.example");
    CHECK(cfg.twinax.remote_port == 9720);
    const std::string dumped = config_to_toml(cfg);
    CHECK(dumped.find("ctl.example:9720") != std::string::npos);
    CHECK(dumped.find("attachment = 'twx1'") != std::string::npos);

    for (const char* bad : {"ctl.example", ":9720", "ctl.example:0", "ctl.example:65536", "ctl.example:x", "::1:9720",
                            "[::1:9720", "[]:9720"}) {
        const char* b[] = {"em34xx", "--twinax-remote", bad};
        AppConfig c;
        CHECK_FALSE(parse_command_line(3, const_cast<char**>(b), c, err));
    }

    // An IPv6 address in brackets: the address alone, and brackets again in
    // a dumped configuration.
    const auto path = std::filesystem::temp_directory_path() / "em34xx_test_remote.toml";
    {
        std::ofstream f(path);
        f << "attachment = \"twx1\"\n[twinax]\nremote = \"[::1]:9720\"\n";
    }
    AppConfig file;
    REQUIRE(load_config_file(path.string(), file, err));
    CHECK(file.attachment == "twx1");
    CHECK(file.twinax.remote_host == "::1");
    CHECK(file.twinax.remote_port == 9720);
    CHECK(config_to_toml(file).find("[::1]:9720") != std::string::npos);
    std::remove(path.string().c_str());

    CHECK(make_remote_twinax_host("", 0, err) == nullptr);
}

namespace {

// A TWX1 controller for the tests: listens on a free loopback port.
struct TestController {
    telnet::TcpSocket listener;
    telnet::TcpSocket ctl;
    uint16_t port = 0;
    TestController() {
        std::string err;
        for (uint16_t p = 47391; p < 47431 && !port; ++p)
            if (listener.listen(p, true, err)) port = p;
        REQUIRE(port != 0);
    }
    void recv_exact(uint8_t* buf, size_t n) {
        size_t got = 0;
        for (int tries = 0; got < n && tries < 200; ++tries) {
            const int r = ctl.recv(buf + got, n - got, 10);
            REQUIRE(r >= 0);
            got += size_t(r);
        }
        REQUIRE(got == n);
    }
};

bool wait_message(TwinaxHost& host, TwinaxMessage& msg) {
    for (int tries = 0; tries < 400; ++tries) {
        if (host.to_station(msg)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

} // namespace

TEST_CASE("remote twinax host speaks TWX1") {
    TestController c;
    std::string err;
    auto host = make_remote_twinax_host("127.0.0.1", c.port, err);
    REQUIRE(host);
    CHECK(host->bridges_sessions());   // the front end can disconnect it

    TwinaxMessage msg;
    CHECK_FALSE(host->to_station(msg));   // nothing to send yet
    c.ctl = c.listener.accept(2000);
    REQUIRE(c.ctl.valid());
    uint8_t greeting[5];
    c.recv_exact(greeting, 5);
    CHECK(std::memcmp(greeting, "TWX1\n", 5) == 0);

    // A poll to station 0 with ACK, in one 'M' record after the greeting.
    const uint8_t out[] = {'T', 'W', 'X', '1', '\n', 'M', 0, 1, 0, 0x30};
    REQUIRE(c.ctl.send_all(out, sizeof out));
    REQUIRE(wait_message(*host, msg));
    REQUIRE(msg.size() == 1);
    CHECK(msg[0].address == 0);
    CHECK(msg[0].data == 0x30);
    CHECK(host->session_status().at(0).connected);

    // Strictly alternating: a second message waits for the answer.
    const uint8_t early[] = {'M', 0, 1, 1, 0x10};
    REQUIRE(c.ctl.send_all(early, sizeof early));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_FALSE(host->to_station(msg));

    host->from_station({TwinaxFrame{0x00, 0}, TwinaxFrame{0x00, 7}});
    uint8_t rec[7];
    c.recv_exact(rec, 7);
    const uint8_t want[] = {'R', 0, 2, 0, 0x00, 7, 0x00};
    CHECK(std::memcmp(rec, want, 7) == 0);

    // Now the poll to station 1; no answer: an empty 'R'.
    REQUIRE(wait_message(*host, msg));
    CHECK(msg[0].address == 1);
    host->no_response();
    c.recv_exact(rec, 3);
    const uint8_t empty[] = {'R', 0, 0};
    CHECK(std::memcmp(rec, empty, 3) == 0);
    CHECK(host->describe().find("2 message(s), 1 response(s)") != std::string::npos);

    // The controller goes away: the host says so and does not hang.
    c.ctl.close();
    bool down = false;
    for (int tries = 0; tries < 200 && !down; ++tries) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        down = !host->session_status().at(0).connected;
    }
    CHECK(down);
}

TEST_CASE("remote twinax host: the terminal waits for the message after a write, and after the poll that follows it") {
    TestController c;
    std::string err;
    auto host = make_remote_twinax_host("127.0.0.1", c.port, err);
    REQUIRE(host);
    c.ctl = c.listener.accept(2000);
    REQUIRE(c.ctl.valid());
    REQUIRE(c.ctl.send_all("TWX1\n", 5));
    // One message, answered; then how long the terminal stands still with
    // nothing coming, in milliseconds.
    const auto stall = [&](std::initializer_list<uint8_t> record) {
        const std::vector<uint8_t> out(record);
        REQUIRE(c.ctl.send_all(out.data(), out.size()));
        TwinaxMessage msg;
        REQUIRE(wait_message(*host, msg));
        host->no_response();
        const auto t = std::chrono::steady_clock::now();
        CHECK_FALSE(host->to_station(msg));
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
    };
    const auto poll = [&] { return stall({'M', 0, 1, 0, 0x10}); };
    // The long wait is 20 ms and never ends early with nothing coming; a
    // busy PC can stretch any wait, so the shorter ones are the best of many.
    const auto shortest = [](const auto& once) {
        double best = 1000;
        for (int i = 0; i < 30 && best >= 19; ++i) best = std::min(best, once());
        return best;
    };
    CHECK(stall({'M', 0, 2, 0, 0x01, 7, 0x40}) >= 19);   // Activate Write
    CHECK(poll() >= 19);
    CHECK(shortest(poll) < 19);
    // A queue load: briefly, since the terminal needs the time to execute it.
    const double load = shortest([&] { return stall({'M', 0, 1, 0, 0x62}); });
    CHECK(load >= 2);
    CHECK(load < 19);
}

TEST_CASE("remote twinax host: a reset in the middle of a message answers it") {
    TestController c;
    std::string err;
    auto host = make_remote_twinax_host("127.0.0.1", c.port, err);
    REQUIRE(host);
    c.ctl = c.listener.accept(2000);
    REQUIRE(c.ctl.valid());
    uint8_t rec[5];
    c.recv_exact(rec, 5);
    const uint8_t out[] = {'T', 'W', 'X', '1', '\n', 'M', 0, 1, 0, 0x10};
    REQUIRE(c.ctl.send_all(out, sizeof out));
    TwinaxMessage msg;
    REQUIRE(wait_message(*host, msg));

    // The link device reports no outcome for a message a reset interrupts.
    host->terminal_reset();
    const uint8_t empty[] = {'R', 0, 0};
    c.recv_exact(rec, 3);
    CHECK(std::memcmp(rec, empty, 3) == 0);

    // A reset with nothing outstanding sends nothing, and the link goes on:
    // the next R is the next message's.
    host->terminal_reset();
    REQUIRE(c.ctl.send_all(out + 5, sizeof out - 5));
    REQUIRE(wait_message(*host, msg));
    host->from_station({TwinaxFrame{0x55, 7}});
    c.recv_exact(rec, 5);
    const uint8_t answer[] = {'R', 0, 1, 7, 0x55};
    CHECK(std::memcmp(rec, answer, 5) == 0);
}

TEST_CASE("remote twinax host: an absent controller never holds up the terminal") {
    // A port nothing listens on, and a name that may take long to resolve:
    // the emulation thread's calls return at once either way.
    for (const char* where : {"127.0.0.1", "controller.invalid"}) {
        std::string err;
        auto host = make_remote_twinax_host(where, 47390, err);
        REQUIRE(host);
        TwinaxMessage msg;
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 1000; ++i) {
            CHECK_FALSE(host->to_station(msg));
            host->advance(uint64_t(i) * 1000000);
        }
        const auto took = std::chrono::steady_clock::now() - start;
        CHECK(took < std::chrono::milliseconds(100));
        CHECK_FALSE(host->session_status().at(0).connected);
    }
}

TEST_CASE("TWX1 codec") {
    std::vector<uint8_t> bytes(twx1::kGreeting, twx1::kGreeting + twx1::kGreetingLen);
    twx1::encode('M', {TwinaxFrame{0x01, 2}, TwinaxFrame{0x00, 7}}, bytes);
    CHECK(bytes.size() == 5 + 3 + 4);
    twx1::Reader r('M');
    TwinaxMessage m;
    std::string err;
    // Byte by byte: nothing until the record is whole.
    for (size_t i = 0; i + 1 < bytes.size(); ++i) {
        r.feed(&bytes[i], 1);
        CHECK(r.next(m, err) == 0);
    }
    r.feed(&bytes.back(), 1);
    REQUIRE(r.next(m, err) == 1);
    REQUIRE(m.size() == 2);
    CHECK(m[0].address == 2);
    CHECK(m[0].data == 0x01);
    CHECK(m[1].end_of_message());

    twx1::Reader bad('M');
    const uint8_t not_twx[] = {'H', 'T', 'T', 'P', '/'};
    bad.feed(not_twx, sizeof not_twx);
    CHECK(bad.next(m, err) < 0);
    twx1::Reader wrong('R');   // an M where an R belongs
    wrong.feed(bytes.data(), bytes.size());
    CHECK(wrong.next(m, err) < 0);
    twx1::Reader zero('M');    // an M with no frames
    const uint8_t empty[] = {'T', 'W', 'X', '1', '\n', 'M', 0, 0};
    zero.feed(empty, sizeof empty);
    CHECK(zero.next(m, err) < 0);
}

TEST_CASE("remote twinax host: a reconnect adds to the capture file") {
    const auto path = std::filesystem::temp_directory_path() / "em34xx_test_twx_capture.txt";
    std::remove(path.string().c_str());
#ifdef _WIN32
    _putenv_s("EM34XX_TWX_CAPTURE", path.string().c_str());
#else
    setenv("EM34XX_TWX_CAPTURE", path.string().c_str(), 1);
#endif
    std::string err;
    {
        // As in HostLink::connect(): the new host is built while the old
        // one still has the file open.
        auto first = make_remote_twinax_host("127.0.0.1", 47390, err);
        auto second = make_remote_twinax_host("127.0.0.1", 47389, err);
        REQUIRE(first);
        REQUIRE(second);
    }
#ifdef _WIN32
    _putenv_s("EM34XX_TWX_CAPTURE", "");
#else
    unsetenv("EM34XX_TWX_CAPTURE");
#endif
    std::ifstream f(path);
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    CHECK(text == "# TWX1 127.0.0.1:47390\n# TWX1 127.0.0.1:47389\n");
    f.close();
    std::remove(path.string().c_str());
}
