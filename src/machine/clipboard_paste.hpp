// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "machine/paste_feedback.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string_view>
#include <utility>

namespace em34xx {

constexpr int kClipboardPasteIntervalMs = 40;
constexpr std::size_t kClipboardPasteMaxChars = 4096;
constexpr char kClipboardPasteError[] = "Paste accepts up to 4096 supported ASCII characters; embedded line breaks and tabs require a single TN5250 display. Use Paste Fields for text containing both tabs and line breaks. Caret (^) is unsupported.";
constexpr char kClipboardPasteStopped[] =
    "Paste stopped: input was not ready or a keystroke could not be confirmed. Some text may already have been typed. Check the field before retrying.";

struct PasteStroke {
    uint32_t hid = 0;
    bool shift = false;
    PasteAction action = PasteAction::Character;
};

// US keyboard positions; no terminal function keys or control characters.
constexpr PasteStroke paste_stroke(unsigned c) {
    if (c >= 'a' && c <= 'z') return {0x04u + c - 'a', false};
    if (c >= 'A' && c <= 'Z') return {0x04u + c - 'A', true};
    if (c == 0x60 || c == '~') return {0x35, c == '~'};
    // Shift+6 is EBCDIC 5F (logical not), not B0 (caret), in both
    // current US controller tables. Refuse rather than silently substitute.
    if (c < 0x20 || c > 0x7e || c == '^') return {};
    constexpr std::string_view digits = "1234567890", shifted = "!@#$%^&*()";
    auto i = digits.find(char(c));
    if (i != std::string_view::npos) return {0x1eu + uint32_t(i), false};
    i = shifted.find(char(c));
    if (i != std::string_view::npos) return {0x1eu + uint32_t(i), true};
    constexpr std::string_view plain = " -=[]\\;',./", upper = " _+{}|:\"<>?";
    constexpr uint32_t keys[] = {0x2c, 0x2d, 0x2e, 0x2f, 0x30, 0x31, 0x33, 0x34, 0x36, 0x37, 0x38};
    i = plain.find(char(c));
    if (i != std::string_view::npos) return {keys[i], false};
    i = upper.find(char(c));
    return i != std::string_view::npos ? PasteStroke{keys[i], true} : PasteStroke{};
}

enum class PasteMode { Auto, Field };

// Validated character and navigation queue. The machine owns scheduling; frontends retain
// focus checks and status notifications.
class ClipboardPaste {
public:
    template<class Char>
    bool start(std::basic_string_view<Char> text, PasteMode mode = PasteMode::Auto) {
        cancel();
        while (!text.empty() && (text.back() == '\r' || text.back() == '\n'))
            text.remove_suffix(1);
        if (text.size() > kClipboardPasteMaxChars) return false;
        // Validate the entire request before emitting any strokes. CRLF is
        // one New Line; lone CR and LF are also accepted. Trailing line
        // endings retain the original single-line paste behavior.
        std::deque<PasteStroke> parsed;
        for (size_t i = 0; i < text.size(); ++i) {
            const auto c = static_cast<unsigned>(text[i]);
            if (c == '\r' || c == '\n') {
                if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i;
                parsed.push_back({0, false, PasteAction::NewLine});
            } else if (c == '\t') {
                parsed.push_back({0x2b, false, PasteAction::Tab});
            } else {
                const auto stroke = paste_stroke(c);
                if (!stroke.hid) return false;
                parsed.push_back(stroke);
            }
        }
        bool newline = false, tab = false;
        for (const auto& s : parsed) {
            newline = newline || s.action == PasteAction::NewLine;
            tab = tab || s.action == PasteAction::Tab;
        }
        // Mixed tabs/newlines might be indented source. Never silently
        // route it into line-command fields; require explicit Paste Fields.
        if (mode == PasteMode::Auto && newline && tab) return false;
        block_ = mode == PasteMode::Auto && newline;
        pending_ = std::move(parsed);
        return true;
    }

    bool needs_navigation() const {
        for (const auto& s : pending_)
            if (s.action != PasteAction::Character) return true;
        return false;
    }
    bool needs_newline() const {
        for (const auto& s : pending_)
            if (s.action == PasteAction::NewLine) return true;
        return false;
    }
    // Machine resolves the physical key using the actual keyboard model.
    void resolve_newlines(uint32_t hid, bool shift) {
        for (auto& s : pending_)
            if (s.action == PasteAction::NewLine) { s.hid = hid; s.shift = shift; }
    }
    bool block() const { return block_; }
    bool empty() const { return pending_.empty(); }
    void cancel() { pending_.clear(); block_ = false; }
    std::optional<PasteStroke> peek() const {
        if (empty()) return std::nullopt;
        return pending_.front();
    }
    int line_remaining() const {
        int n = 0;
        for (const auto& s : pending_) {
            if (s.action != PasteAction::Character) break;
            ++n;
        }
        return n;
    }
    std::optional<PasteStroke> next() {
        if (empty()) return std::nullopt;
        const auto s = pending_.front();
        pending_.pop_front();
        return s;
    }

private:
    std::deque<PasteStroke> pending_;
    bool block_ = false;
};


enum class PasteStatus { Idle, Running, Complete, Failed };

// Shared, emulated-time scheduler. At most one stroke is outstanding on a
// feedback-capable link. Never retry a stroke whose outcome is uncertain.
class PasteFlow {
public:
    static constexpr uint64_t kTimeoutMs = 5000;
    static constexpr uint64_t kInitialQuietMs = 40;

