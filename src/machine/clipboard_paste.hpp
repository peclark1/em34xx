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
constexpr char kClipboardPasteError[] = "Paste needs a single line of up to 4096 supported printable ASCII characters. The caret (^) is not supported by the current US keyboard mapping.";
constexpr char kClipboardPasteStopped[] =
    "Paste stopped: input was not ready or a character could not be confirmed. Some text may already have been typed. Check the field before retrying.";

struct PasteStroke {
    uint32_t hid = 0;
    bool shift = false;
    PasteAction action = PasteAction::Data;
};

constexpr char kClipboardBlockError[] =
    "Text block paste needs up to 4096 supported US ASCII characters, line breaks and tabs. "
    "Use a single-display TN5250 session with editable fields; Enter is never synthesized.";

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

// Validated character queue. The machine owns scheduling; frontends retain
// focus checks and status notifications.
class ClipboardPaste {
public:
    template<class Char>
    bool start(std::basic_string_view<Char> text, bool block = false) {
        cancel();
        while (!text.empty() && (text.back() == '\r' || text.back() == '\n'))
            text.remove_suffix(1);
        if (text.size() > kClipboardPasteMaxChars) return false;
        std::deque<PasteStroke> parsed;
        for (size_t i = 0; i < text.size(); ++i) {
            const unsigned c = static_cast<unsigned>(text[i]);
            if (block && (c == '\r' || c == '\n')) {
                if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i;
                parsed.push_back({0, false, PasteAction::NewLine});
            } else if (block && c == '\t') {
                parsed.push_back({0, false, PasteAction::Tab});
            } else {
                const auto s = paste_stroke(c);
                if (!s.hid) return false;
                parsed.push_back(s);
            }
        }
        pending_ = std::move(parsed);
        block_ = block;
        return true;
    }

    bool empty() const { return pending_.empty(); }
    bool block() const { return block_; }
    void cancel() { pending_.clear(); block_ = false; }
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
        if (queue.block() && (!feedback.supported || !feedback.online ||
                              feedback.inhibited || feedback.block_room < 0 ||
                              feedback.keyboard == PasteKeyboard::Unknown)) return false;
        // Do not replace a block or start one until a pending stroke drains.
        if (waiting_ && (block_ || queue.block())) return false;
        if (waiting_) {
            // Replace the remaining queue, but never discard the outstanding
            // stroke's acknowledgment or move the request to another session.
            if (!feedback.supported || !feedback.online || feedback.session != session_) return false;
            queue_ = std::move(queue);
            status_ = PasteStatus::Running;
            restart_ = true;
            return true;
        }
        restart_ = false;
        block_ = queue.block();
        host_records_ = feedback.host_records;
        queue_ = std::move(queue);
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
        if (block_ && status_ == PasteStatus::Running &&
            (f.host_records != host_records_ || f.inhibited)) {
            abort();
            return;
        }
        if (waiting_) {
            if (f.events != baseline_) {
                if (f.events != baseline_ + 1 || !f.accepted ||
                    f.position != expected_position_ || f.shift != expected_shift_ ||
                    f.action != expected_action_) {
                    abort();
                    return;
                }
                if (block_ && status_ == PasteStatus::Running) {
                    // Refuse cursor wrap, unexpected moves and row skips for data.
                    const bool moved = expected_action_ == PasteAction::Data
                        ? f.cursor == before_cursor_ + 1
                        : f.cursor > before_cursor_ &&
                          (expected_action_ != PasteAction::NewLine ||
                           (f.cols > 0 && f.cursor / f.cols > before_cursor_ / f.cols));
                    if (!moved) { abort(); return; }
                }
                // The stroke was accepted, but the synthetic Shift break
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

        auto stroke = queue_.next();
        if (!stroke) { status_ = PasteStatus::Complete; return; }
        if (block_) {
            if (f.block_room < 0 || f.cursor < 0 || f.cols <= 0 ||
                f.keyboard == PasteKeyboard::Unknown) { abort(); return; }
            before_cursor_ = f.cursor;
            switch (stroke->action) {
            case PasteAction::Data:
                if (f.block_room == 0) { abort(); return; }
                break;
            case PasteAction::Tab:
                stroke->hid = 0x2b;  // Field Advance on both keyboard layouts
                break;
            case PasteAction::NewLine:
                // Physical terminal keys, independent of the desktop keymap.
                stroke->hid = f.keyboard == PasteKeyboard::Enhanced ? 0x28 : 0x4c;
                stroke->shift = f.keyboard == PasteKeyboard::Enhanced;
                break;
            default: abort(); return;
            }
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
    ClipboardPaste queue_;
    PasteStatus status_ = PasteStatus::Idle;
    bool adaptive_ = false, waiting_ = false, first_ = true, restart_ = false;
    uint64_t session_ = 0, baseline_ = 0, due_ = 0, deadline_ = 0;
    bool block_ = false;
    uint64_t host_records_ = 0;
    int before_cursor_ = -1;
    PasteAction expected_action_ = PasteAction::Data;
    uint8_t expected_position_ = 0;
    bool expected_shift_ = false;
};

} // namespace em34xx
