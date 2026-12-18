// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "machine/clipboard_paste.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace em34xx {

// Host-independent command queue. The caller must supply a validated QCMD
// or ISPF observation from the same emulation-thread snapshot as PasteFeedback.
// This header never generates keycodes; Machine dispatches explicit actions.
enum class QcmdResult { Unknown, Success, Failure };
enum class QcmdState { Idle, Ready, Typing, EnterPending, Waiting, Paused, Complete, Stopped };
enum class QcmdAction { None, TypeCommand, SubmitEnter };
enum class QcmdEntry { Queued, Typing, Typed, SubmissionUnknown, Submitted, Returned, Failed };

struct QcmdObservation {
    PasteFeedback input;
    bool recognized = false; // validated command-panel layout
    int request_level = -1;
    int command_start = -1, command_end = -1; // exclusive
    int command_limit = 0; // optional validated maximum; 0 means field capacity minus one
    std::string_view command_text; // visible field, decoded without trailing padding
    QcmdResult result = QcmdResult::Unknown; // classifier for THIS response only
    bool typing_complete = false; // scheduler finished this request successfully
    bool typing_failed = false;
    bool ispf = false;
};

inline bool parse_qcmd_commands(std::string_view text, std::vector<std::string>& out) {
    out.clear();
    if (text.size() > 65536) return false;
    std::vector<std::string> parsed;
    while (!text.empty()) {
        const auto end = text.find_first_of("\r\n");
        auto line = text.substr(0, end);
        if (end == std::string_view::npos) text = {};
        else {
            const bool crlf = text[end] == '\r' && end + 1 < text.size() && text[end + 1] == '\n';
            text.remove_prefix(end + (crlf ? 2 : 1));
        }
        if (line.find_first_not_of(' ') == std::string_view::npos) continue;
        if (line.front() == ' ' || line.back() == ' ') return false;
        if (line.size() > kClipboardPasteMaxChars || parsed.size() >= 128) return false;
        for (unsigned char c : line) if (!paste_stroke(c).hid) return false;
        // Preserve text and case. A future preview must show exactly this.
        parsed.emplace_back(line);
    }
    if (parsed.empty()) return false;
    out = std::move(parsed);
    return true;
}

class QcmdQueue {
public:
    static constexpr uint64_t kAckMs = 5000;
    static constexpr uint64_t kDefaultTimeoutMs = 300000;

    // An explicit Run action must precede start. No command is typed here.
    bool start(std::string_view text, const QcmdObservation& o, uint64_t now,
               uint64_t timeout = kDefaultTimeoutMs) {
        if (state_ != QcmdState::Idle && state_ != QcmdState::Complete &&
            state_ != QcmdState::Stopped) return false;
        std::vector<std::string> parsed;
        if (!parse_qcmd_commands(text, parsed) || !empty_ready(o) || !timeout ||
            !fits(o, parsed.front())) return false;
        for (const auto& command : parsed) if (!fits(o, command)) return false;
        commands_ = std::move(parsed);
        entries_.assign(commands_.size(), QcmdEntry::Queued);
        index_ = 0;
        session_ = o.input.session;
        level_ = o.request_level;
        ispf_ = o.ispf;
        timeout_ = timeout;
        state_ = QcmdState::Ready;
        reason_ = "";
        resume_allowed_ = false;
        arm(o, now);
        return true;
    }

    QcmdState state() const { return state_; }
    // Incidental UI/manual input interruptions stop dispatch, but must not
    // discard an already paused queue awaiting explicit operator recovery.
    bool dispatching() const {
        return state_ == QcmdState::Ready || state_ == QcmdState::Typing ||
            state_ == QcmdState::EnterPending || state_ == QcmdState::Waiting;
    }
    size_t index() const { return index_; }
    const std::vector<std::string>& commands() const { return commands_; }
    const std::vector<QcmdEntry>& entries() const { return entries_; }
    const char* reason() const { return reason_; }

