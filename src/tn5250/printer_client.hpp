// SPDX-License-Identifier: GPL-3.0-or-later
// A TN5250 printer session (RFC 4777 sections 8-11): terminal type
// IBM-3812-1, the printer's NEW-ENVIRON variables, the startup response
// record, then print records of SCS data, each answered with Print Complete
// once the printer has taken it. A telnet::Connection carries it; the
// owner calls pump() from its own thread.
#pragma once

#include "telnet/connection.hpp"
#include "telnet/telnet.hpp"
#include "telnet/telnet_config.hpp"
#include "telnet/tls_trust.hpp"
#include "tn5250/client.hpp"
#include "tn5250/session_api.hpp"

#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace em34xx {
namespace tn5250 {

// NEW-ENVIRON / TERMINAL-TYPE of a printer session: IBM-3812-1, DEVNAME when
// configured, the message queue QSYSOPR in *LIBL, no host print transform
// (the terminal formats SCS itself), font 11, automatic cut sheet feed; cfg.env
// overrides or adds variables.
telnet::TelnetSettings printer_telnet_settings(const TelnetConfig& cfg);

class PrinterClient : public PrinterSession {
public:
    using TransportFactory = telnet::Connection::TransportFactory;
    // The host waits for Print Complete before it sends more, so little is
    // ever queued; the bound only stops a misbehaving host.
    static constexpr size_t kMaxQueuedBytes = telnet::Connection::kMaxQueuedBytes;

    explicit PrinterClient(TelnetConfig cfg, TransportFactory factory = nullptr);
    ~PrinterClient() override;
    PrinterClient(const PrinterClient&) = delete;
    PrinterClient& operator=(const PrinterClient&) = delete;

    void set_tls_trust_handler(telnet::TlsTrustHandler fn) { conn_.set_tls_trust_handler(std::move(fn)); }
    // False, with the reason, when the configuration or the environment it
    // would send is invalid, or the connection cannot start.
    bool start(std::string& error);
    void stop() { conn_.stop(); }
    // Ready once the host's startup response says the session started.
    ConnState state() const { return conn_.state(); }
    std::string last_error() const { return conn_.last_error(); }
    std::string device() const;   // the device the host assigned (startup response)

    // PrinterSession.
    void pump() override;
    bool take(PrintRecord& out) override;
    void complete() override;
    void reject(PrintError why) override;
    void intervention(uint8_t code) override;

private:
    bool record(const std::vector<uint8_t>& raw);   // on the I/O thread
    void send_print_complete();

    telnet::Connection conn_;
    mutable std::mutex mu_;
    std::string device_;          // under mu_

    // Owner's thread.
    std::deque<PrintRecord> ready_;
    bool outstanding_ = false;   // a record taken and not yet complete()
};

} // namespace tn5250
} // namespace em34xx
