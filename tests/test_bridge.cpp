// SPDX-License-Identifier: GPL-3.0-or-later
// End to end through the TN5250 bridge: a scripted in-process TN5250 server
// -> tn5250::Client (its own I/O thread) -> engine -> station controller ->
// link scheduler -> FakeStation, and keystrokes back the same way.
#include "fake_station.hpp"
#include "tn5250_test_util.hpp"

#include "host/twinax/wsc/tn5250_bridge.hpp"
#include "host/twinax/wsc/tn5250_adapter.hpp"
#include "input/set3_keyboard.hpp"
#include "machine/clipboard_paste.hpp"
#include "ebcdic/codepage.hpp"
#include "tn5250/record.hpp"
#include "telnet/telnet.hpp"
#include "telnet/transport.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

using namespace em34xx;
using namespace em34xx::wsc;
using namespace em34xx::telnet;
using em34xx::test::FakeStation;
using em34xx::test::FakeStationOptions;
using tn5250_test::Bytes;

namespace {

// The server's side of one connection. The client's I/O thread calls the
// Transport methods; the test thread reads what the client sent.
struct ServerScript {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<Bytes> to_client;      // one chunk per recv()
    Bytes from_client;
    bool connected = false;
    bool closed = false;              // the server hangs up
    std::string host;
    uint16_t port = 0;

    void push(Bytes b) {
        std::lock_guard<std::mutex> g(mu);
        to_client.push_back(std::move(b));
        cv.notify_all();
    }
    Bytes sent() {
        std::lock_guard<std::mutex> g(mu);
        return from_client;
    }
};

class ScriptTransport : public em34xx::telnet::Transport {
public:
    explicit ScriptTransport(std::shared_ptr<ServerScript> s) : s_(std::move(s)) {}
    bool connect(const std::string& host, uint16_t port, std::string&) override {
        std::lock_guard<std::mutex> g(s_->mu);
        s_->connected = true;
        s_->host = host;
        s_->port = port;
        return true;
    }
    int recv(uint8_t* buf, size_t len, int timeout_ms) override {
        std::unique_lock<std::mutex> g(s_->mu);
        s_->cv.wait_for(g, std::chrono::milliseconds(timeout_ms),
                        [&] { return !s_->to_client.empty() || s_->closed; });
        if (s_->to_client.empty()) return s_->closed ? -1 : 0;
        Bytes& front = s_->to_client.front();
        const size_t n = std::min(len, front.size());
        std::copy(front.begin(), front.begin() + std::ptrdiff_t(n), buf);
        front.erase(front.begin(), front.begin() + std::ptrdiff_t(n));
        if (front.empty()) s_->to_client.pop_front();
        return int(n);
    }
    bool send(const uint8_t* buf, size_t len) override {
        std::lock_guard<std::mutex> g(s_->mu);
        s_->from_client.insert(s_->from_client.end(), buf, buf + len);
        return true;
    }
    void close() override {}
    std::string describe() const override { return "script"; }

private:
    std::shared_ptr<ServerScript> s_;
};

// The negotiation an IBM i server runs (RFC 1205 order), in one chunk.
Bytes negotiation() {
    return {IAC, DO, OPT_TTYPE, IAC, SB, OPT_TTYPE, TT_SEND, IAC, SE, IAC, DO, OPT_EOR, IAC, WILL, OPT_EOR,
            IAC, DO, OPT_BINARY, IAC, WILL, OPT_BINARY};
}

// A printer session's negotiation: the host also asks for the environment
// (NEW-ENVIRON SEND, RFC 4777 section 9).
Bytes printer_negotiation() {
    Bytes b = {IAC, DO, 39, IAC, SB, 39, 1, IAC, SE};
    const Bytes n = negotiation();
    b.insert(b.end(), n.begin(), n.end());
    return b;
}

Bytes framed_record(const Bytes& data, uint8_t opcode = em34xx::tn5250::kOpPutGet) {
    em34xx::tn5250::Record r;
    r.opcode = opcode;
    r.data = data;
    return em34xx::telnet::TelnetCodec::frame(encode_record(r));
}

// Records in the client's byte stream (telnet commands skipped).
std::vector<em34xx::tn5250::Record> client_records(const Bytes& in) {
    std::vector<em34xx::tn5250::Record> out;
    Bytes cur;
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] != IAC) { cur.push_back(in[i]); continue; }
        if (i + 1 >= in.size()) break;
        const uint8_t c = in[i + 1];
        if (c == IAC) { cur.push_back(IAC); ++i; }
        else if (c == EOR) {
            em34xx::tn5250::Record r;
            std::string why;
            if (em34xx::tn5250::decode_record(cur, r, why)) out.push_back(r);
            cur.clear();
            ++i;
        } else if (c == SB) {
            while (i + 1 < in.size() && !(in[i] == IAC && in[i + 1] == SE)) ++i;
            ++i;
        } else if (c == WILL || c == WONT || c == DO || c == DONT) i += 2;
        else ++i;
    }
    return out;
}

bool contains(const Bytes& hay, const std::string& needle) {
    return std::search(hay.begin(), hay.end(), needle.begin(), needle.end()) != hay.end();
}

// The cable, as in test_wsc.cpp, around any TwinaxHost. Waits also pass
// wall time, because the client's I/O thread runs on its own.
struct Bench {
    TwinaxHost& host;
    std::map<uint8_t, FakeStation*> cable;
    std::map<uint8_t, unsigned> sent;   // messages per station address
    uint64_t t = 0;