    // The caller executes each returned action at most once, synchronously
    // with this observation. A failed dispatch calls cancel(), never retries.
    QcmdAction advance(const QcmdObservation& o, uint64_t now) {
        if (state_ == QcmdState::Idle || state_ == QcmdState::Complete ||
            state_ == QcmdState::Stopped) return QcmdAction::None;
        const auto& f = o.input;
        if (!f.supported || !f.online || f.session != session_) {
            stop("session changed or disconnected");
            return QcmdAction::None;
        }
        if (state_ == QcmdState::Paused) return QcmdAction::None;
        if (state_ == QcmdState::Ready) {
            if (!empty_ready(o) || o.ispf != ispf_ || o.request_level != level_ ||
                f.host_epoch != host_epoch_ || f.events != events_ ||
                f.input_read_epoch != read_epoch_ ||
                !fits(o, commands_[index_])) {
                stop("command panel is no longer ready or command is too long");
                return QcmdAction::None;
            }
            start_ = o.command_start;
            end_ = o.command_end;
            entries_[index_] = QcmdEntry::Typing;
            state_ = QcmdState::Typing;
            since_ = now;
            return QcmdAction::TypeCommand;
        }
        if (state_ == QcmdState::Typing) {
            if (o.typing_failed || f.inhibited || !same_field(o) ||
                f.host_epoch != host_epoch_ || f.input_read_epoch != read_epoch_ ||
                !f.input_read_pending || now - since_ >= timeout_) {
                stop("typing interrupted; inspect command field");
                return QcmdAction::None;
            }
            if (!o.typing_complete) return QcmdAction::None;
            // Strict comparison: no automatic case folding or correction of
            // quoted literals. Reserve one field cell to avoid auto-advance.
            if (o.command_text != commands_[index_] || !f.modifiers_clear ||
                f.cursor != start_ + int(commands_[index_].size()) ||
                f.events != events_ + commands_[index_].size()) {
                stop("typed command could not be verified");
                return QcmdAction::None;
            }
            entries_[index_] = QcmdEntry::SubmissionUnknown;
            events_ = f.events;
            state_ = QcmdState::EnterPending;
            since_ = now;
            return QcmdAction::SubmitEnter;
        }
        if (state_ == QcmdState::EnterPending) {
            if (f.events == events_ && now - since_ < kAckMs)
                return QcmdAction::None;
            if (now - since_ >= kAckMs || f.events != events_ + 1 || !f.enter_accepted) {
                stop("Enter outcome uncertain; never retry automatically");
                return QcmdAction::None;
            }
            entries_[index_] = QcmdEntry::Submitted;
            events_ = f.events;
            state_ = QcmdState::Waiting;
            since_ = now;
            // Do not require observing the lock transition: a fast host
            // can already have returned a new input request in this tick.
        }
        if (state_ == QcmdState::Waiting) {
            if (f.events != events_) {
                stop("unexpected operator input while awaiting response");
                return QcmdAction::None;
            }
            if (now - since_ >= timeout_) {
                stop("command response timed out; outcome unknown");
                return QcmdAction::None;
            }
            if (ispf_ && f.host_epoch > host_epoch_) {
                if (o.ispf && empty_ready(o)) {
                    entries_[index_] = QcmdEntry::Returned;
                    pause("review the TSO command result before continuing");
                } else {
                    pause("review terminal output and return to the empty ISPF Command Shell");
                }
                return QcmdAction::None;
            }
            if (f.inhibited || !f.modifiers_clear || !f.input_read_pending ||
                f.input_read_epoch <= read_epoch_ || f.host_epoch <= host_epoch_)
                return QcmdAction::None;
            // A fresh read is readiness, not proof of command success.
            if (o.recognized && o.request_level == level_ && o.result == QcmdResult::Failure) {
                entries_[index_] = QcmdEntry::Failed;
                pause("command failed; clear retained input before resuming");
                return QcmdAction::None;
            }
            if (!empty_ready(o) || o.ispf != ispf_ || o.request_level != level_) {
                pause("interactive or unrecognized screen; return to the original command panel");
                return QcmdAction::None;
            }
            if (o.result != QcmdResult::Success) {
                if (o.result == QcmdResult::Failure) entries_[index_] = QcmdEntry::Failed;
                else entries_[index_] = QcmdEntry::Returned;
                pause(o.result == QcmdResult::Failure ? "command failed" : "result needs review");
                return QcmdAction::None;
            }
            entries_[index_] = QcmdEntry::Returned;
            next(o, now);
        }
        return QcmdAction::None;
    }

