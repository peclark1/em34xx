// SPDX-License-Identifier: GPL-3.0-or-later
// Connects a tn5250::DisplaySession (the 5250 data-stream engine,
// src/tn5250/session_api.hpp) to a station's DisplaySessionPort.
#pragma once

#include "host/twinax/wsc/session_port.hpp"
#include "machine/paste_feedback.hpp"
#include "tn5250/session_api.hpp"

namespace em34xx {
namespace wsc {

class Tn5250DisplayAdapter : public DisplaySessionPort {
public:
    explicit Tn5250DisplayAdapter(tn5250::DisplaySession& session) : session_(session) {}

    void pump() override { session_.pump(); }
    void device_ready(const StationIdentity& id) override { identity_ = id; ready_ = true; }
    void device_lost() override { ready_ = false; }
    uint64_t screen_generation() const override { return session_.generation(); }
    void screen_snapshot(ScreenState& out) const override;
    bool take_alarm() override { return session_.take_alarms() > 0; }
    void operator_action(const OperatorAction& action) override;
    void pointer_action(const PointerAction& action) override;

    bool device_ready() const { return ready_; }
    PasteFeedback paste_feedback() const {
        PasteFeedback f = paste_feedback_;
        f.inhibited = session_.indicators().input_inhibited;
        f.rows = session_.rows(); f.cols = session_.cols();
        f.cursor = session_.cursor_row() * f.cols + session_.cursor_col();
        f.host_epoch = session_.host_epoch();
        f.input_read_epoch = session_.input_read_epoch();
        f.input_read_pending = session_.input_read_pending();
        session_.paste_input_span(f.field_start, f.field_end);
        const auto field = session_.paste_field();
        f.form_start = field.start; f.form_end = field.end;
        f.form_next = field.next; f.form_newline = field.newline;
        f.form_tail = field.tail;
        return f;
    }
    const StationIdentity& identity() const { return identity_; }

private:
    tn5250::DisplaySession& session_;
    StationIdentity identity_;
    bool ready_ = false;
    PasteFeedback paste_feedback_;
};

// The WDLC-to-indicators byte for the engine's indicator state.
uint8_t indicator_bits(const tn5250::Indicators& ind);

} // namespace wsc
} // namespace em34xx