    bool start(ClipboardPaste queue, uint64_t now, const PasteFeedback& feedback) {
        if (queue.needs_navigation() && !feedback.supported) return false;
        if (queue.block() && (feedback.cols <= 0 || feedback.rows <= 0)) return false;
        if (waiting_) {
            // Replace the remaining queue, but never discard the outstanding
            // stroke's acknowledgment or move the request to another session.
            if (!feedback.supported || !feedback.online || feedback.session != session_) return false;
            queue_ = std::move(queue);
            block_initialized_ = aligning_ = false;
            status_ = PasteStatus::Running;
            restart_ = true;
            return true;
        }
        restart_ = false;
        queue_ = std::move(queue);
        block_initialized_ = aligning_ = false;
        status_ = queue_.empty() ? PasteStatus::Complete : PasteStatus::Running;
        adaptive_ = feedback.supported;
        baseline_ = feedback.events;
        session_ = feedback.session;
        first_ = true;
        due_ = now + kInitialQuietMs;
        deadline_ = now + kTimeoutMs;
        return true;
    }

    PasteStatus status() const { return status_; }
    bool working() const { return status_ == PasteStatus::Running || waiting_; }
    bool adaptive() const { return adaptive_; }

    // Stop feeding immediately. Already-issued bytes cannot be recalled;
    // continue observing the outstanding stroke before allowing a new paste.
    void cancel() {
        queue_.cancel();
        status_ = PasteStatus::Idle;
        restart_ = false;
    }
    void abort() {
        if (status_ == PasteStatus::Running) status_ = PasteStatus::Failed;
        queue_.cancel();
        waiting_ = false;
        restart_ = false;
    }

