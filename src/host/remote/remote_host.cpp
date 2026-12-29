// SPDX-License-Identifier: GPL-3.0-or-later
#include "host/remote/remote_host.hpp"

#include "host/twinax/twinax_link.hpp"
#include "host/twinax/twx1.hpp"
#include "telnet/socket.hpp"
#include "util/log.hpp"
#include "util/strings.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace em34xx {

namespace {

using Clock = std::chrono::steady_clock;

// How long the terminal stands still for the controller's next message; the
// wait ends as soon as the message is there. After an Activate Write the next
// one follows at once on a cable, but on a loaded PC it took up to 12.5 ms
// [observed]. After other commands the controller may leave the terminal time
// to execute them, which a long wait would take away.
constexpr auto kNoWait = std::chrono::milliseconds(0);
constexpr auto kFollowupWait = std::chrono::milliseconds(3);
constexpr auto kWriteFollowupWait = std::chrono::milliseconds(20);
constexpr auto kRetry = std::chrono::seconds(1);
constexpr int kConnectTimeoutMs = 3000;
constexpr int kRecvSliceMs = 100;   // how often the I/O thread looks at stop_
constexpr uint64_t kSilenceReportNs = 500000000;

// "host:port", with an IPv6 address in brackets.
std::string endpoint_name(const std::string& host, uint16_t port) {
    return format(host.find(':') != std::string::npos ? "[%s]:%u" : "%s:%u", host.c_str(), port);
}

class RemoteTwinaxHost : public TwinaxHost {
public:
    RemoteTwinaxHost(std::string host, uint16_t port) : host_(std::move(host)), port_(port) {
        // EM34XX_TWX_CAPTURE=FILE records every exchange that is not an idle
        // poll, for replaying a controller's session without the controller.
        // Appended: a reconnect builds the new host while the old one still
        // writes, and each connection starts with a comment line.
        if (const char* path = std::getenv("EM34XX_TWX_CAPTURE")) {
            capture_ = std::fopen(path, "a");
            if (!capture_) LOG_WARN("twinax", "cannot write the capture file %s", path);
            else {
                std::fprintf(capture_, "# TWX1 %s\n", endpoint_name(host_, port_).c_str());
                std::fflush(capture_);
            }
        }
        io_ = std::thread([this] { run(); });
    }
    ~RemoteTwinaxHost() override {
        {
            std::lock_guard<std::mutex> g(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        io_.join();   // a connect in progress gives up within 100 ms (not a name lookup)
        if (capture_) std::fclose(capture_);
    }

    const char* kind() const override { return "twx1"; }
    bool bridges_sessions() const override { return true; }

    void advance(uint64_t emu_ns) override { now_ns_ = emu_ns; }

    // Emulation thread: never touches the socket.
    bool to_station(TwinaxMessage& out) override {
        if (awaiting_reply_) return false;
        std::unique_lock<std::mutex> lk(mu_);
        // Right after an answer to a command or a write the controller's next
        // message of the same exchange (the poll for busy) is on its way: on
        // the cable it follows within the turnaround time. Wait for it once,
        // briefly, so that the terminal does not run on for milliseconds of
        // its own time in between and look idle too soon.
        if (followup_ > kNoWait) {
            const auto wait = std::exchange(followup_, kNoWait);
            cv_.wait_for(lk, wait, [this] { return has_message_ || stop_; });
        }
        if (!has_message_) return false;
        out = message_;
        has_message_ = false;
        reply_generation_ = generation_;
        lk.unlock();
        awaiting_reply_ = true;
        ++messages_;
        // A pause in the controller's polling matters to the terminal: its
        // firmware starts its link over when it has not been polled for a
        // few seconds. Report pauses in the terminal's own time.
        if (last_message_ns_ && now_ns_ - last_message_ns_ >= kSilenceReportNs)
            LOG_INFO("twinax", "remote controller: silent for %llu ms of the terminal's time before message %llu",
                     (unsigned long long)((now_ns_ - last_message_ns_) / 1000000), (unsigned long long)messages_);
        last_message_ns_ = now_ns_;
        last_ = out;
        return true;
    }

    // EM34XX_TWX_NO_HOLD=1 hands every message to the terminal as it comes
    // (TwinaxEngine::hold_late_command()).
    bool untimed() const override { return !no_hold_; }

    void from_station(const TwinaxMessage& msg) override {
        ++responses_;
        reply(msg);
    }
    void no_response() override { reply({}); }
    // The link device forgets a message a reset interrupts and reports no
    // outcome for it. The controller still gets its R: no station answered.
    void terminal_reset() override { reply({}); }

    std::string describe() const override {
        std::lock_guard<std::mutex> g(mu_);
        return format("twinax: remote controller %s (TWX1), %s; %llu message(s), %llu response(s)\n",
                      endpoint_name(host_, port_).c_str(), linked_ ? "linked" : "connecting",
                      (unsigned long long)messages_, (unsigned long long)responses_);
    }

    std::vector<TwinaxSessionStatus> session_status() const override {
        std::lock_guard<std::mutex> g(mu_);
        TwinaxSessionStatus s;
        s.state = linked_ ? "ready" : "connecting";
        s.connected = linked_;
        s.peer = endpoint_name(host_, port_);
        s.error = error_;
        return {s};
    }

private:
    void reply(const TwinaxMessage& msg) {
        if (!awaiting_reply_) return;
        awaiting_reply_ = false;
        log_exchange(msg);
        // Only after a command or a write: the controller's poll for "busy"
        // follows those at once. Waiting after every poll would hold the
        // terminal still while a controller polls a station that is not up.
        const bool poll = last_.size() == 1 && (last_[0].data & 0x1F) == 0x10;
        {
            std::lock_guard<std::mutex> g(mu_);
            if (reply_generation_ != generation_) return;   // that link is gone
            twx1::encode('R', msg, outbox_);
            // The first poll after an Activate Write counts too: the next queue
            // load may follow it at once (docs/twinax-link.md).
            const bool write = !last_.empty() && (last_[0].data & 0x1F) == 0x01;
            followup_ = write || (poll && after_write_) ? kWriteFollowupWait : poll ? kNoWait : kFollowupWait;
            after_write_ = write;
        }
        cv_.notify_all();
    }

    void log_exchange(const TwinaxMessage& msg) {
        // Idle polls (no exception, no key; busy or not) are left out: a
        // controller sends hundreds a second, and more while it waits for
        // a busy station.
        const bool poll = last_.size() == 1 && (last_[0].data & 0x1F) == 0x10;
        const bool quiet = poll && (msg.empty() || ((msg[0].data & 0x4E) == 0 && (msg.size() < 2 || msg[1].data == 0)));
        if (quiet) return;
        LOG_DEBUG("twinax", "remote: %s -> %s", format_twinax_message(last_).c_str(),
                  msg.empty() ? "no response" : format_twinax_message(msg).c_str());
        if (!capture_) return;
        // One line per exchange, whole: "M aa:dd ... R aa:dd ..." (hex).
        std::fputs("M", capture_);
        for (const TwinaxFrame& f : last_) std::fprintf(capture_, " %x:%02x", unsigned(f.address), unsigned(f.data));
        std::fputs(" R", capture_);
        for (const TwinaxFrame& f : msg) std::fprintf(capture_, " %x:%02x", unsigned(f.address), unsigned(f.data));
        std::fputc('\n', capture_);
        std::fflush(capture_);
    }

    // --- I/O thread ---------------------------------------------------------

    // Wait up to `d`; false once the host is going away.
    template <class Pred> bool wait(std::chrono::milliseconds d, Pred done) {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait_for(lk, d, [&] { return stop_ || done(); });
        return !stop_;
    }

    void run() {
        telnet::TcpSocket sock;
        twx1::Reader reader('M');
        bool warned = false;
        bool in_flight = false;   // an M is with the terminal; the R is not sent yet
        uint8_t buf[4096];
        auto drop = [&](const std::string& why) {
            LOG_WARN("twinax", "remote controller %s: %s", endpoint_name(host_, port_).c_str(), why.c_str());
            sock.close();
            reader.reset();
            in_flight = false;
            std::lock_guard<std::mutex> g(mu_);
            linked_ = false;
            has_message_ = false;
            outbox_.clear();
            ++generation_;
            error_ = why;
        };
        while (!stop_) {
            if (!sock.valid()) {
                std::string error;
                if (!sock.connect(host_, port_, error, &stop_, kConnectTimeoutMs)) {
                    if (stop_) break;
                    if (!warned) LOG_WARN("twinax", "remote controller %s: %s; retrying",
                                          endpoint_name(host_, port_).c_str(), error.c_str());
                    warned = true;
                    {
                        std::lock_guard<std::mutex> g(mu_);
                        error_ = error;
                    }
                    wait(kRetry, [] { return false; });
                    continue;
                }
                warned = false;
                if (!sock.send_all(twx1::kGreeting, twx1::kGreetingLen)) {
                    drop("cannot send the greeting");
                    continue;
                }
            }
            if (in_flight) {
                // Strictly alternating: nothing more comes until the R is out.
                std::vector<uint8_t> out;
                wait(std::chrono::milliseconds(kRecvSliceMs), [this] { return !outbox_.empty(); });
                {
                    std::lock_guard<std::mutex> g(mu_);
                    out.swap(outbox_);
                }
                if (out.empty()) continue;
                in_flight = false;
                if (!sock.send_all(out.data(), out.size())) drop("cannot send to the controller");
                continue;
            }
            TwinaxMessage msg;
            std::string error;
            const int r = reader.next(msg, error);
            if (r < 0) {
                drop(error);
                continue;
            }
            if (reader.greeted() && !linked_) {
                LOG_INFO("twinax", "remote controller %s: linked", sock.peer_name().c_str());
                std::lock_guard<std::mutex> g(mu_);
                linked_ = true;
                error_.clear();
            }
            if (r > 0) {
                {
                    std::lock_guard<std::mutex> g(mu_);
                    message_ = std::move(msg);
                    has_message_ = true;
                }
                in_flight = true;
                cv_.notify_all();
                continue;
            }
            const int n = sock.recv(buf, sizeof buf, kRecvSliceMs);
            if (n < 0) {
                drop("the controller closed the link");
                continue;
            }
            reader.feed(buf, size_t(n));
        }
    }

    const std::string host_;
    const uint16_t port_;
    const bool no_hold_ = std::getenv("EM34XX_TWX_NO_HOLD") != nullptr;
    std::FILE* capture_ = nullptr;
    std::thread io_;

    // Shared between the threads, under mu_.
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::atomic<bool> stop_{false};
    bool linked_ = false;          // greeted
    bool has_message_ = false;     // message_ waits for the terminal
    TwinaxMessage message_;
    std::vector<uint8_t> outbox_;  // the R records to send
    uint64_t generation_ = 0;      // counts dropped links: an answer for an older one is not sent
    std::chrono::milliseconds followup_ = kNoWait;   // an answer went out; the next message may follow at once
    std::string error_;

    // Emulation thread only.
    bool awaiting_reply_ = false;
    uint64_t reply_generation_ = 0;
    TwinaxMessage last_;
    bool after_write_ = false;   // the last message was an Activate Write
    uint64_t messages_ = 0, responses_ = 0;   // (read by describe(), under the machine lock)
    uint64_t now_ns_ = 0, last_message_ns_ = 0;
};

} // namespace

std::unique_ptr<TwinaxHost> make_remote_twinax_host(const std::string& host, uint16_t port, std::string& error) {
    if (host.empty() || port == 0) {
        error = "TWX1 needs the controller's HOST:PORT";
        return nullptr;
    }
    return std::make_unique<RemoteTwinaxHost>(host, port);
}

} // namespace em34xx
