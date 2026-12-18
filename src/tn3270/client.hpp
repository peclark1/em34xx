// SPDX-License-Identifier: GPL-3.0-or-later
// A TN3270 session: transport and telnet negotiation on an I/O thread, the
// 3270 engine on the owner's thread, as tn5250::Client does for 5250.
//
// Basic TN3270 (RFC 1576): BINARY, END-OF-RECORD and TERMINAL-TYPE, then
// 3270 data stream records. The session endpoint (host, port, TLS) uses the
// same configuration as a TN5250 session (TelnetConfig); the terminal type
// defaults to IBM-3279-2-E, a colour model 2 with the extended data stream.
//
// A telnet::Connection carries it (tn5250::Client does the same for
// 5250); the owner calls pump() to apply what has arrived, and the replies
// the engine produces (or an attention key the owner sends) go out on the
// connection's I/O thread.
#pragma once

#include "telnet/connection.hpp"
#include "telnet/telnet.hpp"
#include "telnet/telnet_config.hpp"
#include "telnet/tls_trust.hpp"
#include "tn3270/engine.hpp"

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

namespace em34xx {
namespace tn3270 {

using telnet::ConnState;
using telnet::conn_state_name;

class Client {
public:
    using TransportFactory = telnet::Connection::TransportFactory;
    static constexpr size_t kMaxQueuedBytes = telnet::Connection::kMaxQueuedBytes;
    static constexpr size_t kMaxLogLines = telnet::Connection::kMaxLogLines;
    static constexpr const char* kDefaultTerminalType = "IBM-3279-2-E";

    explicit Client(TelnetConfig cfg, TransportFactory factory = nullptr,
                    int alt_rows = 24, int alt_cols = 80);
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    void set_tls_trust_handler(telnet::TlsTrustHandler fn) { conn_.set_tls_trust_handler(std::move(fn)); }
    bool start(std::string& error);
    void stop() { conn_.stop(); }
    ConnState state() const { return conn_.state(); }
    // TN3270E in force (RFC 2355), and the LU name the server assigned
    // (empty with plain TN3270, or when the server names none).
    bool tn3270e() const { return tn3270e_.load(); }
    std::string lu_name() const;
    std::string last_error() const { return conn_.last_error(); }
    std::vector<std::string> take_log() { return conn_.take_log(); }

    // Owner thread: apply the records that have arrived.
    void pump();
    Engine& engine() { return engine_; }
    const Engine& engine() const { return engine_; }

    // Owner thread: operator actions. aid() confirms the reply was queued.
    bool type(uint8_t ebcdic) { return engine_.type(ebcdic); }
    void key(Key k) { engine_.key(k); }
    bool aid(uint8_t aid);
    // The ATTN key: a Telnet IP command [documented: RFC 2355 section 11].
    void attn() { send_command(telnet::IP, "ATTN"); }
    // The SYSREQ key: a Telnet AO command [documented: RFC 2355 section
    // 10.5.2, for the SYSREQ function; a server that has not agreed to it
    // ignores the command]. The keyboard is not locked.
    void sysreq() { send_command(telnet::AO, "SYSREQ"); }

private:
    bool transparent(const telnet::TelnetCodec& codec);   // I/O thread
    bool record(std::vector<uint8_t>& rec);                // I/O thread
    bool queue_outbound(const std::vector<uint8_t>& record);
    void send_command(uint8_t command, const char* what);

    telnet::Connection conn_;
    Engine engine_;
    std::atomic<bool> tn3270e_{false};
    mutable std::mutex mu_;
    std::string lu_;   // under mu_
};

} // namespace tn3270
} // namespace em34xx
