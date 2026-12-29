// SPDX-License-Identifier: GPL-3.0-or-later
// The virtual workstation controller on its own, without a TN5250 session:
// `--twinax-host wsc`. The controller discovers, identifies and polls every
// configured station, exactly as in the TN5250 bridge; display stations get
// a built-in local screen instead of a host session. It shows a blank screen
// with the keyboard unlocked and echoes typed characters, so the terminal
// can be brought on line and exercised without an IBM i system.
#pragma once

#include "host/host_config.hpp"
#include "host/twinax/twinax_link.hpp"
#include "host/twinax/wsc/link_scheduler.hpp"
#include "host/twinax/wsc/session_port.hpp"

#include <deque>
#include <memory>
#include <string>
#include <vector>

namespace em34xx {
namespace wsc {

// A local display session: blank 24x80 screen, keyboard not inhibited,
// characters typed by the operator are shown at the cursor.
class LocalDisplayPort : public DisplaySessionPort {
public:
    void device_ready(const StationIdentity& id) override;
    void device_lost() override { ready_ = false; }
    uint64_t screen_generation() const override { return generation_; }
    void screen_snapshot(ScreenState& out) const override { out = screen_; }
    bool take_alarm() override { return false; }
    void operator_action(const OperatorAction& action) override;
    void pointer_action(const PointerAction& action) override;

    bool ready() const { return ready_; }
    const ScreenState& screen() const { return screen_; }

private:
    void put(uint8_t ebcdic);
    void move(int delta);

    ScreenState screen_ = blank_screen();
    uint64_t generation_ = 1;
    bool ready_ = false;

    static ScreenState blank_screen();
};

// A local printer session: prints the SCS data queued with queue() (the
// monitor's `twinax print`), each queued file as one job, and logs the
// printer's status changes.
class LocalPrinterPort : public PrinterSessionPort {
public:
    LocalPrinterPort(unsigned address, PrintJobEnd job_end) : address_(address), job_end_(std::move(job_end)) {}
    void queue(std::vector<uint8_t> scs) { queue_.push_back(std::move(scs)); }
    void device_ready(const StationIdentity& id) override;
    void device_lost() override {
        watch_.reset();
        in_job_ = false;
    }
    bool next_print_data(std::vector<uint8_t>& scs) override;
    void data_delivered() override { watch_.delivered(); }
    void printer_status(uint8_t byte2) override;
    // The rest of the job is dropped; it ends when the cleared printer
    // reports print complete. A Cancel between jobs ends none.
    void print_error(uint8_t) override {
        if (in_job_) watch_.delivered();
    }

private:
    unsigned address_;
    PrintJobEnd job_end_;
    std::deque<std::vector<uint8_t>> queue_;
    PrintCompleteWatch watch_;
    int status_ = -1;
    bool in_job_ = false;   // a queued file has gone to the printer and is not printed yet
};

// LinkScheduler that owns a LocalDisplayPort for each display station and
// a LocalPrinterPort for each printer station.
class LocalController : public LinkScheduler {
public:
    LocalController(const std::vector<StationConfig>& stations, const WscTiming& timing = WscTiming(),
                    PrintJobEnd print_job_end = nullptr);
    std::string describe() const override;
    // Queue SCS data for the printer station at `address`; false if there is none.
    bool queue_print(uint8_t address, std::vector<uint8_t> scs);

private:
    std::vector<std::unique_ptr<LocalDisplayPort>> ports_;
    std::vector<std::pair<uint8_t, std::unique_ptr<LocalPrinterPort>>> printers_;
};

std::unique_ptr<TwinaxHost> make_local_controller(const TwinaxConfig& twinax, std::string& error,
                                                  PrintJobEnd print_job_end = nullptr);

} // namespace wsc
} // namespace em34xx
