// SPDX-License-Identifier: GPL-3.0-or-later
#include "telnet/connection.hpp"

#include "util/log.hpp"
#include "util/strings.hpp"

#include <chrono>
#include <exception>

namespace em34xx {
namespace telnet {

const char* conn_state_name(ConnState s) {
    switch (s) {
    case ConnState::Idle: return "idle";
    case ConnState::Connecting: return "connecting";
    case ConnState::Negotiating: return "negotiating";
    case ConnState::Ready: return "ready";
    case ConnState::Closed: return "closed";
    case ConnState::Failed: return "failed";
    }
    return "?";
}

Connection::Connection(TelnetConfig cfg, TelnetSettings settings, Options options, TransportFactory factory)
    : cfg_(std::move(cfg)), settings_(std::move(settings)), opts_(std::move(options)), factory_(std::move(factory)) {}

Connection::~Connection() { stop(); }

bool Connection::start(std::string& error) {
    if (thread_.joinable()) {
        error = "session already started";
        return false;
    }
    stop_ = false;
    {
        // What an earlier connection left is not for this one.
        std::lock_guard<std::mutex> g(mu_);
        inbound_.clear();
        inbound_bytes_ = 0;
        outbound_.clear();
        outbound_bytes_ = 0;
        outbound_overflow_ = false;
        error_.clear();
    }
    state_ = ConnState::Connecting;
    thread_ = std::thread([this] { run(); });
    return true;
}

void Connection::stop() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
}

std::string Connection::last_error() const {
    std::lock_guard<std::mutex> g(mu_);
    return error_;
}

void Connection::fail(const std::string& why) {
    {
        std::lock_guard<std::mutex> g(mu_);
        error_ = why;
    }
    log("error: " + why);
    state_ = ConnState::Failed;
}

void Connection::log(const std::string& line) {
    if (log_enabled(opts_.log_category.c_str(), LogLevel::Debug))
        log_write(opts_.log_category.c_str(), LogLevel::Debug, "%s%s", opts_.log_prefix.c_str(), line.c_str());
    if (!opts_.keep_log) return;
    std::lock_guard<std::mutex> g(mu_);
    log_locked(line);
}

// Only tn5250-probe and the monitor drain the log, so it keeps the newest
// lines.
void Connection::log_locked(const std::string& line) {
    if (log_.size() >= kMaxLogLines) {
        log_.pop_front();
        ++log_dropped_;
    }
    log_.push_back(line);
}

std::vector<std::string> Connection::take_log() {
    std::lock_guard<std::mutex> g(mu_);
    std::vector<std::string> out;
    if (log_dropped_) out.push_back(format("(%zu earlier log lines dropped)", log_dropped_));
    out.insert(out.end(), log_.begin(), log_.end());
    log_.clear();
    log_dropped_ = 0;
    return out;
}

void Connection::send_record(const std::vector<uint8_t>& record) { queue_framed(TelnetCodec::frame(record)); }

void Connection::send_command(uint8_t command) { queue_framed({IAC, command}); }

void Connection::queue_framed(std::vector<uint8_t> framed) {
    std::lock_guard<std::mutex> g(mu_);
    // A host that does not read must not make us hold replies without
    // limit: the I/O thread fails the session when it sees the overflow.
    if (outbound_overflow_ || outbound_bytes_ + framed.size() > kMaxQueuedBytes) {
        outbound_overflow_ = true;
        return;
    }
    outbound_bytes_ += framed.size();
    outbound_.push_back(std::move(framed));
}

std::deque<std::vector<uint8_t>> Connection::take_records() {
    std::deque<std::vector<uint8_t>> in;
    std::lock_guard<std::mutex> g(mu_);
    in.swap(inbound_);
    inbound_bytes_ = 0;
    return in;
}

void Connection::clear_records() {
    std::lock_guard<std::mutex> g(mu_);
    inbound_.clear();
    inbound_bytes_ = 0;
}

// An exception on the I/O thread (std::bad_alloc on a 32-bit build, say)
// fails the session instead of terminating the process. Unwinding destroys
// the transport, which closes the connection.
void Connection::run() {
    try {
        run_session();
        return;
    } catch (const std::exception& e) {
        state_ = ConnState::Failed;
        try { fail(std::string("I/O thread: ") + e.what()); } catch (...) {}
    } catch (...) {
        state_ = ConnState::Failed;
        try { fail("I/O thread: unknown exception"); } catch (...) {}
    }
}

void Connection::run_session() {
    std::string err;
    std::unique_ptr<Transport> t = factory_ ? factory_(err) : make_transport(cfg_, err);
    if (!t) {
        fail(err);
        return;
    }
    // Transport diagnostics (TLS certificate details) go to the session's
    // category at their own level, so that a certificate warning shows
    // without debug logging, and to the kept log.
    t->set_log([this](LogLevel level, const std::string& line) {
        if (log_enabled(opts_.log_category.c_str(), level))
            log_write(opts_.log_category.c_str(), level, "%s%s", opts_.log_prefix.c_str(), line.c_str());
        if (!opts_.keep_log) return;
        std::lock_guard<std::mutex> g(mu_);
        log_locked(line);
    });
    if (trust_) t->set_trust_handler(trust_);
    // stop() must not wait out a connect to a host that does not answer.
    t->set_cancel(&stop_);
    log(format("connecting to %s:%u", cfg_.host.c_str(), cfg_.port));
    if (!t->connect(cfg_.host, cfg_.port, err)) {
        fail(err);
        return;
    }
    log("connected (" + t->describe() + ")");
    state_ = ConnState::Negotiating;

    TelnetCodec codec(settings_);
    bool transparent = false;
    std::vector<uint8_t> buf(8192), reply;
    std::vector<std::vector<uint8_t>> records;
    bool got_record = false;
    while (!stop_ && state_ != ConnState::Failed) {
        // Backpressure: while the owner has not taken what is queued, leave
        // the rest in the socket (unless a full queue is an error).
        bool full;
        {
            std::lock_guard<std::mutex> g(mu_);
            full = inbound_bytes_ >= kMaxQueuedBytes;
        }
        if (full && !opts_.overflow_error.empty()) {
            fail(opts_.overflow_error);
            break;
        }
        int n = 0;
        if (full) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        else n = t->recv(buf.data(), buf.size(), 10);
        if (n < 0) {
            if (codec.device_name_refused() && !got_record) {
                // RFC 2877 section 6: the host asked for another device name,
                // got the same one and hung up without sending a record
                // (observed, OS/400 V5R2: it finishes the option negotiation
                // first, so the session may already be in transparent mode).
                fail("host refused device name '" + cfg_.device_name + "' (in use, or not valid for this session)");
                break;
            }
            log("connection closed by host");
            if (state_ != ConnState::Failed) state_ = ConnState::Closed;
            break;
        }
        if (n > 0) {
            reply.clear();
            records.clear();
            codec.receive(buf.data(), size_t(n), reply, records);
            for (auto& line : codec.take_log()) log(line);
            if (codec.failed()) {
                fail(codec.error());
                break;
            }
            if (!reply.empty() && !t->send(reply.data(), reply.size())) {
                fail("send failed");
                break;
            }
            if (!transparent && codec.transparent()) {
                transparent = true;
                const bool ready = hooks_.on_transparent ? hooks_.on_transparent(codec) : true;
                if (ready && state_ == ConnState::Negotiating) state_ = ConnState::Ready;
            }
            for (auto& rec : records) {
                got_record = true;
                if (state_ == ConnState::Failed) break;
                if (hooks_.on_record && !hooks_.on_record(rec)) continue;
                std::lock_guard<std::mutex> g(mu_);
                inbound_bytes_ += rec.size();
                inbound_.push_back(std::move(rec));
            }
            if (state_ == ConnState::Failed) break;
        }
        std::deque<std::vector<uint8_t>> out;
        bool overflow;
        {
            std::lock_guard<std::mutex> g(mu_);
            out.swap(outbound_);
            outbound_bytes_ = 0;
            overflow = outbound_overflow_;
        }
        if (overflow) {
            fail(format("more than %zu bytes of replies queued", kMaxQueuedBytes));
            break;
        }
        bool ok = true;
        for (const auto& frame : out)
            if (!t->send(frame.data(), frame.size())) {
                ok = false;
                break;
            }
        if (!ok) {
            fail("send failed");
            break;
        }
    }
    t->close();
    const ConnState s = state_;
    if (s == ConnState::Ready || s == ConnState::Negotiating || s == ConnState::Connecting) state_ = ConnState::Closed;
}

} // namespace telnet
} // namespace em34xx