    template<class Position, class Inject>
    void advance(uint64_t now, const PasteFeedback& f, bool keyboard_idle,
                 Position position, Inject inject) {
        if (!working()) return;
        if (adaptive_ && (!f.supported || !f.online || f.session != session_)) {
            abort();
            return;
        }
        if (status_ == PasteStatus::Running && queue_.block() && block_initialized_ &&
            (f.host_epoch != block_epoch_ || f.cols != block_cols_ || f.rows != block_rows_)) {
            // If a stroke is already outstanding, drain it before accepting
            // a replacement rather than abandoning its acknowledgment.
            if (waiting_) { queue_.cancel(); status_ = PasteStatus::Failed; restart_ = false; }
            else abort();
            if (!waiting_) return;
        }
        if (waiting_) {
            if (f.events != baseline_) {
                if (f.events != baseline_ + 1 || !f.accepted ||
                    f.position != expected_position_ || f.shift != expected_shift_ ||
                    f.action != expected_action_) {
                    abort();
                    return;
                }
                if (expected_cursor_min_ >= 0 && (f.cursor < expected_cursor_min_ ||
                    f.cursor > expected_cursor_max_)) { abort(); return; }
                // The character was accepted, but the synthetic Shift break
                // and any remaining keyboard bytes must also be consumed.
                if (keyboard_idle && f.modifiers_clear) {
                    waiting_ = false;
                    baseline_ = f.events;
                    if (status_ != PasteStatus::Running) return;
                    if (queue_.empty()) {
                        status_ = PasteStatus::Complete;
                        return;
                    }
                    due_ = now + (restart_ ? kInitialQuietMs : 0);
                    if (restart_) first_ = true;
                    restart_ = false;
                    deadline_ = now + kTimeoutMs;
                }
            }
            if (waiting_) {
                if (now >= deadline_) abort();
                return;
            }
        }
        if (status_ != PasteStatus::Running) return;
        if (adaptive_) {
            // Do not continue into a new host screen after input locks.
            // Waiting for an already-issued stroke is handled above.
            if (f.inhibited || now >= deadline_) {
                abort();
                return;
            }
            // Drain any preceding manual input before the first stroke.
            if (f.events != baseline_) {
                if (!first_) { abort(); return; }
                baseline_ = f.events;
                due_ = now + kInitialQuietMs;
            }
            if (now < due_ || !keyboard_idle || !f.modifiers_clear) return;
        } else if (now < due_) {
            return;
        }

        expected_cursor_min_ = expected_cursor_max_ = -1;
        const auto stroke = queue_.block() ? block_stroke(f) : queue_.next();
        if (!stroke) {
            if (status_ == PasteStatus::Running) status_ = PasteStatus::Complete;
            return;
        }
        if (adaptive_) {
            expected_position_ = position(stroke->hid);
            expected_shift_ = stroke->shift;
            expected_action_ = stroke->action;
            if (!expected_position_) { abort(); return; }
        }
        if (!inject(*stroke)) { abort(); return; }
        first_ = false;
        if (adaptive_) {
            baseline_ = f.events;
            waiting_ = true;
            deadline_ = now + kTimeoutMs;
        } else {
            due_ = now + kClipboardPasteIntervalMs;
            if (queue_.empty()) status_ = PasteStatus::Complete;
        }
    }

private:
    // Translate logical lines to confirmed cursor strokes. Never write into
    // another field simply because terminal auto-advance landed there.
    std::optional<PasteStroke> block_stroke(const PasteFeedback& f) {
        auto fail = [&]() -> std::optional<PasteStroke> { abort(); return std::nullopt; };
        if (f.cols <= 0 || f.rows <= 0 || f.cursor < 0 || f.cursor >= f.rows * f.cols)
            return fail();
        if (!block_initialized_) {
            if (f.field_start < 0 || f.cursor < f.field_start || f.cursor >= f.field_end)
                return fail();
            block_initialized_ = true;
            block_epoch_ = f.host_epoch;
            block_rows_ = f.rows;
            block_cols_ = f.cols;
            block_row_ = f.cursor / f.cols;
            block_margin_ = block_col_ = f.cursor % f.cols;
            block_initial_field_ = f.field_start;
            block_field_col_ = f.field_start % f.cols;
        }
        for (;;) {
            const auto next = queue_.peek();
            if (!next) return std::nullopt;
            if (aligning_) {
                const int row = f.cursor / f.cols, col = f.cursor % f.cols;
                if (row > block_row_) return fail();
                // Return to the left margin before moving down. If a
                // restricted cursor skips cells, accept only progress
                // toward the exact target, never a wrap or overshoot.
                if (col != block_margin_) {
                    const bool left = col > block_margin_;
                    expected_cursor_min_ = row * f.cols + (left ? block_margin_ : col + 1);
                    expected_cursor_max_ = row * f.cols + (left ? col - 1 : block_margin_);
                    return PasteStroke{left ? 0x50u : 0x4fu, false,
                                       left ? PasteAction::Left : PasteAction::Right};
                }
                if (row < block_row_) {
                    expected_cursor_min_ = (row + 1) * f.cols;
                    expected_cursor_max_ = expected_cursor_min_ + f.cols - 1;
                    return PasteStroke{0x51, false, PasteAction::Down};
                }
                aligning_ = false;
            }
            if (next->action == PasteAction::NewLine) {
                if (++block_row_ >= f.rows) return fail();
                queue_.next();
                block_col_ = block_margin_;
                aligning_ = true;
                continue;
            }
            const int target = block_row_ * f.cols + block_col_;
            const int remaining = queue_.line_remaining();
            // A line must fit in one visible, non-auto-enter input field
            // and one screen row. Also require the same field alignment as
            // the first row (or the same multi-row field).
            if (next->action != PasteAction::Character || f.cursor != target ||
                f.field_start < 0 || target < f.field_start || target >= f.field_end ||
                (f.field_start != block_initial_field_ &&
                 (f.field_start / f.cols != block_row_ || f.field_start % f.cols != block_field_col_)) ||
                remaining <= 0 || remaining > f.cols - block_col_ ||
                remaining > f.field_end - target)
                return fail();
            ++block_col_;
            return queue_.next();
        }
    }

    ClipboardPaste queue_;
    PasteStatus status_ = PasteStatus::Idle;
    bool adaptive_ = false, waiting_ = false, first_ = true, restart_ = false;
    uint64_t session_ = 0, baseline_ = 0, due_ = 0, deadline_ = 0;
    uint8_t expected_position_ = 0;
    bool expected_shift_ = false;
    PasteAction expected_action_ = PasteAction::Character;
    bool block_initialized_ = false, aligning_ = false;
    uint64_t block_epoch_ = 0;
    int block_rows_ = 0, block_cols_ = 0, block_row_ = 0, block_col_ = 0;
    int block_margin_ = 0, block_initial_field_ = -1, block_field_col_ = 0;
    int expected_cursor_min_ = -1, expected_cursor_max_ = -1;
};

} // namespace em34xx
