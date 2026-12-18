// SPDX-License-Identifier: GPL-3.0-or-later
// One telnet connection: the transport (TCP or TLS), option negotiation
// and record framing on an I/O thread of its own, records handed to the
// owner's thread through bounded, mutex-protected queues.
//
// Every session kind is a Connection plus its data stream: the TN5250
// display (tn5250/client.hpp) and printer (tn5250/printer_client.hpp), the
// TN3270 display (tn3270/client.hpp). They differ in two places, which are
// hooks run on the I/O thread:
//   - on_transparent: negotiation is done (TelnetCodec::transparent()).
//     Returns whether the session is Ready now; a session that waits for
//     the host's own startup message (a TN5250 printer) returns false and
//     calls set_ready() later.
//   - on_record: a record arrived, unescaped. Returns true to queue it for
//     the owner (take_records()), false when the hook dealt with it.
//
// Inbound records are bounded: while kMaxQueuedBytes wait for the owner,
// the I/O thread leaves the rest in the socket (or, with
// Options::overflow_error set, fails the session). Outbound records beyond
// kMaxQueuedBytes fail the session. The kept log holds the newest
// kMaxLogLines.
#pragma once

#include "telnet/telnet.hpp"
#include "telnet/telnet_config.hpp"
#include "telnet/tls_trust.hpp"
#include "telnet/transport.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace em34xx {
namespace telnet {

enum class ConnState { Idle, Connecting, Negotiating, Ready, Closed, Failed };
const char* conn_state_name(ConnState s);

class Connection {
public:
    using TransportFactory = std::function<std::unique_ptr<Transport>(std::string& error)>;
    static constexpr size_t kMaxQueuedBytes = 4u << 20;
    static constexpr size_t kMaxLogLines = 500;

    struct Options {
        // Log category the session's lines go to (at Debug; transport
        // diagnostics at their own level), and a prefix for each line.
        std::string log_category = "telnet";
        std::string log_prefix;
        // Keep the lines for take_log() (tn5250-probe, the monitor).
        bool keep_log = true;
        // Not empty: more inbound data than kMaxQueuedBytes fails the
        // session with this error instead of pausing the socket (a host
        // that must wait for an acknowledgement and did not).
        std::string overflow_error;
    };

    struct Hooks {
        std::function<bool(const TelnetCodec& codec)> on_transparent;
        std::function<bool(std::vector<uint8_t>& record)> on_record;
    };

    Connection(TelnetConfig cfg, TelnetSettings settings, Options options, TransportFactory factory = nullptr);
    ~Connection();   // stop()
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    // Set before start().
    void set_hooks(Hooks hooks) { hooks_ = std::move(hooks); }
    void set_tls_trust_handler(TlsTrustHandler fn) { trust_ = std::move(fn); }

    // Start the I/O thread (the configuration is the caller's to validate).
    bool start(std::string& error);
    // Close the connection and join the I/O thread.
    void stop();
    bool started() const { return thread_.joinable(); }

    ConnState state() const { return state_.load(); }
    // A hook's session is up (Negotiating -> Ready).
    void set_ready() { state_ = ConnState::Ready; }
    // End the session with an error; any thread.
    void fail(const std::string& why);
    std::string last_error() const;

    // Any thread: log a line (category, prefix and kept log as Options say).
    void log(const std::string& line);
    // Kept log lines since the last call, after a note of how many were
    // dropped.
    std::vector<std::string> take_log();

    // Owner -> server, any thread: a logical record (escaped, ended with
    // IAC EOR), or a bare telnet command (IAC <command>).
    // True once accepted into the outbound queue. Delivery is asynchronous.
    bool send_record(const std::vector<uint8_t>& record);
    void send_command(uint8_t command);

    // Server -> owner: the records queued since the last call.
    std::deque<std::vector<uint8_t>> take_records();
    // Drop the records not yet taken (a host that cancels what it sent).
    void clear_records();

    const TelnetConfig& config() const { return cfg_; }

private:
    void run();
    void run_session();
    void log_locked(const std::string& line);
    bool queue_framed(std::vector<uint8_t> framed);

    const TelnetConfig cfg_;
    const TelnetSettings settings_;
    const Options opts_;
    TransportFactory factory_;
    TlsTrustHandler trust_;
    Hooks hooks_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<ConnState> state_{ConnState::Idle};

    mutable std::mutex mu_;
    std::deque<std::vector<uint8_t>> inbound_;
    std::deque<std::vector<uint8_t>> outbound_;   // framed, ready to send
    size_t inbound_bytes_ = 0;
    size_t outbound_bytes_ = 0;
    bool outbound_overflow_ = false;
    std::deque<std::string> log_;
    size_t log_dropped_ = 0;
    std::string error_;
};

} // namespace telnet
} // namespace em34xx