    // Explicit operator decision to continue with the NEXT command after
    // inspecting a returned/interactive screen. Never resubmit the old one.
    bool can_resume(const QcmdObservation& o) const {
        return state_ == QcmdState::Paused && resume_allowed_ && empty_ready(o) && o.ispf == ispf_ &&
            o.input.session == session_ && o.request_level == level_ &&
            o.input.input_read_epoch > read_epoch_ && o.input.host_epoch > host_epoch_;
    }
    bool resume(const QcmdObservation& o, uint64_t now) {
        if (!can_resume(o)) return false;
        if (entries_[index_] == QcmdEntry::Submitted) entries_[index_] = QcmdEntry::Returned;
        next(o, now);
        return true;
    }

    void cancel() {
        if (state_ != QcmdState::Complete && state_ != QcmdState::Idle)
            stop("cancelled; submitted commands are not cancelled on host");
    }

private:
    static bool fits(const QcmdObservation& o, std::string_view command) {
        if (o.command_end <= o.command_start) return false;
        return command.size() < size_t(o.command_end - o.command_start) &&
            (o.command_limit <= 0 || command.size() <= size_t(o.command_limit));
    }
    static bool empty_ready(const QcmdObservation& o) {
        const auto& f = o.input;
        return o.recognized && o.request_level >= 0 && f.supported && f.online &&
            !f.inhibited && f.modifiers_clear && f.input_read_pending &&
            f.input_read_epoch != 0 && f.host_epoch != 0 &&
            o.command_start >= 0 && o.command_end > o.command_start &&
            f.field_start == o.command_start && f.field_end == o.command_end &&
            f.cursor == o.command_start && o.command_text.empty();
    }
    bool same_field(const QcmdObservation& o) const {
        return o.recognized && o.ispf == ispf_ && o.request_level == level_ &&
            o.command_start == start_ && o.command_end == end_ &&
            o.input.field_start == start_ && o.input.field_end == end_;
    }
    void arm(const QcmdObservation& o, uint64_t now) {
        host_epoch_ = o.input.host_epoch;
        read_epoch_ = o.input.input_read_epoch;
        events_ = o.input.events;
        since_ = now;
    }
    void next(const QcmdObservation& o, uint64_t now) {
        resume_allowed_ = false;
        reason_ = "";
        if (++index_ == commands_.size()) state_ = QcmdState::Complete;
        else { state_ = QcmdState::Ready; arm(o, now); }
    }
    void pause(const char* reason) {
        state_ = QcmdState::Paused;
        reason_ = reason;
        resume_allowed_ = true;
    }
    void stop(const char* reason) {
        state_ = QcmdState::Stopped;
        reason_ = reason;
        resume_allowed_ = false;
    }

    std::vector<std::string> commands_;
    std::vector<QcmdEntry> entries_;
    QcmdState state_ = QcmdState::Idle;
    size_t index_ = 0;
    uint64_t session_ = 0, host_epoch_ = 0, read_epoch_ = 0, events_ = 0;
    uint64_t since_ = 0, timeout_ = kDefaultTimeoutMs;
    int level_ = -1, start_ = -1, end_ = -1;
    const char* reason_ = "";
    bool resume_allowed_ = false;
    bool ispf_ = false;
};

} // namespace em34xx
