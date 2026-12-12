// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "machine/qcmd_queue.hpp"
#include "tn5250/session_api.hpp"
#include "ebcdic/codepage.hpp"

#include <algorithm>
#include <array>
#include <string>
#include <vector>

namespace em34xx {

// V2R3 English 24x80, partial display with detailed messages and history at
// Bottom. Coordinates are inferred from live screenshots, not a wire capture.
// Until live metadata is confirmed this recognizer is diagnostic-only.
struct QcmdPanel {
    bool recognized = false;
    bool inquiry = false;
    int level = -1, start = -1, end = -1;
    std::string command;
    int limit = 0;
    std::vector<std::string> history;
};
using QcmdRows = std::array<std::string, 24>;

inline std::string qcmd_trim_right(std::string s) {
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s;
}

inline QcmdPanel recognize_qcmd_rows(const QcmdRows& rows, const PasteFeedback& f) {
    QcmdPanel p;
    if (f.rows != 24 || f.cols != 80) return p;
    for (const auto& row : rows) if (row.size() != 80) return p;
    auto at = [&](int r, int c, std::string_view s) {
        return rows[r].compare(size_t(c), s.size(), s) == 0;
    };
    if (at(0, 27, "Display Program Messages") &&
        at(18, 1, "Type reply, press Enter.") && at(19, 3, "Reply . . .")) {
        p.inquiry = true;
        return p;
    }
    if (!at(0, 33, "Command Entry") ||
        !at(1, 59, "Request level:") ||
        !at(2, 1, "All previous commands and messages:") ||
        !at(15, 73, "Bottom") ||
        !at(16, 1, "Type command, press Enter.") ||
        !at(17, 1, "===>") ||
        !at(21, 1, "F3=Exit") || !at(21, 37, "F10=Exclude detailed messages") ||
        !at(22, 1, "F11=Display full") || !at(22, 23, "F12=Cancel"))
        return p;
    const auto level = qcmd_trim_right(rows[1].substr(73));
    const auto first = level.find_first_not_of(' ');
    if (first == std::string::npos || level.size() - first > 3) return p;
    int n = 0;
    for (size_t i = first; i < level.size(); ++i) {
        if (level[i] < '0' || level[i] > '9') return p;
        n = n * 10 + level[i] - '0';
    }
    if (n == 0) return p;
    constexpr int start = 17 * 80 + 6;
    // Require a safe visible field at the exact observed start. Initially
    // type only on the first line, regardless of the actual field length.
    // Reject a field that extends into the function-key rows.
    if (f.field_start != start || f.form_start != start ||
        f.field_end != f.form_end || f.field_end <= start ||
        f.field_end > 21 * 80 || f.cursor < start || f.cursor >= f.field_end)
        return p;
    std::string field;
    for (int a = start; a < f.field_end; ++a) field += rows[a / 80][a % 80];
    field = qcmd_trim_right(std::move(field));
    // Refuse continuation rows and unsupported decoded bytes. Check the
    // remaining visible input area too, even if split into multiple fields.
    if (field.size() > 74 || field.find('\x01') != std::string::npos) return p;
    for (int a = f.field_end; a < 21 * 80; ++a)
        if (rows[a / 80][a % 80] != ' ') return p;
    p.recognized = true;
    p.level = n;
    p.start = start;
    p.end = f.field_end;
    p.limit = std::min(73, p.end - p.start - 1);
    p.command = std::move(field);
    for (int r = 3; r <= 14; ++r) {
        auto line = qcmd_trim_right(rows[r]);
        if (line.find('\x01') != std::string::npos) return {};
        if (!line.empty()) p.history.push_back(std::move(line));
    }
    return p;
}

inline QcmdPanel recognize_qcmd(const tn5250::ScreenSnapshot& s,
                                const PasteFeedback& f, const ebcdic::CodePage& cp) {
    if (s.rows != 24 || s.cols != 80 || s.cells.size() != 1920 ||
        s.cursor_row * s.cols + s.cursor_col != f.cursor) return {};
    QcmdRows rows;
    for (int r = 0; r < 24; ++r) {
        for (int c = 0; c < 80; ++c) {
            const auto& cell = s.at(r, c);
            // Never decode a hidden field; mark it unknown, not blank.
            // Attributes/nulls in visible fields are rendered as spaces.
            char ch = ' ';
            if (tn5250::attr_nondisplay(cell.attr) && !cell.is_attribute()) ch = '\x01';
            else if (!cell.is_attribute() && cell.ch != 0) {
                const auto u = cp.to_unicode(cell.ch);
                ch = u >= 0x20 && u <= 0x7e ? char(u) : '\x01';
            }
            rows[r] += ch;
        }
    }
    return recognize_qcmd_rows(rows, f);
}

struct QcmdHistoryDelta {
    bool certain = false;
    std::vector<std::string> appended;
};

// A uniquely identifiable suffix/prefix overlap is required. A full page of
// identical commands, lost history, or ambiguous overlap is not evidence of
// a new execution. An initially empty history is the only no-overlap case.
inline QcmdHistoryDelta qcmd_history_delta(const std::vector<std::string>& before,
                                            const std::vector<std::string>& after) {
    QcmdHistoryDelta d;
    if (before.empty()) { d.certain = !after.empty(); d.appended = after; return d; }
    if (before == after) return d;
    size_t overlap = 0, matches = 0;
    for (size_t n = 1; n <= std::min(before.size(), after.size()); ++n) {
        if (std::equal(before.end() - n, before.end(), after.begin())) {
            overlap = n;
            ++matches;
        }
    }
    if (matches != 1 || overlap == after.size()) return d;
    d.certain = true;
    d.appended.assign(after.begin() + overlap, after.end());
    return d;
}

inline bool qcmd_history_command(std::string_view line, int& level, std::string_view& command) {
    const auto i = line.find_first_not_of(' ');
    if (i == std::string_view::npos) return false;
    size_t j = i;
    int n = 0;
    while (j < line.size() && line[j] >= '0' && line[j] <= '9' && j - i < 3)
        n = n * 10 + line[j++] - '0';
    if (j == i || line.substr(j, 3) != " > ") return false;
    level = n;
    command = line.substr(j + 3);
    return true;
}

struct QcmdHistoryResult {
    QcmdResult result = QcmdResult::Unknown;
    bool matched = false;
    bool operator_reply = false;
    std::vector<std::string> messages;
};

// Intentionally narrow provisional classifier. A cleared field + matching
// history is a normal return, not proof of application success. Recognize
// the observed synchronous command families only with no messages, or an
// exact library completion message. Everything else requires review.
inline QcmdHistoryResult classify_qcmd_history(const QcmdPanel& before,
                                               const QcmdPanel& after,
                                               std::string_view submitted) {
    QcmdHistoryResult r;
    if (!before.recognized || !after.recognized || before.level != after.level)
        return r;
    const auto d = qcmd_history_delta(before.history, after.history);
    if (!d.certain || d.appended.empty()) return r;
    int level = -1;
    std::string_view command;
    if (!qcmd_history_command(d.appended.front(), level, command) ||
        level != after.level || command != submitted) return r;
    for (size_t i = 1; i < d.appended.size(); ++i) {
        int other = -1;
        std::string_view other_command;
        if (qcmd_history_command(d.appended[i], other, other_command)) return {};
        const auto pos = d.appended[i].find_first_not_of(' ');
        if (pos == std::string::npos) continue;
        const auto message = d.appended[i].substr(pos);
        if (message.front() == '?') r.operator_reply = true;
        r.messages.push_back(message);
    }
    r.matched = true;
    if (r.operator_reply) return r;
    if (after.command == submitted && !r.messages.empty()) {
        r.result = QcmdResult::Failure;
        return r;
    }
    if (!after.command.empty()) return r;
    if (r.messages.empty() &&
        (submitted.substr(0, 11) == "CHKOBJ OBJ(" ||
         submitted.substr(0, 11) == "DLYJOB DLY("))
        r.result = QcmdResult::Success;
    constexpr std::string_view prefix = "CRTLIB LIB(";
    if (submitted.substr(0, prefix.size()) == prefix) {
        const auto close = submitted.find(')', prefix.size());
        if (close != std::string_view::npos) {
            const auto name = submitted.substr(prefix.size(), close - prefix.size());
            const auto valid = [](char c) {
                return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '_' || c == '$' || c == '#' || c == '@';
            };
            if (!name.empty() && name.size() <= 10 &&
                std::all_of(name.begin(), name.end(), valid) &&
                r.messages == std::vector<std::string>{"Library " + std::string(name) + " created."})
                r.result = QcmdResult::Success;
        }
    }
    return r;
}

// The owner retains the panel for the lifetime of the observation.
inline QcmdObservation qcmd_observation(const QcmdPanel& p, const PasteFeedback& f,
                                        QcmdResult result = QcmdResult::Unknown) {
    QcmdObservation o;
    o.input = f;
    o.recognized = p.recognized;
    o.request_level = p.level;
    o.command_start = p.start;
    o.command_end = p.end;
    o.command_limit = p.limit;
    o.command_text = p.command;
    o.result = result;
    return o;
}

} // namespace em34xx