    explicit Bench(TwinaxHost& h) : host(h) {}
    void plug(FakeStation& s) { cable[s.address()] = &s; }
    void step() {
        host.advance(t);
        TwinaxMessage m;
        if (!host.to_station(m)) { t += 100'000; return; }
        ++sent[twinax_message_station(m)];
        t += 16'000 * m.size();
        TwinaxMessage r;
        auto it = cable.find(twinax_message_station(m));
        if (it != cable.end() && it->second->receive(m, r)) {
            t += 45'000 + 16'000 * r.size();
            host.advance(t);
            host.from_station(r);
        } else {
            t += 60'000;
            host.advance(t);
            host.no_response();
        }
    }
    bool run_until(const std::function<bool()>& done, int wall_ms = 5000) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(wall_ms);
        while (std::chrono::steady_clock::now() < end) {
            for (int k = 0; k < 200; ++k) {
                if (done()) return true;
                step();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return done();
    }
    void run_for_emulated(uint64_t ns) {
        const uint64_t end = t + ns;
        while (t < end) step();
    }
};

std::string row_text(const FakeStation& f, unsigned row, unsigned col, size_t n) {
    const auto* cp = em34xx::ebcdic::CodePage::find("37");
    std::string s;
    for (size_t k = 0; k < n; ++k) {
        const uint8_t b = f.cell(row, unsigned(col + k));
        s += b >= 0x40 ? char(cp->to_unicode(b)) : ' ';
    }
    return s;
}

} // namespace

TEST_CASE("tn5250 bridge: sign-on screen to the station, keystrokes back to the host") {
    TwinaxConfig tw;
    tw.stations = {StationConfig{0, StationType::Display, "EM34XXA", ""},
                   StationConfig{1, StationType::Printer, "EM34XXP", ""}};
    TelnetConfig tn;
    tn.host = "ibmi.example";
    tn.port = 2323;

    auto server = std::make_shared<ServerScript>();
    auto printer_server = std::make_shared<ServerScript>();   // the printer's own session
    int connects = 0;
    std::vector<std::string> station_devnames;
    BridgeOptions opt;
    opt.terminal_type = "IBM-3477-FG";
    opt.reconnect_min_ms = 400;
    opt.transport = [&](const StationConfig& st, std::string&) -> std::unique_ptr<em34xx::telnet::Transport> {
        if (st.type == StationType::Printer) return std::make_unique<ScriptTransport>(printer_server);
        ++connects;
        station_devnames.push_back(st.device_name);
        return std::make_unique<ScriptTransport>(server);
    };
    std::string err;
    auto host = make_tn5250_bridge(tw, tn, opt, err);
    REQUIRE(host);
    auto& bridge = static_cast<Tn5250Bridge&>(*host);
    CHECK(std::string(bridge.kind()) == "tn5250");
    REQUIRE(bridge.display(0));
    REQUIRE(bridge.printer(1));
    CHECK(bridge.display(1) == nullptr);
    CHECK(bridge.display(0)->config().terminal_type == "IBM-3477-FG");
    CHECK(bridge.display(0)->config().device_name == "EM34XXA");

    Bench b(bridge);
    FakeStation f(0);
    FakeStationOptions popt;
    popt.type = StationType::Printer;
    FakeStation p(1, popt);
    b.plug(f);
    b.plug(p);

    // The session connects at once, but until the host has negotiated the
    // cable is unplugged: nothing is sent to either station.
    REQUIRE(b.run_until([&] { return connects == 1; }));
    b.run_for_emulated(2'000'000'000);
    CHECK(b.sent[0] == 0);
    CHECK(b.sent[1] == 0);
    CHECK(bridge.describe().find("station 0 display: cable unplugged") != std::string::npos);

    // Negotiation done: the cable is plugged, the station is discovered and
    // goes on line, and the sign-on panel reaches the station's buffer.
    server->push(negotiation());
    server->push(framed_record(tn5250_test::signon_stream()));
    REQUIRE(b.run_until([&] { return row_text(f, 0, 35, 7) == "Sign On"; }));
    CHECK(connects == 1);
    CHECK(bridge.describe().find("station 0 display: cable plugged") != std::string::npos);
    REQUIRE(station_devnames.size() == 1);
    CHECK(station_devnames[0] == "EM34XXA");
    CHECK(server->host == "ibmi.example");
    CHECK(server->port == 2323);
    CHECK(row_text(f, 5, 16, 4) == "User");
    CHECK(f.cell(5, 51) == 0x24);   // the user field's attribute
    // Cursor at the insert-cursor position once the paint has finished.
    CHECK(b.run_until([&] { return f.cursor() == 5u * 80 + 52; }));
    const Bytes neg = server->sent();
    CHECK(contains(neg, "IBM-3477-FG"));

    // The printer is identified and polled, and opens its own printer
    // session (RFC 4777: IBM-3812-1, its DEVNAME); nothing is printed yet.
    REQUIRE(b.run_until([&] { return bridge.printer(1)->ready(); }));
    printer_server->push(printer_negotiation());
    REQUIRE(b.run_until([&] {
        const Bytes ps = printer_server->sent();
        return contains(ps, "IBM-3812-1") && contains(ps, "EM34XXP");
    }));
    CHECK(p.printed().empty());

    // Type 'a' (monocase field: A) and Enter on the station's keyboard.
    REQUIRE(b.run_until([&] { return (f.indicators() & 0x02) == 0; }));   // keyboard unlocked
    f.press(0x1C);
    f.press(0x58);
    std::vector<em34xx::tn5250::Record> recs;
    REQUIRE(b.run_until([&] {
        recs = client_records(server->sent());
        return !recs.empty();
    }));
    REQUIRE(recs.size() == 1);
    CHECK(recs[0].opcode == em34xx::tn5250::kOpPutGet);
    // Cursor 06/36, AID Enter, then SBA 06/35 and the field's data.
    CHECK(recs[0].data == Bytes{0x06, 0x36, 0xF1, 0x11, 0x06, 0x35, 0xC1});
    // The typed character was painted on the station as well.
    CHECK(f.cell(5, 52) == 0xC1);

    // The terminal leaves the line while its session is up (switched off,
    // reset, Offline Setup): that session is over. The bridge closes it and
    // opens a new one, and the cable stays out until the new one is up.
    Station& link = *bridge.scheduler().station(0);
    f.set_powered(false);
    REQUIRE(b.run_until([&] { return connects == 2; }));
    CHECK_FALSE(bridge.display(0)->online());
    CHECK_FALSE(link.plugged());
    CHECK(bridge.display(0)->sessions_started() == 2);
    // The terminal comes back to the new session's sign-on: nothing of the
    // old screen (the typed character) is restored.
    f.set_powered(true);
    server->push(negotiation());
    server->push(framed_record(tn5250_test::signon_stream()));
    REQUIRE(b.run_until([&] { return bridge.display(0)->online() && row_text(f, 0, 35, 7) == "Sign On"; }));
    CHECK(f.cell(5, 52) != 0xC1);
    CHECK(connects == 2);

    // The host hangs up: the cable is pulled. Neither station is polled
    // any more, so the terminal sees no controller.
    CHECK(link.counters().discoveries == 2);   // power-on, then the new session above
    {
        std::lock_guard<std::mutex> g(server->mu);
        server->closed = true;
        server->cv.notify_all();
    }
    REQUIRE(b.run_until([&] { return !link.plugged(); }));
    CHECK(link.state() == StationState::Absent);
    CHECK_FALSE(bridge.display(0)->online());
    b.run_for_emulated(5'000'000);   // a message already on the line completes
    const unsigned before0 = b.sent[0], before1 = b.sent[1];
    b.run_for_emulated(3'000'000'000);
    CHECK(b.sent[0] == before0);
    CHECK(b.sent[1] == before1);
    CHECK(bridge.describe().find("cable unplugged") != std::string::npos);
    // Without polls the terminal resets itself (its ~2.4 s timeout).
    f.power_on();
    p.power_on();

    // The bridge reconnects after its back-off; once negotiated the cable is
    // plugged again and the full discovery runs from scratch.
    {
        std::lock_guard<std::mutex> g(server->mu);
        server->closed = false;
        server->to_client.push_back(negotiation());
        server->to_client.push_back(framed_record(tn5250_test::signon_stream()));
    }
    REQUIRE(b.run_until([&] { return connects == 3; }, 8000));
    REQUIRE(b.run_until([&] { return link.plugged() && link.state() == StationState::Online; }));
    CHECK(link.counters().discoveries == 3);
    CHECK(b.sent[0] > before0);
    REQUIRE(b.run_until([&] { return row_text(f, 0, 35, 7) == "Sign On"; }));
    REQUIRE(b.run_until([&] { return bridge.printer(1)->ready(); }));
    CHECK(bridge.display(0)->sessions_started() == 3);

    // A refused certificate, monitor `disconnect 0`: the cable is pulled and
    // stays pulled, past the reconnect back-off...
    REQUIRE(bridge.hold(0));
    b.run_for_emulated(5'000'000);
    CHECK_FALSE(link.plugged());
    const unsigned held0 = b.sent[0];
    b.run_until([] { return false; }, 600);
    CHECK(b.sent[0] == held0);
    CHECK(connects == 3);
    CHECK(bridge.describe().find("(closed until reset)") != std::string::npos);
    CHECK(bridge.session_status()[0].held);
    // ...until the terminal is reset: the connection follows its life.
    bridge.terminal_reset();
    REQUIRE(b.run_until([&] { return connects == 4; }));
    CHECK_FALSE(bridge.session_status()[0].held);
}

TEST_CASE("tn5250 bridge: a reset ends the session the terminal was using, and only that") {
    TwinaxConfig tw;
    tw.stations = {StationConfig{0, StationType::Display, "", ""}};
    TelnetConfig tn;
    tn.host = "ibmi.example";
    auto server = std::make_shared<ServerScript>();
    int connects = 0;
    BridgeOptions opt;
    opt.transport = [&](const StationConfig&, std::string&) -> std::unique_ptr<em34xx::telnet::Transport> {
        ++connects;
        return std::make_unique<ScriptTransport>(server);
    };
    std::string err;
    auto host = make_tn5250_bridge(tw, tn, opt, err);
    REQUIRE(host);
    auto& bridge = static_cast<Tn5250Bridge&>(*host);
    CHECK(bridge.bridges_sessions());
    Bench b(bridge);
    FakeStation f(0);
    b.plug(f);
    Station& link = *bridge.scheduler().station(0);

    // A session the terminal has not been on line on is not in use: a reset
    // (the one at power-up, a reset during the self test) keeps it.
    REQUIRE(b.run_until([&] { return connects == 1; }));
    bridge.terminal_reset();
    b.run_for_emulated(50'000'000);
    CHECK(connects == 1);

    server->push(negotiation());
    server->push(framed_record(tn5250_test::signon_stream()));
    REQUIRE(b.run_until([&] { return bridge.display(0)->online() && row_text(f, 0, 35, 7) == "Sign On"; }));

    // On line: the reset ends the session at once, without waiting for the
    // controller to miss the terminal on the line, and a new one is opened.
    bridge.terminal_reset();
    CHECK_FALSE(bridge.display(0)->online());
    CHECK_FALSE(link.plugged());
    CHECK(link.state() == StationState::Absent);
    f.power_on();
    REQUIRE(b.run_until([&] { return connects == 2; }));
    server->push(negotiation());
    server->push(framed_record(tn5250_test::signon_stream()));
    REQUIRE(b.run_until([&] { return bridge.display(0)->online() && row_text(f, 0, 35, 7) == "Sign On"; }));
    CHECK(bridge.display(0)->sessions_started() == 2);
}

TEST_CASE("tn5250 bridge: a click on a 3486/3487 moves the text cursor, a double click is Enter") {
    TwinaxConfig tw;
    tw.stations = {StationConfig{0, StationType::Display, "EM34XXA", ""}};
    TelnetConfig tn;
    tn.host = "ibmi.example";
    auto server = std::make_shared<ServerScript>();
    BridgeOptions opt;
    opt.terminal_type = "IBM-5251-11";   // the 3487-HG's own type
    opt.transport = [&](const StationConfig&, std::string&) -> std::unique_ptr<em34xx::telnet::Transport> {
        return std::make_unique<ScriptTransport>(server);
    };
    std::string err;
    auto host = make_tn5250_bridge(tw, tn, opt, err);
    REQUIRE(host);
    auto& bridge = static_cast<Tn5250Bridge&>(*host);

    Bench b(bridge);
    FakeStationOptions o;
    o.is_348x = true;
    o.pointer = true;
    FakeStation f(0, o);
    b.plug(f);
    server->push(negotiation());
    server->push(framed_record(tn5250_test::signon_stream()));
    REQUIRE(b.run_until([&] { return row_text(f, 0, 35, 7) == "Sign On" && f.cursor() == 5u * 80 + 52; }));
    REQUIRE(b.run_until([&] { return f.pointer_reporting() && (f.indicators() & 0x02) == 0; }));

    // Left button pressed in the user field, three columns in: the whole
    // chain from the station's record to the engine moves the text cursor.
    f.pointer_event(1, 0, 0, 5u * 80 + 55);
    REQUIRE(b.run_until([&] { return f.cursor() == 5u * 80 + 55; }));
    f.pointer_event(2, 0, 0, 5u * 80 + 55);
    CHECK(client_records(server->sent()).empty());

    // Pressed again as a double click: Enter, with the cursor where it is.
    f.pointer_event(3, 0, 0, 5u * 80 + 55);
    std::vector<em34xx::tn5250::Record> recs;
    REQUIRE(b.run_until([&] {
        recs = client_records(server->sent());
        return !recs.empty();
    }));
    REQUIRE(recs.size() == 1);
    CHECK(recs[0].data == Bytes{0x06, 0x38, 0xF1});
}

TEST_CASE("tn5250 bridge: per-station session settings") {
    TelnetConfig tn;
    tn.host = "h";
    tn.device_name = "SHARED";
    tn.codepage = "273";
    tn.port = 992;
    tn.tls = true;
    tn.ca_file = "ca.pem";
    StationConfig a{0, StationType::Display, "", ""};
    StationConfig b{1, StationType::Display, "SECOND", "IBM-3179-2"};
    StationConfig c{2, StationType::Display, "", ""};
    const TelnetConfig ca = station_session_config(tn, a, true, "IBM-3477-FC");
    CHECK(ca.device_name == "SHARED");
    CHECK(ca.terminal_type == "IBM-3477-FC");
    CHECK(ca.codepage == "273");
    // TLS settings reach every station's session unchanged.
    CHECK(ca.port == 992);
    CHECK(ca.tls);
    CHECK(ca.ca_file == "ca.pem");
    const TelnetConfig cb = station_session_config(tn, b, false, "IBM-3477-FC");
    CHECK(cb.device_name == "SECOND");
    CHECK(cb.terminal_type == "IBM-3179-2");
    const TelnetConfig cc = station_session_config(tn, c, false, "IBM-3477-FG");
    CHECK(cc.device_name.empty());
    CHECK(cc.terminal_type == "IBM-3477-FG");
    // A station may lower the TLS minimum for its own session.
    CHECK(cb.tls_min_version == TlsVersion::Tls1_2);
    c.tls_min_version = "1.0";
    CHECK(station_session_config(tn, c, false, "IBM-3477-FG").tls_min_version == TlsVersion::Tls1_0);
    // A session to another system: its own host, port and pinned certificate.
    tn.tls_verify = TlsVerify::None;
    StationConfig d{1, StationType::Display, "", ""};
    d.host = "other";
    d.port = 9920;
    d.tls_cert_sha256.clear();
    for (int i = 0; i < 32; ++i) d.tls_cert_sha256 += i ? ":AB" : "AB";
    const TelnetConfig cd = station_session_config(tn, d, false, "IBM-3477-FC");
    CHECK(cd.host == "other");
    CHECK(cd.port == 9920);
    CHECK(cd.tls_cert_sha256 == d.tls_cert_sha256);
    CHECK(cd.tls_verify == TlsVerify::System);   // the pin decides alone
    CHECK(cd.validate().empty());
    CHECK(ca.host == "h");
    TwinaxConfig tw;
    tw.stations = {a, d};
    CHECK(tw.validate().empty());
    tw.stations[1].tls_cert_sha256 = "nope";
    CHECK(tw.validate().find("tls_cert_sha256") != std::string::npos);
}

TEST_CASE("tn5250 bridge: typing on the 122-key keyboard echoes and reaches the host") {
    TwinaxConfig tw;
    TelnetConfig tn;
    tn.host = "ibmi.example";
    auto server = std::make_shared<ServerScript>();
    server->push(negotiation());
    server->push(framed_record(tn5250_test::signon_stream()));
    BridgeOptions opt;
    opt.transport = [&](const StationConfig&, std::string&) -> std::unique_ptr<em34xx::telnet::Transport> {
        return std::make_unique<ScriptTransport>(server);
    };
    std::string err;
    auto host = make_tn5250_bridge(tw, tn, opt, err);
    REQUIRE(host);
    Bench b(*host);
    FakeStationOptions ko;
    ko.keyboard_id = 0x02;   // 122-key typewriter keyboard: 3180-2 style cable codes
    FakeStation f(0, ko);
    b.plug(f);
    REQUIRE(b.run_until([&] { return row_text(f, 0, 35, 7) == "Sign On"; }));
    REQUIRE(b.run_until([&] { return (f.indicators() & 0x02) == 0 && f.cursor() == 5u * 80 + 52; }));
    f.press(0x11);   // a
    f.press(0x13);   // d
    // The characters are echoed on the station (monocase field: A D).
    REQUIRE(b.run_until([&] { return f.cell(5, 52) == 0xC1 && f.cell(5, 53) == 0xC4; }));
    f.press(0x68);   // Enter
    std::vector<em34xx::tn5250::Record> recs;
    REQUIRE(b.run_until([&] {
        recs = client_records(server->sent());
        return !recs.empty();
    }));
    CHECK(recs[0].data == Bytes{0x06, 0x37, 0xF1, 0x11, 0x06, 0x35, 0xC1, 0xC4});

    // The password field (non-display): what is typed reaches the host but
    // never the station's buffer.
    server->push(framed_record(tn5250_test::signon_stream()));   // the panel again
    REQUIRE(b.run_until([&] { return (f.indicators() & 0x02) == 0; }));
    f.press(0x20);   // Field Advance -> password field
    f.press(0x02);   // x
    f.press(0x03);   // c
    REQUIRE(b.run_until([&] { return f.cursor() == 6u * 80 + 54; }));
    for (unsigned c = 52; c < 62; ++c) CHECK(f.cell(6, c) == 0x00);
    f.press(0x68);
    REQUIRE(b.run_until([&] {
        recs = client_records(server->sent());
        return recs.size() >= 2;
    }));
    const Bytes& d = recs[1].data;
    const Bytes pw{0x11, 0x07, 0x35, 0xA7, 0x83};
    CHECK(std::search(d.begin(), d.end(), pw.begin(), pw.end()) != d.end());
}

TEST_CASE("tn5250 bridge: adaptive paste confirms repeated characters through actual field processing") {
    TwinaxConfig tw;
    TelnetConfig tn;
    tn.host = "ibmi.example";
    auto server = std::make_shared<ServerScript>();
    server->push(negotiation());
    server->push(framed_record(tn5250_test::signon_stream()));
    BridgeOptions opt;
    opt.transport = [&](const StationConfig&, std::string&) -> std::unique_ptr<em34xx::telnet::Transport> {
        return std::make_unique<ScriptTransport>(server);
    };
    std::string err;
    auto host = make_tn5250_bridge(tw, tn, opt, err);
    REQUIRE(host);
    Bench b(*host);
    FakeStationOptions ko;
    ko.keyboard_id = 0x02;
    FakeStation f(0, ko);
    b.plug(f);
    REQUIRE(b.run_until([&] { return row_text(f, 0, 35, 7) == "Sign On"; }));
    REQUIRE(b.run_until([&] { return (f.indicators() & 0x02) == 0 && f.cursor() == 5u * 80 + 52; }));
    REQUIRE(host->paste_feedback().supported);
    REQUIRE(host->paste_feedback().online);
    REQUIRE_FALSE(host->paste_feedback().inhibited);

    ClipboardPaste q;
    REQUIRE(q.start(std::string_view("AAabb")));
    PasteFlow flow;
    REQUIRE(flow.start(std::move(q), b.t / 1'000'000, host->paste_feedback()));
    unsigned injected = 0;
    // Stand-in for the observed 122-key firmware translation, not a ROM test.
    const auto pos = [](uint32_t hid) -> uint8_t { return hid == 0x04 ? 0x1c : 0x32; };
    const auto inject = [&](PasteStroke s) {
        ++injected;
        if (s.shift) f.press(0x57);
        f.press(s.hid == 0x04 ? 0x11 : 0x05);
        if (s.shift) f.press(0xd7);
        return true;
    };
    REQUIRE(b.run_until([&] {
        flow.advance(b.t / 1'000'000, host->paste_feedback(), true, pos, inject);
        return !flow.working();
    }));
    CHECK(flow.status() == PasteStatus::Complete);
    CHECK(injected == 5);
    CHECK(host->paste_feedback().events == 5);
    CHECK(host->paste_feedback().modifiers_clear);
    REQUIRE(b.run_until([&] { return row_text(f, 5, 52, 5) == "AAABB"; }));
    CHECK(f.cursor() == 5u * 80 + 57);
    // The field is monocase; the feedback is for the original key, not
    // a comparison of the displayed cell (which the host may transform).
    CHECK_FALSE(host->paste_feedback().shift);
    CHECK(host->paste_feedback().position == 0x32);
    CHECK(host->paste_feedback().accepted);
}

TEST_CASE("tn5250 bridge: multiline navigation is confirmed without submitting an AID") {
    for (bool enhanced : {false, true}) {
        for (bool tab : {false, true}) {
            TwinaxConfig tw;
            TelnetConfig tn;
            tn.host = "ibmi.example";
            auto server = std::make_shared<ServerScript>();
            server->push(negotiation());
            server->push(framed_record(tn5250_test::signon_stream()));
            BridgeOptions opt;
            opt.transport = [&](const StationConfig&, std::string&) -> std::unique_ptr<em34xx::telnet::Transport> {
                return std::make_unique<ScriptTransport>(server);
            };
            std::string err;
            auto host = make_tn5250_bridge(tw, tn, opt, err);
            REQUIRE(host);
            Bench b(*host);
            FakeStationOptions ko;
            ko.keyboard_id = enhanced ? 0x82 : 0x02;
            FakeStation f(0, ko);
            b.plug(f);
            REQUIRE(b.run_until([&] { return row_text(f, 0, 35, 7) == "Sign On"; }));
            REQUIRE(b.run_until([&] { return (f.indicators() & 0x02) == 0 && f.cursor() == 5u * 80 + 52; }));

            ClipboardPaste q;
            REQUIRE(q.start(std::string_view(tab ? "a\tb" : "a\r\nb"), PasteMode::Field));
            q.resolve_newlines(enhanced ? 0x28 : 0x4c, enhanced);
            PasteFlow flow;
            REQUIRE(flow.start(std::move(q), b.t / 1'000'000, host->paste_feedback()));
            auto pos = [](uint32_t hid) -> uint8_t {
                switch (hid) {
                case 0x04: return 0x1c;
                case 0x05: return 0x32;
                case 0x28: return 0x5a;
                case 0x4c: return 0x64;
                case 0x2b: return 0x0d;
                default: return 0;
                }
            };
            unsigned injected = 0;
            auto inject = [&](PasteStroke s) {
                ++injected;
                // Simulate the original firmware's cable codes. The live
                // terminal ROM still needs separate validation.
                if (s.shift) f.press(enhanced ? 0x12 : 0x57);
                switch (s.action) {
                case PasteAction::Character:
                    f.press(enhanced ? pos(s.hid) : (s.hid == 0x04 ? 0x11 : 0x05));
                    break;
                case PasteAction::NewLine: f.press(enhanced ? 0x5a : 0x0c); break;
                case PasteAction::Tab: f.press(enhanced ? 0x0d : 0x20); break;
                case PasteAction::FieldExit: f.press(enhanced ? 0x5a : 0x2d); break;
                default: return false;
                }
                if (s.shift) f.press(enhanced ? 0x92 : 0xd7);
                return true;
            };
            REQUIRE(b.run_until([&] {
                flow.advance(b.t / 1'000'000, host->paste_feedback(), true, pos, inject);
                return !flow.working();
            }));
            CHECK(flow.status() == PasteStatus::Complete);
            CHECK(injected == 4);
            REQUIRE(b.run_until([&] { return f.cursor() == 5u * 80 + 52; }));
            CHECK(f.cell(5, 52) == 0xc1); // user field is monocase
            CHECK(f.cell(6, 52) == 0x00); // password is nondisplay
            CHECK(client_records(server->sent()).empty());

        }
    }
}

TEST_CASE("field paste: CRTLIB exact-width values consume tabs and replace defaults") {
    // Three prompt-style fields: library 10, type 5, description 50.
    // The description has a longer old value in the shorter-value case.
    using namespace em34xx::tn5250;
    for (int scenario = 0; scenario < 5; ++scenario) {
        tn5250_test::Host host;
        host.write(tn5250_test::cat({
            {0x04, 0x40, 0x04, 0x11, 0, 8},
            {0x11, 0x06, 0x10, 0x1d, 0x40, 0x20, 0x24, 0, 10},
            {0x11, 0x07, 0x10, 0x1d, 0x40, 0x20, 0x24, 0, 5}, tn5250_test::eb("*PROD"),
            {0x11, 0x08, 0x10, 0x1d, 0x40, 0x20, 0x24, 0, 50}, tn5250_test::eb("*BLANK"),
            {0x13, 0x06, 0x11, 0x04, 0x52, 0, 0}
        }));
        Tn5250DisplayAdapter adapter(host.e);
        auto feedback = [&] {
            auto f = adapter.paste_feedback();
            f.supported = f.online = f.modifiers_clear = true;
            return f;
        };
        REQUIRE(feedback().form_start == 5 * 80 + 16);
        REQUIRE(feedback().form_end - feedback().form_start == 10);
        const std::string text = scenario == 0 ? "PASTETEST2\t*TEST\tClipboard test library" :
                                 scenario == 1 ? "PASTETEST2\t*TEST\tX" :
                                 scenario == 2 ? "PASTETEST22\t*TEST" :
                                 scenario == 3 ? "PASTET2\t*TEST\tX\tBAD" :
                                                 "PASTET2\t*TEST\tX";
        ClipboardPaste q;
        REQUIRE(q.start(std::string_view(text)));
        PasteFlow flow;
        REQUIRE(flow.start(std::move(q), 0, feedback()));
        unsigned tabs = 0, exits = 0, chars = 0;
        const auto pos = [](uint32_t hid) { return Set3Keyboard::hid_to_set3(KeyboardType::Terminal122, hid); };
        const auto inject = [&](PasteStroke s) {
            OperatorAction a;
            a.position = pos(s.hid);
            a.shift = s.shift;
            if (s.action == PasteAction::Character) {
                a.kind = OperatorAction::Kind::Character;
                bool found = false;
                for (unsigned ch = 0x20; ch <= 0x7e; ++ch) {
                    const auto candidate = paste_stroke(ch);
                    if (candidate.hid == s.hid && candidate.shift == s.shift) {
                        a.ebcdic = tn5250_test::eb(std::string(1, char(ch)))[0];
                        found = true; break;
                    }
                }
                if (!found) return false;
                ++chars;
            } else if (s.action == PasteAction::Tab || s.action == PasteAction::FieldExit) {
                a.kind = OperatorAction::Kind::Function;
                a.function = s.action == PasteAction::Tab ? KeyFunction::Tab : KeyFunction::FieldExit;
                if (s.action == PasteAction::Tab) ++tabs; else ++exits;
            } else return false;
            adapter.operator_action(a);
            return true;
        };
        for (uint64_t now = 40; now < 1000 && flow.working(); ++now)
            flow.advance(now, feedback(), true, pos, inject);
        const auto at = [&](int row, int col, int length) {
            const auto* cp = em34xx::ebcdic::CodePage::find("37");
            std::string out;
            for (int i = 0; i < length; ++i) {
                const auto ch = host.e.cell(row, col + i).ch;
                out += ch == 0 ? ' ' : char(cp->to_unicode(ch));
            }
            return out;
        };
        if (scenario == 2) {
            CHECK(flow.status() == PasteStatus::Failed);
            CHECK(chars == 0);
            CHECK(at(5, 16, 10) == "          ");
        } else {
            CHECK(flow.status() == (scenario == 3 ? PasteStatus::Failed : PasteStatus::Complete));
            CHECK(at(5, 16, 10) == (scenario < 2 ? "PASTETEST2" : "PASTET2   "));
            CHECK(at(6, 16, 5) == "*TEST");
            if (scenario == 0) {
                CHECK(at(7, 16, 22) == "CLIPBOARD TEST LIBRARY");
                CHECK(tabs == 0);
                CHECK(exits == 0);
            } else if (scenario != 3) {
                CHECK(at(7, 16, 6) == "X     ");
                CHECK(exits == 1); // final suffix cleared, cursor may wrap
                CHECK(tabs == (scenario == 1 ? 0 : 1));
            } else {
                // A separator cannot wrap back to the first field.
                CHECK(at(7, 16, 1) == "X");
                CHECK(chars == 13);
            }
        }
        CHECK(host.out.empty()); // no Enter or other host AID
    }
}

TEST_CASE("tn5250 bridge: block paste preserves source columns on a two-field-per-row screen") {
    for (bool enhanced : {false, true}) {
        TwinaxConfig tw;
        TelnetConfig tn;
        tn.host = "ibmi.example";
        auto server = std::make_shared<ServerScript>();
        server->push(negotiation());
        // Three rows of editable command and source fields with an
        // attribute gap. Source starts at zero-based column 9.
        Bytes panel{0x04, 0x40, 0x04, 0x11, 0x00, 0x08};
        for (uint8_t r : {uint8_t(6), uint8_t(7), uint8_t(8)}) {
            const Bytes fields{0x11, r, 0x01, 0x1d, 0x40, 0x20, 0x24, 0, 6,
                               0x11, r, 0x09, 0x1d, 0x40, 0x20, 0x24, 0, 30};
            panel.insert(panel.end(), fields.begin(), fields.end());
        }
        const Bytes tail{0x13, 0x06, 0x0a, 0x04, 0x52, 0, 0};
        panel.insert(panel.end(), tail.begin(), tail.end());
        server->push(framed_record(panel));
        BridgeOptions opt;
        opt.transport = [&](const StationConfig&, std::string&) -> std::unique_ptr<em34xx::telnet::Transport> {
            return std::make_unique<ScriptTransport>(server);
        };
        std::string err;
        auto host = make_tn5250_bridge(tw, tn, opt, err);
        REQUIRE(host);
        Bench b(*host);
        FakeStationOptions ko;
        ko.keyboard_id = enhanced ? 0x82 : 0x02;
        FakeStation f(0, ko);
        b.plug(f);
        REQUIRE(b.run_until([&] {
            const auto feedback = host->paste_feedback();
            return feedback.online && !feedback.inhibited &&
                feedback.cursor == 5 * 80 + 9 && feedback.field_start == feedback.cursor &&
                f.cursor() == 5u * 80 + 9;
        }));
        ClipboardPaste q;
        REQUIRE(q.start(std::string_view("a\n b\nc")));
        REQUIRE(q.block());
        PasteFlow flow;
        REQUIRE(flow.start(std::move(q), b.t / 1'000'000, host->paste_feedback()));
        auto pos = [](uint32_t hid) -> uint8_t {
            switch (hid) {
            case 0x04: return 0x1c; // a
            case 0x05: return 0x32; // b
            case 0x06: return 0x21; // c
            case 0x2c: return 0x29; // space
            case 0x50: return 0x61; // left
            case 0x4f: return 0x6a; // right
            case 0x51: return 0x60; // down
            default: return 0;
            }
        };
        auto inject = [&](PasteStroke s) {
            if (s.shift || !pos(s.hid)) return false;
            if (enhanced) { f.press(pos(s.hid)); return true; }
            switch (s.hid) {
            case 0x04: f.press(0x11); break;
            case 0x05: f.press(0x05); break;
            case 0x06: f.press(0x03); break;
            case 0x2c: f.press(0x0f); break;
            case 0x50: f.press(0x72); break;
            case 0x4f: f.press(0x73); break;
            case 0x51: f.press(0x70); break;
            default: return false;
            }
            return true;
        };
        REQUIRE(b.run_until([&] {
            flow.advance(b.t / 1'000'000, host->paste_feedback(), true, pos, inject);
            return !flow.working();
        }));
        CHECK(flow.status() == PasteStatus::Complete);
        REQUIRE(b.run_until([&] { return f.cell(7, 9) == 0xc3; }));
        CHECK(f.cell(5, 9) == 0xc1);
        CHECK(f.cell(6, 9) == 0x40);
        CHECK(f.cell(6, 10) == 0xc2);
        for (unsigned r = 5; r <= 7; ++r)
            for (unsigned col = 1; col <= 6; ++col)
                CHECK(f.cell(r, col) == 0x00);
        CHECK(client_records(server->sent()).empty());
    }
}

TEST_CASE("tn5250 bridge: the first paint of a long run arrives whole by Activate Write") {
    TwinaxConfig tw;
    TelnetConfig tn;
    tn.host = "ibmi.example";
    auto server = std::make_shared<ServerScript>();
    server->push(negotiation());
    // A full row of '=' (longer than any queue load) and text after it.
    Bytes rule(80, 0x7E);
    server->push(framed_record(tn5250_test::cat({{0x04, 0x40},
                                                  {0x04, 0x11, 0x00, 0x08},
                                                  {0x11, 0x0A, 0x01},
                                                  rule,
                                                  {0x11, 0x0B, 0x05},
                                                  tn5250_test::eb("Welcome")})));
    BridgeOptions opt;
    opt.terminal_type = "IBM-3477-FC";
    opt.transport = [&](const StationConfig&, std::string&) -> std::unique_ptr<em34xx::telnet::Transport> {
        return std::make_unique<ScriptTransport>(server);
    };
    std::string err;
    auto host = make_tn5250_bridge(tw, tn, opt, err);
    REQUIRE(host);
    Bench b(*host);
    FakeStation f(0);
    b.plug(f);
    REQUIRE(b.run_until([&] { return row_text(f, 10, 4, 7) == "Welcome"; }));
    for (unsigned c = 0; c < 80; ++c) CHECK(f.cell(9, c) == 0x7E);
    // Painted with Write Data + Activate Write, once: the device was never
    // lost and rediscovered.
    CHECK(f.activate_writes() >= 1);
    CHECK(f.device_id_reads() == 1);
}

TEST_CASE("tn5250 bridge: session status for a status bar") {
    TwinaxConfig tw;
    tw.stations = {StationConfig{0, StationType::Display, "", ""}, StationConfig{1, StationType::Printer, "", ""}};
    TelnetConfig tn;
    tn.host = "status.example";
    tn.port = 2323;
    wsc::BridgeOptions opt;
    opt.reconnect = false;
    opt.transport = [](const StationConfig&, std::string& error) -> std::unique_ptr<telnet::Transport> {
        error = "no network in this test";
        return nullptr;
    };
    std::string err;
    auto bridge = wsc::make_tn5250_bridge(tw, tn, opt, err);
    REQUIRE(bridge);
    std::vector<TwinaxSessionStatus> st;
    for (int i = 0; i < 200; ++i) {
        st = bridge->session_status();
        REQUIRE(st.size() == 2);
        if (st[0].state == "failed") break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(st[0].address == 0);
    CHECK_FALSE(st[0].printer);
    CHECK(st[0].peer == "status.example:2323");
    CHECK(st[0].state == "failed");
    CHECK(st[0].error.find("no network") != std::string::npos);
    CHECK_FALSE(st[0].connected);
    CHECK(st[1].printer);
    REQUIRE(bridge->disconnect_station(0));
    CHECK(bridge->session_status()[0].state == "disconnected");
    CHECK(bridge->session_status()[0].held);
}

TEST_CASE("tn5250 bridge: an auto station is what its device reports") {
    // A profile's second session on a 3477 is a display or the printer
    // port, as the terminal's setup says (StationType::Auto).
    for (const bool printer : {true, false}) {
        CAPTURE(printer);
        TwinaxConfig tw;
        tw.stations = {StationConfig{0, StationType::Display, "", ""}, StationConfig{1, StationType::Auto, "", ""}};
        TelnetConfig tn;
        tn.host = "ibmi.example";
        // Each session's I/O thread calls the factory, so two run at once.
        std::mutex servers_mu;
        std::vector<std::shared_ptr<ServerScript>> servers;
        BridgeOptions opt;
        opt.transport = [&](const StationConfig&, std::string&) -> std::unique_ptr<em34xx::telnet::Transport> {
            auto server = std::make_shared<ServerScript>();
            server->push(negotiation());
            server->push(framed_record(tn5250_test::signon_stream()));
            std::lock_guard<std::mutex> g(servers_mu);
            servers.push_back(server);
            return std::make_unique<ScriptTransport>(server);
        };
        std::string err;
        auto host = make_tn5250_bridge(tw, tn, opt, err);
        REQUIRE(host);
        auto& bridge = static_cast<Tn5250Bridge&>(*host);
        REQUIRE(bridge.display(1));
        REQUIRE(bridge.printer(1));

        Bench b(bridge);
        FakeStation f(0);
        FakeStationOptions o2;
        o2.type = printer ? StationType::Printer : StationType::Display;
        FakeStation s2(1, o2);
        b.plug(f);
        b.plug(s2);
        REQUIRE(b.run_until([&] { return row_text(f, 0, 35, 7) == "Sign On"; }));
        if (printer) {
            REQUIRE(b.run_until([&] { return bridge.printer(1)->ready(); }));
            // No display session ever opens for it, so the device name is
            // the printer session's; the printer stays on the line.
            b.run_for_emulated(500'000'000);
            CHECK(bridge.printer(1)->ready());
            // Off the line for a moment (a lost station): found again.
            s2.set_powered(false);
            REQUIRE(b.run_until([&] { return !bridge.printer(1)->ready(); }));
            s2.set_powered(true);
            REQUIRE(b.run_until([&] { return bridge.printer(1)->ready(); }));
            // A reset (leaving Setup does one): the terminal says again what
            // the device is, and the printer comes back without a display
            // session for its device name.
            bridge.terminal_reset();
            s2.set_powered(false);
            REQUIRE(b.run_until([&] { return !bridge.printer(1)->ready(); }));
            s2.set_powered(true);
            REQUIRE(b.run_until([&] { return bridge.printer(1)->ready(); }));
            CHECK(bridge.display(1)->sessions_started() == 0);
        } else {
            REQUIRE(b.run_until([&] { return row_text(s2, 0, 35, 7) == "Sign On"; }));
            CHECK_FALSE(bridge.printer(1)->ready());
        }
        const std::vector<TwinaxSessionStatus> st = bridge.session_status();
        REQUIRE(st.size() == 2);
        CHECK(st[1].address == 1);
        CHECK(st[1].printer == printer);
    }
}

namespace {
// RFC 4777 section 10: a startup response record with code `code`.
Bytes startup_response(const char* code) {
    Bytes r = {0x00, 0x49, 0x12, 0xA0, 0x90, 0x00, 0x05, 0x60, 0x06, 0x00, 0x20, 0xC0, 0x00, 0x3D, 0x00, 0x00};
    const em34xx::ebcdic::CodePage* cp = em34xx::ebcdic::CodePage::find("37");
    auto put = [&](const std::string& s, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            uint8_t e = 0x40;
            if (i < s.size()) cp->from_unicode(char32_t(s[i]), e);
            r.push_back(e);
        }
    };
    put(code, 4);
    put("TESTSYS", 8);
    put("EM34XXP", 10);
    r.resize(0x49, 0x00);
    return em34xx::telnet::TelnetCodec::frame(r);
}

// RFC 4777 section 11: a print record (flow 0101, header length 0A).
Bytes print_record(const Bytes& scs, uint8_t flags) {
    Bytes r = {0, 0, 0x12, 0xA0, 0x01, 0x01, 0x0A, flags, 0x00, 0x01, 0, 0, 0, 0, 0, 0};
    r.insert(r.end(), scs.begin(), scs.end());
    r[0] = uint8_t(r.size() >> 8);
    r[1] = uint8_t(r.size());
    return em34xx::telnet::TelnetCodec::frame(r);
}

size_t print_completes(const Bytes& sent) {
    const Bytes pc = {0x00, 0x0A, 0x12, 0xA0, 0x01, 0x02, 0x04, 0x00, 0x00, 0x01};
    size_t n = 0;
    for (auto it = sent.begin(); (it = std::search(it, sent.end(), pc.begin(), pc.end())) != sent.end(); ++it) ++n;
    return n;
}
} // namespace

TEST_CASE("tn5250 bridge: a printer session prints a spooled file and acknowledges what is printed") {
    TwinaxConfig tw;
    tw.stations = {StationConfig{0, StationType::Display, "", ""}, StationConfig{1, StationType::Printer, "EM34XXP", ""}};
    TelnetConfig tn;
    tn.host = "ibmi.example";

    auto server = std::make_shared<ServerScript>();
    auto printer_server = std::make_shared<ServerScript>();
    std::vector<unsigned> jobs;
    BridgeOptions opt;
    opt.transport = [&](const StationConfig& st, std::string&) -> std::unique_ptr<em34xx::telnet::Transport> {
        return std::make_unique<ScriptTransport>(st.type == StationType::Printer ? printer_server : server);
    };
    opt.print_job_end = [&](unsigned station) { jobs.push_back(station); };
    std::string err;
    auto host = make_tn5250_bridge(tw, tn, opt, err);
    REQUIRE(host);
    auto& bridge = static_cast<Tn5250Bridge&>(*host);

    Bench b(bridge);
    FakeStation f(0);
    FakeStationOptions popt;
    popt.type = StationType::Printer;
    FakeStation p(1, popt);
    p.printer_status = 0x10;   // print complete: an idle printer
    b.plug(f);
    b.plug(p);
    server->push(negotiation());
    REQUIRE(b.run_until([&] { return bridge.printer(1)->ready(); }));

    printer_server->push(printer_negotiation());
    printer_server->push(startup_response("I902"));
    REQUIRE(b.run_until([&] { return bridge.printer(1)->connected(); }));

    // A setup record, a chain of its own (first and last of chain): not a
    // spooled file. Then one spooled file: data (first of chain), then the
    // null record (last).
    const Bytes setup = {0x2B, 0xD2, 0x03, 0x45, 0xFF};
    printer_server->push(print_record(setup, 0x18));
    const Bytes data = {0xC8, 0xC5, 0xD3, 0xD3, 0xD6, 0x15, 0x0C};   // HELLO NL FF
    printer_server->push(print_record(data, 0x10));
    REQUIRE(b.run_until([&] { return p.printed().size() >= setup.size() + data.size(); }));
    CHECK(std::equal(setup.begin(), setup.end(), p.printed().begin()));
    CHECK(std::equal(data.begin(), data.end(), p.printed().begin() + long(setup.size())));
    // Acknowledged once the controller has it buffered, printed or not: a
    // printer holds a partial page until more data arrives.
    p.printer_status = 0x00;   // printing
    REQUIRE(b.run_until([&] { return print_completes(printer_server->sent()) == 2; }));
    CHECK(jobs.empty());
    printer_server->push(print_record({0x00}, 0x08));
    // The spooled file ends when the printer has printed everything; its
    // last record is answered then.
    b.run_for_emulated(2'000'000'000);
    CHECK(jobs.empty());
    CHECK(print_completes(printer_server->sent()) == 2);
    p.printer_status = 0x10;
    REQUIRE(b.run_until([&] { return jobs.size() == 1; }));
    CHECK(jobs == std::vector<unsigned>{1});
    REQUIRE(b.run_until([&] { return print_completes(printer_server->sent()) == 3; }));
    CHECK(bridge.describe().find("1 spooled file(s)") != std::string::npos);
}

TEST_CASE("tn5250 bridge: a printer that rejects the SCS is cleared and the host told") {
    TwinaxConfig tw;
    tw.stations = {StationConfig{0, StationType::Display, "", ""}, StationConfig{1, StationType::Printer, "EM34XXP", ""}};
    TelnetConfig tn;
    tn.host = "ibmi.example";
    auto server = std::make_shared<ServerScript>();
    auto printer_server = std::make_shared<ServerScript>();
    std::vector<unsigned> jobs;
    BridgeOptions opt;
    opt.transport = [&](const StationConfig& st, std::string&) -> std::unique_ptr<em34xx::telnet::Transport> {
        return std::make_unique<ScriptTransport>(st.type == StationType::Printer ? printer_server : server);
    };
    opt.print_job_end = [&](unsigned station) { jobs.push_back(station); };
    std::string err;
    auto host = make_tn5250_bridge(tw, tn, opt, err);
    REQUIRE(host);
    auto& bridge = static_cast<Tn5250Bridge&>(*host);
    Bench b(bridge);
    FakeStation f(0);
    FakeStationOptions popt;
    popt.type = StationType::Printer;
    FakeStation p(1, popt);
    p.printer_status = 0x10;
    b.plug(f);
    b.plug(p);
    server->push(negotiation());
    REQUIRE(b.run_until([&] { return bridge.printer(1)->ready(); }));
    printer_server->push(printer_negotiation());
    printer_server->push(startup_response("I902"));
    REQUIRE(b.run_until([&] { return bridge.printer(1)->connected(); }));

    // A spooled file of 1000 bytes; the printer rejects the first chunk.
    printer_server->push(print_record(Bytes(1000, 0x40), 0x10));
    // The printer turns the data down once it has printed some: on the
    // bench's emulated clock, in the step its first chunk lands. (Waiting on
    // the host's Print Complete first lets the bench print on meanwhile, and
    // a slow session thread let the whole file through.) The bridge answers
    // a record that does not end the file when it takes it, so the Print
    // Complete still comes.
    REQUIRE(b.run_until([&] {
        if (p.printed().size() < 256) return false;
        p.printer_status = 0x40;   // invalid SCS parameter
        return true;
    }));
    REQUIRE(b.run_until([&] { return print_completes(printer_server->sent()) == 1; }));
    REQUIRE(b.run_until([&] { return p.printer_clears() == 1; }));
    const size_t printed = p.printed().size();
    CHECK(printed < 1000);
    // The file's last record is answered with the printer's negative
    // response, invalid print parameter 1005 0229; the rest of the file is
    // dropped.
    printer_server->push(print_record({0x00}, 0x08));
    const Bytes rejected = {0x00, 0x0E, 0x12, 0xA0, 0x01, 0x02, 0x08, 0x80, 0x00, 0x01, 0x10, 0x05, 0x02, 0x29};
    REQUIRE(b.run_until([&] {
        const Bytes& sent = printer_server->sent();
        return std::search(sent.begin(), sent.end(), rejected.begin(), rejected.end()) != sent.end();
    }));
    REQUIRE(b.run_until([&] { return jobs.size() == 1; }));   // the cleared printer reports print complete
    b.run_for_emulated(1'000'000'000);
    CHECK(p.printed().size() == printed);
    CHECK(print_completes(printer_server->sent()) == 1);

    // The next file prints.
    const Bytes data = {0xC8, 0xC5, 0xD3, 0xD3, 0xD6};
    printer_server->push(print_record(data, 0x10));
    REQUIRE(b.run_until([&] { return p.printed().size() >= printed + data.size(); }));
    CHECK(std::equal(data.begin(), data.end(), p.printed().begin() + long(printed)));
    CHECK(bridge.describe().find("1 rejected by the printer") != std::string::npos);
}

TEST_CASE("tn5250 bridge: a printer session the host refuses fails with its code") {
    TwinaxConfig tw;
    tw.stations = {StationConfig{0, StationType::Display, "", ""}, StationConfig{1, StationType::Printer, "EM34XXP", ""}};
    TelnetConfig tn;
    tn.host = "ibmi.example";
    auto server = std::make_shared<ServerScript>();
    auto printer_server = std::make_shared<ServerScript>();
    BridgeOptions opt;
    opt.reconnect = false;
    opt.transport = [&](const StationConfig& st, std::string&) -> std::unique_ptr<em34xx::telnet::Transport> {
        return std::make_unique<ScriptTransport>(st.type == StationType::Printer ? printer_server : server);
    };
    std::string err;
    auto host = make_tn5250_bridge(tw, tn, opt, err);
    REQUIRE(host);
    auto& bridge = static_cast<Tn5250Bridge&>(*host);
    Bench b(bridge);
    FakeStation f(0);
    FakeStationOptions popt;
    popt.type = StationType::Printer;
    FakeStation p(1, popt);
    b.plug(f);
    b.plug(p);
    server->push(negotiation());
    REQUIRE(b.run_until([&] { return bridge.printer(1)->ready(); }));
    printer_server->push(printer_negotiation());
    printer_server->push(startup_response("8902"));   // device not available
    REQUIRE(b.run_until([&] { return bridge.printer(1)->last_error().find("8902") != std::string::npos; }));
    CHECK_FALSE(bridge.printer(1)->connected());
}

namespace {

// A terminal (display at 0, printer at 1) with its printer session started.
struct PrinterBench {
    TwinaxConfig tw;
    std::shared_ptr<ServerScript> server = std::make_shared<ServerScript>();
    std::shared_ptr<ServerScript> printer_server = std::make_shared<ServerScript>();
    std::vector<unsigned> jobs;
    std::unique_ptr<TwinaxHost> host;
    Tn5250Bridge* bridge = nullptr;
    std::unique_ptr<Bench> b;
    FakeStation f{0};
    std::unique_ptr<FakeStation> p;

    PrinterBench() {
        tw.stations = {StationConfig{0, StationType::Display, "", ""},
                       StationConfig{1, StationType::Printer, "EM34XXP", ""}};
        TelnetConfig tn;
        tn.host = "ibmi.example";
        BridgeOptions opt;
        opt.transport = [this](const StationConfig& st, std::string&) -> std::unique_ptr<em34xx::telnet::Transport> {
            return std::make_unique<ScriptTransport>(st.type == StationType::Printer ? printer_server : server);
        };
        opt.print_job_end = [this](unsigned station) { jobs.push_back(station); };
        std::string err;
        host = make_tn5250_bridge(tw, tn, opt, err);
        REQUIRE(host);
        bridge = static_cast<Tn5250Bridge*>(host.get());
        b = std::make_unique<Bench>(*bridge);
        FakeStationOptions popt;
        popt.type = StationType::Printer;
        p = std::make_unique<FakeStation>(1, popt);
        p->printer_status = 0x10;   // idle: print complete
        b->plug(f);
        b->plug(*p);
        server->push(negotiation());
        REQUIRE(b->run_until([&] { return bridge->printer(1)->ready(); }));
        printer_server->push(printer_negotiation());
        printer_server->push(startup_response("I902"));
        REQUIRE(b->run_until([&] { return bridge->printer(1)->connected(); }));
    }

    bool sent(const Bytes& rec) const {
        const Bytes& s = printer_server->sent();
        return std::search(s.begin(), s.end(), rec.begin(), rec.end()) != s.end();
    }
};

Bytes cancel_response(uint8_t code) {
    return {0x00, 0x0E, 0x12, 0xA0, 0x01, 0x02, 0x08, 0x80, 0x00, 0x01, 0x08, 0x11, 0x02, code};
}
const Bytes kNotReady = {0x00, 0x0F, 0x12, 0xA0, 0x01, 0x02, 0x09, 0x40, 0x00, 0x01, 0xC9, 0x00, 0x03, 0x02, 0x51};
const Bytes kReadyAgain = {0x00, 0x0F, 0x12, 0xA0, 0x01, 0x02, 0x09, 0x20, 0x00, 0x01, 0xC9, 0x00, 0x00, 0x00, 0x02};

} // namespace

TEST_CASE("tn5250 bridge: the printer's Cancel ends the spooled file and the host is told") {
    PrinterBench t;
    t.printer_server->push(print_record(Bytes(1000, 0x40), 0x10));
    REQUIRE(t.b->run_until([&] {
        if (t.p->printed().size() < 256) return false;
        t.p->printer_status = 0x08;   // Cancel
        return true;
    }));
    REQUIRE(t.b->run_until([&] { return t.p->printer_clears() == 1; }));
    t.p->printer_status = 0x10;   // the cleared printer has printed everything
    const size_t printed = t.p->printed().size();
    CHECK(printed < 1000);
    // The file's last record is answered with Cancel, 0811 0200: the printer
    // was not in an error state.
    t.printer_server->push(print_record({0x00}, 0x08));
    REQUIRE(t.b->run_until([&] { return t.sent(cancel_response(0x00)); }));
    REQUIRE(t.b->run_until([&] { return t.jobs.size() == 1; }));
    CHECK(t.p->printed().size() == printed);

    // The next file prints.
    const Bytes data = {0xC8, 0xC5, 0xD3, 0xD3, 0xD6};
    t.printer_server->push(print_record(data, 0x10));
    REQUIRE(t.b->run_until([&] { return t.p->printed().size() >= printed + data.size(); }));
    CHECK(std::equal(data.begin(), data.end(), t.p->printed().begin() + long(printed)));
}

TEST_CASE("tn5250 bridge: a printer not ready is reported to the host, and ready again") {
    PrinterBench t;
    t.p->printer_status = 0x14;   // not ready
    REQUIRE(t.b->run_until([&] { return t.sent(kNotReady); }));
    CHECK_FALSE(t.sent(kReadyAgain));
    // Reported once, not on every poll.
    t.b->run_for_emulated(500'000'000);
    const Bytes& s = t.printer_server->sent();
    size_t reports = 0;
    for (auto it = s.begin(); (it = std::search(it, s.end(), kNotReady.begin(), kNotReady.end())) != s.end(); ++it)
        ++reports;
    CHECK(reports == 1);
    t.p->printer_status = 0x10;
    REQUIRE(t.b->run_until([&] { return t.sent(kReadyAgain); }));
    CHECK(t.jobs.empty());
}

TEST_CASE("tn5250 bridge: Cancel on a printer in an error state is 0811 0201") {
    PrinterBench t;
    t.printer_server->push(print_record(Bytes(1000, 0x40), 0x10));
    REQUIRE(t.b->run_until([&] {
        if (t.p->printed().size() < 256) return false;
        t.p->printer_status = 0x02;   // end of forms
        return true;
    }));
    const Bytes end_of_forms = {0x00, 0x0F, 0x12, 0xA0, 0x01, 0x02, 0x09, 0x40,
                                0x00, 0x01, 0xC9, 0x00, 0x03, 0x02, 0x50};
    REQUIRE(t.b->run_until([&] { return t.sent(end_of_forms); }));
    t.p->printer_status = 0x0A;   // the operator cancels instead of loading paper
    REQUIRE(t.b->run_until([&] { return t.p->printer_clears() == 1; }));
    t.p->printer_status = 0x10;
    t.printer_server->push(print_record({0x00}, 0x08));
    REQUIRE(t.b->run_until([&] { return t.sent(cancel_response(0x01)); }));
    REQUIRE(t.b->run_until([&] { return t.sent(kReadyAgain); }));
}

TEST_CASE("tn5250 bridge: Cancel with no spooled file under way tells the host nothing") {
    PrinterBench t;
    t.p->printer_status = 0x18;   // Cancel on an idle printer
    REQUIRE(t.b->run_until([&] { return t.p->printer_clears() == 1; }));
    t.p->printer_status = 0x10;
    t.b->run_for_emulated(1'000'000'000);
    CHECK_FALSE(t.sent(cancel_response(0x00)));
    CHECK(t.jobs.empty());
    // A file sent afterwards prints and is answered as usual.
    const Bytes data = {0xC8, 0xC5, 0xD3, 0xD3, 0xD6};
    t.printer_server->push(print_record(data, 0x10));
    REQUIRE(t.b->run_until([&] { return t.p->printed().size() >= data.size(); }));
    REQUIRE(t.b->run_until([&] { return print_completes(t.printer_server->sent()) == 1; }));
}

namespace {
size_t count_of(const Bytes& s, const Bytes& rec) {
    size_t n = 0;
    for (auto it = s.begin(); (it = std::search(it, s.end(), rec.begin(), rec.end())) != s.end(); ++it) ++n;
    return n;
}
} // namespace

TEST_CASE("tn5250 bridge: a second Cancel while the file is being dropped is not answered again") {
    PrinterBench t;
    t.printer_server->push(print_record(Bytes(1000, 0x40), 0x10));
    REQUIRE(t.b->run_until([&] {
        if (t.p->printed().size() < 256) return false;
        t.p->printer_status = 0x08;
        return true;
    }));
    REQUIRE(t.b->run_until([&] { return t.p->printer_clears() == 1; }));
    t.p->printer_status = 0x10;
    t.printer_server->push(print_record(Bytes(100, 0x40), 0x00));   // the file goes on
    REQUIRE(t.b->run_until([&] { return t.sent(cancel_response(0x00)); }));
    const size_t completes = print_completes(t.printer_server->sent());
    t.p->printer_status = 0x08;   // Cancel again, while the rest is dropped
    REQUIRE(t.b->run_until([&] { return t.p->printer_clears() == 2; }));
    t.p->printer_status = 0x10;
    t.printer_server->push(print_record(Bytes(100, 0x40), 0x00));
    t.printer_server->push(print_record({0x00}, 0x08));
    REQUIRE(t.b->run_until([&] { return print_completes(t.printer_server->sent()) == completes + 2; }));
    CHECK(count_of(t.printer_server->sent(), cancel_response(0x00)) == 1);
}

TEST_CASE("tn5250 bridge: Cancel during a chain of one record drops the rest of it") {
    PrinterBench t;
    t.printer_server->push(print_record(Bytes(1000, 0x40), 0x18));   // first and last of chain
    REQUIRE(t.b->run_until([&] {
        if (t.p->printed().size() < 256) return false;
        t.p->printer_status = 0x08;
        return true;
    }));
    REQUIRE(t.b->run_until([&] { return t.p->printer_clears() == 1; }));
    const size_t cleared = t.p->printed().size();
    t.p->printer_status = 0x10;
    t.b->run_for_emulated(1'000'000'000);
    // Nothing more of the chain: its rest would start in the middle of it.
    const size_t printed = t.p->printed().size();
    CHECK(printed == cleared);
    CHECK_FALSE(t.sent(cancel_response(0x00)));
    // The next file starts at its own first byte, not in the middle of the
    // dropped chain.
    const Bytes data = {0xC8, 0xC5, 0xD3, 0xD3, 0xD6};
    t.printer_server->push(print_record(data, 0x10));
    REQUIRE(t.b->run_until([&] { return t.p->printed().size() >= printed + data.size(); }));
    CHECK(t.p->printed().size() == printed + data.size());
    CHECK(std::equal(data.begin(), data.end(), t.p->printed().begin() + long(printed)));
}

TEST_CASE("tn5250 bridge: a Cancel the printer goes on showing does not stop it for good") {
    PrinterBench t;
    t.printer_server->push(print_record(Bytes(1000, 0x40), 0x10));
    REQUIRE(t.b->run_until([&] {
        if (t.p->printed().size() < 256) return false;
        t.p->printer_status = 0x08;   // and it stays
        return true;
    }));
    REQUIRE(t.b->run_until([&] { return t.p->printer_clears() == 1; }));
    t.printer_server->push(print_record({0x00}, 0x08));
    REQUIRE(t.b->run_until([&] { return t.sent(cancel_response(0x00)); }));
    const size_t printed = t.p->printed().size();
    const Bytes data = {0xC8, 0xC5, 0xD3, 0xD3, 0xD6};
    t.printer_server->push(print_record(data, 0x10));
    REQUIRE(t.b->run_until([&] { return t.p->printed().size() >= printed + data.size(); }));
}

TEST_CASE("tn5250 bridge: a new printer session hears of a printer already out of paper") {
    PrinterBench t;
    const Bytes end_of_forms = {0x00, 0x0F, 0x12, 0xA0, 0x01, 0x02, 0x09, 0x40,
                                0x00, 0x01, 0xC9, 0x00, 0x03, 0x02, 0x50};
    t.p->printer_status = 0x12;
    REQUIRE(t.b->run_until([&] { return t.sent(end_of_forms); }));
    {   // the host ends the printer session
        std::lock_guard<std::mutex> g(t.printer_server->mu);
        t.printer_server->closed = true;
        t.printer_server->cv.notify_all();
    }
    REQUIRE(t.b->run_until([&] { return !t.bridge->printer(1)->connected(); }));
    {   // and takes the next one
        std::lock_guard<std::mutex> g(t.printer_server->mu);
        t.printer_server->closed = false;
        t.printer_server->from_client.clear();
        t.printer_server->to_client.push_back(printer_negotiation());
        t.printer_server->to_client.push_back(startup_response("I902"));
    }
    REQUIRE(t.b->run_until([&] { return t.bridge->printer(1)->connected(); }, 8000));
    REQUIRE(t.b->run_until([&] { return t.sent(end_of_forms); }));
}

TEST_CASE("QCMD readiness feedback distinguishes host read requests from local input and unlocks") {
    using namespace em34xx::tn5250;
    tn5250_test::Host host;
    Tn5250DisplayAdapter adapter(host.e);
    host.write(tn5250_test::signon_stream());
    auto f = adapter.paste_feedback();
    REQUIRE(f.input_read_pending);
    REQUIRE(f.input_read_epoch > 0);
    const auto initial_read = f.input_read_epoch;
    const auto initial_host = f.host_epoch;
    OperatorAction a;
    a.kind = OperatorAction::Kind::Character;
    a.ebcdic = 0xc1;
    adapter.operator_action(a);
    f = adapter.paste_feedback();
    CHECK(f.input_read_epoch == initial_read);
    CHECK(f.host_epoch == initial_host);
    a.kind = OperatorAction::Kind::Aid;
    a.aid = uint8_t(Aid::Enter);
    adapter.operator_action(a);
    f = adapter.paste_feedback();
    CHECK(f.enter_accepted);
    CHECK_FALSE(f.input_read_pending);
    CHECK(f.input_read_epoch == initial_read);
    host.write({0x04, 0x11, 0, 8});
    f = adapter.paste_feedback();
    CHECK(f.host_epoch > initial_host);
    CHECK(f.input_read_epoch == initial_read);
    CHECK_FALSE(f.input_read_pending);
    host.write(tn5250_test::signon_stream());
    f = adapter.paste_feedback();
    CHECK(f.input_read_pending);
    CHECK(f.input_read_epoch > initial_read);
}
