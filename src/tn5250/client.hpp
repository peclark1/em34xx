// SPDX-License-Identifier: GPL-3.0-or-later
// A TN5250 display session driven by TelnetConfig: a telnet::Connection
// (transport and negotiation on its I/O thread) and the 5250 engine on the
// caller's thread. The owner calls pump() (DisplaySession) from its own
// thread to apply the records that have arrived; replies the engine
// produces are queued on the connection and sent by its I/O thread.
#pragma once

#include "telnet/connection.hpp"
#include "telnet/telnet.hpp"
#include "telnet/telnet_config.hpp"
#include "tn5250/engine.hpp"

#include <memory>
#include <string>
#include <vector>

namespace em34xx {
namespace tn5250 {

using telnet::ConnState;
using telnet::conn_state_name;

// NEW-ENVIRON / TERMINAL-TYPE settings for a configuration. Sends DEVNAME
// only when configured, KBDTYPE/CODEPAGE/CHARSET when known for the code
// page (or given in env), then the remaining env entries; RFC 1572's
// standard names (USER, JOB, ACCT, PRINTER, SYSTEMTYPE, DISPLAY) go as
// VAR, everything else as USERVAR.
telnet::TelnetSettings telnet_settings_for(const TelnetConfig& cfg);

// A system object name as RFC 2877 section 4 wants it: in upper case.
std::string object_name(std::string name);

// What is wrong with the NEW-ENVIRON variables a session would send, or ""
// when nothing is: RFC 2877 section 3 allows 1024 bytes of environment
// strings, and sections 4 and 5 (RFC 4777 section 8 for a printer) give the
// lengths of the values the server defines. Checked on the list as it is
// sent, the variables the client fills in itself included.
std::string environment_error(const telnet::TelnetSettings& s);

class Client : public DisplaySession {
public:
    using TransportFactory = telnet::Connection::TransportFactory;
    static constexpr size_t kMaxQueuedBytes = telnet::Connection::kMaxQueuedBytes;
    static constexpr size_t kMaxLogLines = telnet::Connection::kMaxLogLines;

    explicit Client(TelnetConfig cfg, TransportFactory factory = nullptr);
    ~Client() override;
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    // Who decides about a TLS certificate the configuration refuses
    // (tls_trust.hpp); called on the I/O thread. Set before start().
    void set_tls_trust_handler(telnet::TlsTrustHandler fn) { conn_.set_tls_trust_handler(std::move(fn)); }

    // Validate the configuration and start the I/O thread.
    bool start(std::string& error);
    void stop() { conn_.stop(); }
    ConnState state() const { return conn_.state(); }
    std::string last_error() const { return conn_.last_error(); }
    // Negotiation and record log lines since the last call (the newest
    // kMaxLogLines of them, after a note of how many were dropped).
    std::vector<std::string> take_log() { return conn_.take_log(); }

    Engine& engine() { return engine_; }
    const Engine& engine() const { return engine_; }

    // DisplaySession: everything but pump() forwards to the engine.
    void pump() override;
    int rows() const override { return engine_.rows(); }
    int cols() const override { return engine_.cols(); }
    const Cell& cell(int r, int c) const override { return engine_.cell(r, c); }
    int cursor_row() const override { return engine_.cursor_row(); }
    int cursor_col() const override { return engine_.cursor_col(); }
    Indicators indicators() const override { return engine_.indicators(); }
    uint64_t generation() const override { return engine_.generation(); }
    uint64_t host_epoch() const override { return engine_.host_epoch(); }
    uint64_t input_read_epoch() const override { return engine_.input_read_epoch(); }
    bool input_read_pending() const override { return engine_.input_read_pending(); }
    bool paste_input_span(int& start, int& end) const override {
        return engine_.paste_input_span(start, end);
    }
    PasteField paste_field() const override { return engine_.paste_field(); }
    Rect take_dirty() override { return engine_.take_dirty(); }
    unsigned take_alarms() override { return engine_.take_alarms(); }
    void snapshot(ScreenSnapshot& out) const override { engine_.snapshot(out); }
    KeyResult key_data(uint8_t ebcdic) override { return engine_.key_data(ebcdic); }
    KeyResult key_function(Key key) override { return engine_.key_function(key); }
    KeyResult key_aid(Aid aid) override { return engine_.key_aid(aid); }
    KeyResult pointer_event(const PointerEvent& ev) override { return engine_.pointer_event(ev); }
    void set_record_sink(RecordSink sink) override;
    void set_device_ready(bool ready) override { engine_.set_device_ready(ready); }

private:
    void queue_outbound(const Record& rec);

    telnet::Connection conn_;
    Engine engine_;
};

} // namespace tn5250
} // namespace em34xx
