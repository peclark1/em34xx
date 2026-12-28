// SPDX-License-Identifier: GPL-3.0-or-later
#include "machine/machine.hpp"

#include "machine/model_info.hpp"
#include "util/log.hpp"
#include "util/strings.hpp"

#include <algorithm>

namespace em34xx {

const char* stop_reason_name(StopEvent::Reason r) {
    switch (r) {
    case StopEvent::Reason::None: return "running";
    case StopEvent::Reason::User: return "stopped";
    case StopEvent::Reason::Breakpoint: return "breakpoint";
    case StopEvent::Reason::Watchpoint: return "watchpoint";
    case StopEvent::Reason::BusFault: return "bus fault";
    case StopEvent::Reason::StepDone: return "step";
    case StopEvent::Reason::Reset: return "reset";
    }
    return "?";
}

Machine::Machine(const ModelInfo& model)
    : model_(model),
      bus_(model.address_bits),
      cpu_(make_cpu(bus_, model.cpu)),
      bp_bitmap_((size_t(bus_.address_mask()) + 1) / 8, 0),
      line_(model.line),
      line_host_(make_null_line_host(model.line)) {}

Machine::~Machine() = default;

Device* Machine::find_device(const std::string& name) const {
    for (const auto& d : devices_)
        if (d->name() == name) return d.get();
    return nullptr;
}

void Machine::reset() {
    stop_paste_for_reset();
    bus_.reset_devices();
    bus_.clear_stop();
    for (auto& d : devices_) d->reset();
    cpu_->reset();
    power_cycle_pending_ = false;
    display_dirty_ = true;
    ++reset_count_;
    // The controller on the line: the sessions this run of the terminal
    // used are over.
    if (line_host_) line_host_->terminal_reset();
}

bool Machine::flush_nonvolatile(std::string& error) {
    bool ok = true;
    for (auto& d : devices_) {
        std::string e;
        if (!d->flush_nonvolatile(e)) {
            ok = false;
            if (!error.empty()) error += "; ";
            error += e;
        }
    }
    return ok;
}

bool Machine::take_display_change() {
    const uint64_t writes = bus_.observed_writes();
    const uint64_t phase = display_ ? display_->animation_phase() : 0;
    const bool changed = display_dirty_ || writes != seen_display_writes_ || phase != seen_animation_phase_;
    display_dirty_ = false;
    seen_display_writes_ = writes;
    seen_animation_phase_ = phase;
    return changed;
}

bool Machine::breakpoint_hit(uint32_t pc, int& id) {
    if (!(bp_bitmap_[pc >> 3] & (1u << (pc & 7)))) return false;
    for (const Breakpoint& b : breakpoints_) {
        if (b.address == pc) { id = b.id; return true; }
    }
    return false;
}

StopEvent Machine::run(uint64_t max_instructions, const std::atomic<bool>& user_stop,
                       bool skip_initial_breakpoint) {
    StopEvent ev;
    const bool have_devices = !devices_.empty();
    for (uint64_t n = 0; n < max_instructions; ++n) {
        const uint32_t pc = cpu_->pc_linear();
        if (user_stop.load(std::memory_order_relaxed)) {
            ev.reason = StopEvent::Reason::User;
            ev.pc = pc;
            return ev;
        }
        int bp_id = 0;
        if ((n > 0 || !skip_initial_breakpoint) && !breakpoints_.empty() && breakpoint_hit(pc, bp_id)) {
            ev.reason = StopEvent::Reason::Breakpoint;
            ev.pc = pc;
            ev.id = bp_id;
            // Temporary breakpoints are removed when hit.
            auto it = std::find_if(breakpoints_.begin(), breakpoints_.end(),
                                   [&](const Breakpoint& b) { return b.id == bp_id; });
            if (it != breakpoints_.end() && it->temporary) remove_breakpoint(bp_id);
            return ev;
        }

        if (trace_hook) trace_hook(*this);
        bus_.set_pc_context(pc);
        if (InterruptController* ic = bus_.interrupt_controller()) cpu_->set_intr(ic->intr_asserted());
        const uint32_t cycles = cpu_->step();
        if (have_devices)
            for (auto& d : devices_) d->tick(cycles);
        if (power_cycle_pending_) {
            power_cycle_pending_ = false;
            reset();
        }
        if ((n & 255u) == 0) {
            if (qcmd_active()) tick_qcmd();
            else if (paste_flow_.working()) tick_paste();
        }

        if (bus_.stop_pending()) {
            const BusStop s = bus_.stop_info();
            bus_.clear_stop();
            ev.pc = cpu_->pc_linear();
            ev.detail = format("%s (instruction at %06x)", s.describe().c_str(), pc);
            if (s.cause == BusStop::Cause::Watchpoint) {
                ev.reason = StopEvent::Reason::Watchpoint;
                ev.id = s.watch_id;
                ev.data_address = s.address;
                ev.data_write = s.write;
            } else {
                ev.reason = StopEvent::Reason::BusFault;
            }
            return ev;
        }
    }
    ev.reason = StopEvent::Reason::None;
    ev.pc = cpu_->pc_linear();
    return ev;
}

int Machine::add_breakpoint(uint32_t linear, bool temporary) {
    linear &= bus_.address_mask();
    Breakpoint b;
    b.id = next_bp_id_++;
    b.address = linear;
    b.temporary = temporary;
    breakpoints_.push_back(b);
    bp_bitmap_[linear >> 3] = uint8_t(bp_bitmap_[linear >> 3] | (1u << (linear & 7)));
    return b.id;
}

bool Machine::remove_breakpoint(int id) {
    auto it = std::find_if(breakpoints_.begin(), breakpoints_.end(), [&](const Breakpoint& b) { return b.id == id; });
    if (it == breakpoints_.end()) return false;
    const uint32_t addr = it->address;
    breakpoints_.erase(it);
    const bool still = std::any_of(breakpoints_.begin(), breakpoints_.end(),
                                   [&](const Breakpoint& b) { return b.address == addr; });
    if (!still) bp_bitmap_[addr >> 3] = uint8_t(bp_bitmap_[addr >> 3] & ~(1u << (addr & 7)));
    return true;
}

bool Machine::remove_breakpoint_at(uint32_t linear) {
    bool any = false;
    for (;;) {
        auto it = std::find_if(breakpoints_.begin(), breakpoints_.end(),
                               [&](const Breakpoint& b) { return b.address == linear; });
        if (it == breakpoints_.end()) break;
        remove_breakpoint(it->id);
        any = true;
    }
    return any;
}

void Machine::clear_breakpoints() {
    breakpoints_.clear();
    std::fill(bp_bitmap_.begin(), bp_bitmap_.end(), uint8_t(0));
}

void Machine::render(Framebuffer& fb) {
    (display_ ? display_ : &fallback_display_)->render(fb);
}

ScreenText Machine::screen_text() const {
    return display_ ? display_->screen_text() : ScreenText{};
}

void Machine::key_event(const HostKeyEvent& ev) {
    if (ev.pressed && qcmd_dispatching()) cancel_qcmd();
    if (ev.pressed && paste_flow_.working()) cancel_paste();
    (keyboard_ ? keyboard_ : &fallback_keyboard_)->host_key(ev);
}

void Machine::AudioForwarder::send(SoundEvent::Kind kind, unsigned level) {
    if (!target) return;
    const uint64_t hz = std::max<uint64_t>(1, machine.model_.clock_hz);
    const uint64_t cycles = machine.cpu_->cycles();
    SoundEvent e;
    e.kind = kind;
    e.level = uint8_t(std::min(level, 127u));
    e.time_us = cycles / hz * 1000000 + cycles % hz * 1000000 / hz;
    target->sound(e);
}

uint64_t Machine::paste_time_ms() const {
    return cpu_->cycles() / std::max<uint64_t>(1, model_.clock_hz / 1000);
}

bool Machine::start_paste(ClipboardPaste queue) {
    if (qcmd_active()) return false;
    const auto feedback = line_host_->paste_feedback();
    if (queue.needs_navigation() && (!feedback.supported || !feedback.online)) return false;
    if (queue.needs_newline() && !queue.block()) {
        uint32_t hid = 0;
        bool shift = false;
        if (!keyboard_ || !keyboard_->paste_newline(hid, shift)) return false;
        queue.resolve_newlines(hid, shift);
    }
    if (!paste_flow_.start(std::move(queue), paste_time_ms(), feedback)) return false;
    LOG_DEBUG("paste", "paste started: %s", paste_flow_.adaptive() ? "adaptive" : "timed fallback");
    return true;
}

void Machine::cancel_paste() {
    paste_flow_.cancel();
}

void Machine::stop_paste_for_reset() {
    cancel_qcmd();
    paste_flow_.abort();
}

void Machine::tick_paste() {
    if (!paste_flow_.working()) return;
    const auto feedback = paste_flow_.adaptive() ? line_host_->paste_feedback() : PasteFeedback{};
    const auto old = paste_flow_.status();
    paste_flow_.advance(paste_time_ms(), feedback, keyboard_ && keyboard_->paste_idle(),
        [this](uint32_t hid) { return keyboard_ ? keyboard_->paste_position(hid) : uint8_t(0); },
        [this](PasteStroke s) { return paste_key(s.hid, s.shift); });
    if (paste_flow_.status() != old)
        LOG_DEBUG("paste", "paste state=%u", unsigned(paste_flow_.status()));
}

bool Machine::qcmd_active() const {
    const auto s = qcmd_.state();
    return s == QcmdState::Ready || s == QcmdState::Typing ||
        s == QcmdState::EnterPending || s == QcmdState::Waiting || s == QcmdState::Paused;
}

bool Machine::qcmd_dispatching() const {
    return qcmd_.dispatching();
}

bool Machine::start_qcmd(std::string_view text) {
    if (qcmd_active() || paste_flow_.working() || !keyboard_ ||
        !keyboard_->paste_idle() || keyboard_->paste_position(0xe4) != 0x58) return false;
    QcmdPanel panel;
    if (!line_host_->qcmd_panel(panel)) return false;
    const auto f = line_host_->paste_feedback();
    if (!qcmd_.start(text, qcmd_observation(panel, f), paste_time_ms())) return false;
    qcmd_before_ = {};
    qcmd_tick_due_ = 0;
    return true;
}

// Read-only frontend queries. The resume action itself revalidates all
// conditions under the machine lock; a displayed enabled button is not
// authorization to type into a changed screen.
bool Machine::can_resume_qcmd() const {
    if (qcmd_.state() != QcmdState::Paused || paste_flow_.working() ||
        !keyboard_ || !keyboard_->paste_idle()) return false;
    QcmdPanel panel;
    if (!line_host_->qcmd_panel(panel)) return false;
    return qcmd_.can_resume(qcmd_observation(panel, line_host_->paste_feedback()));
}

std::string Machine::qcmd_pause_detail() const {
    if (qcmd_.state() != QcmdState::Paused || qcmd_.index() >= qcmd_.commands().size()) return {};
    QcmdPanel panel;
    if (!line_host_->qcmd_panel(panel)) return {};
    if (panel.inquiry) return "Operator inquiry requires a reply. Respond on the terminal.";
    const auto r = classify_qcmd_history(qcmd_before_, panel, qcmd_.commands()[qcmd_.index()]);
    if (!r.matched) return {};
    std::string detail;
    // Do not redisplay operator replies or potentially sensitive reply text.
    if (r.operator_reply) return "Operator reply recorded; review the terminal history.";
    for (const auto& message : r.messages) {
        if (!detail.empty()) detail += '\n';
        detail += message;
    }
    return detail;
}

bool Machine::resume_qcmd() {
    if (paste_flow_.working() || !keyboard_ || !keyboard_->paste_idle()) return false;
    QcmdPanel panel;
    if (!line_host_->qcmd_panel(panel)) return false;
    const auto f = line_host_->paste_feedback();
    if (!qcmd_.resume(qcmd_observation(panel, f), paste_time_ms())) return false;
    qcmd_tick_due_ = 0;
    return true;
}

void Machine::interrupt_qcmd() {
    if (qcmd_.dispatching()) cancel_qcmd();
}

void Machine::cancel_qcmd() {
    if (!qcmd_active()) return;
    qcmd_.cancel();
    paste_flow_.cancel();
    qcmd_before_ = {};
}

void Machine::tick_qcmd() {
    const auto now = paste_time_ms();
    if (now < qcmd_tick_due_) return;
    qcmd_tick_due_ = now + 5;
    const auto f = line_host_->paste_feedback();
    QcmdPanel panel;
    line_host_->qcmd_panel(panel);
    const auto state = qcmd_.state();
    QcmdResult result = QcmdResult::Unknown;
    if ((state == QcmdState::Waiting || state == QcmdState::EnterPending) &&
        panel.recognized && qcmd_.index() < qcmd_.commands().size())
        result = classify_qcmd_history(qcmd_before_, panel, qcmd_.commands()[qcmd_.index()]).result;
    auto o = qcmd_observation(panel, f, result);
    if (state == QcmdState::Typing) {
        const auto ps = paste_flow_.status();
        o.typing_complete = ps == PasteStatus::Complete && keyboard_ && keyboard_->paste_idle();
        o.typing_failed = ps == PasteStatus::Failed || ps == PasteStatus::Idle;
        const auto& cmd = qcmd_.commands()[qcmd_.index()];
        if (panel.command.size() > cmd.size() ||
            cmd.compare(0, panel.command.size(), panel.command) != 0 ||
            f.cursor < panel.start || f.cursor > panel.start + int(cmd.size()))
            o.typing_failed = true;
    }
    const auto action = qcmd_.advance(o, now);
    if (qcmd_.state() == QcmdState::Stopped) {
        paste_flow_.cancel();
        qcmd_before_ = {};
        return;
    }
    if (qcmd_.state() == QcmdState::Complete) {
        qcmd_before_ = {};
        return;
    }
    if (action == QcmdAction::TypeCommand) {
        qcmd_before_ = std::move(panel);
        ClipboardPaste queue;
        if (!queue.start(std::string_view(qcmd_.commands()[qcmd_.index()])) ||
            !paste_flow_.start(std::move(queue), now, f)) cancel_qcmd();
    } else if (action == QcmdAction::SubmitEnter) {
        // Physical terminal Enter (set-3 58), not Field Exit (set-3 5A).
        if (!keyboard_ || !keyboard_->paste_idle() ||
            keyboard_->paste_position(0xe4) != 0x58 ||
            !paste_key(0xe4, false)) cancel_qcmd();
    } else if (qcmd_.state() == QcmdState::Typing) {
        tick_paste();
    }
}

bool Machine::paste_key(uint32_t hid, bool shift) {
    return keyboard_ && keyboard_->paste_key(hid, shift);
}

bool Machine::terminal_key(const std::string& function, bool pressed) {
    if (pressed && qcmd_dispatching()) cancel_qcmd();
    if (pressed && paste_flow_.working()) cancel_paste();
    return keyboard_ && keyboard_->terminal_key(function, pressed);
}

bool Machine::set_keymap(const std::string& spec, std::string& error) {
    if (!keyboard_) {
        error = "this model has no keyboard";
        return false;
    }
    if (!keyboard_->set_host_keymap(spec, options_.shift_fkeys, error)) return false;
    options_.keymap = spec;
    return true;
}

// ---------------------------------------------------------------------------

void PlaceholderDisplay::render(Framebuffer& fb) {
    if (fb.width != width_ || fb.height != height_) fb.resize(width_, height_);
    // A dim checkerboard: clearly "no display model", not a blank screen.
    for (int y = 0; y < height_; ++y) {
        uint32_t* row = fb.row(y);
        for (int x = 0; x < width_; ++x) {
            const bool check = ((x / 16) + (y / 16)) & 1;
            row[x] = check ? 0xFF203040u : 0xFF101820u;
        }
    }
}

void LoggingKeyboard::host_key(const HostKeyEvent& ev) {
    LOG_DEBUG("kbd", "host key %s (usage %u) %s; no keyboard hardware modelled", ev.name.c_str(),
              ev.hid_usage, ev.pressed ? "down" : "up");
}

} // namespace em34xx
