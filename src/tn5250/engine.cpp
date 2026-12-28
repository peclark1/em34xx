// SPDX-License-Identifier: GPL-3.0-or-later
#include "tn5250/engine.hpp"

#include "ebcdic/codepage.hpp"
#include "tn5250/record.hpp"
#include "util/log.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <string_view>
#include <iterator>

namespace em34xx {
namespace tn5250 {

namespace {

constexpr uint8_t kNull = 0x00;
constexpr uint8_t kBlank = 0x40;
constexpr uint8_t kMinus = 0x60;
constexpr uint8_t kDupChar = 0x1C;
constexpr uint8_t kFieldMarkChar = 0x1E;

bool is_digit(uint8_t c) { return c >= 0xF0 && c <= 0xF9; }
bool is_lower(uint8_t c) {
    return (c >= 0x81 && c <= 0x89) || (c >= 0x91 && c <= 0x99) || (c >= 0xA2 && c <= 0xA9);
}
bool is_upper(uint8_t c) {
    return (c >= 0xC1 && c <= 0xC9) || (c >= 0xD1 && c <= 0xD9) || (c >= 0xE2 && c <= 0xE9);
}
uint8_t to_upper(uint8_t c) { return is_lower(c) ? uint8_t(c + 0x40) : c; }

// Invariant EBCDIC for the Query Reply's machine type and model (digits and
// A-Z have the same code points in every single-byte EBCDIC code page).
uint8_t ebcdic_invariant(char ch) {
    if (ch >= '0' && ch <= '9') return uint8_t(0xF0 + (ch - '0'));
    if (ch >= 'A' && ch <= 'I') return uint8_t(0xC1 + (ch - 'A'));
    if (ch >= 'J' && ch <= 'R') return uint8_t(0xD1 + (ch - 'J'));
    if (ch >= 'S' && ch <= 'Z') return uint8_t(0xE2 + (ch - 'S'));
    return kBlank;
}

void put16(std::vector<uint8_t>& v, unsigned x) {
    v.push_back(uint8_t(x >> 8));
    v.push_back(uint8_t(x));
}

// PackBits-style run-length coding for the save image: a header byte h,
// then either h+1 literal bytes (h < 0x80) or one byte repeated
// (h & 0x7F) + 1 times.
void rle_encode(std::vector<uint8_t>& out, const std::vector<uint8_t>& in) {
    size_t i = 0;
    while (i < in.size()) {
        size_t run = 1;
        while (i + run < in.size() && run < 128 && in[i + run] == in[i]) ++run;
        if (run >= 3) {
            out.push_back(uint8_t(0x80 | (run - 1)));
            out.push_back(in[i]);
            i += run;
            continue;
        }
        size_t start = i, n = 0;
        while (i < in.size() && n < 128) {
            if (i + 2 < in.size() && in[i] == in[i + 1] && in[i] == in[i + 2]) break;
            ++i;
            ++n;
        }
        out.push_back(uint8_t(n - 1));
        out.insert(out.end(), in.begin() + long(start), in.begin() + long(start + n));
    }
}

class Reader {
public:
    Reader(const uint8_t* p, size_t n) : p_(p), n_(n) {}
    bool ok() const { return ok_; }
    size_t pos() const { return i_; }
    uint8_t u8() {
        if (i_ >= n_) { ok_ = false; return 0; }
        return p_[i_++];
    }
    unsigned u16() {
        unsigned hi = u8();
        return (hi << 8) | u8();
    }
    bool rle(std::vector<uint8_t>& out, size_t count) {
        out.clear();
        while (ok_ && out.size() < count) {
            const uint8_t h = u8();
            if (h & 0x80) {
                const uint8_t v = u8();
                out.insert(out.end(), size_t(h & 0x7F) + 1, v);
            } else {
                for (unsigned k = 0; k <= h; ++k) out.push_back(u8());
            }
        }
        return ok_ && out.size() == count;
    }

private:
    const uint8_t* p_;
    size_t n_;
    size_t i_ = 0;
    bool ok_ = true;
};

// Sets a flag for the life of a scope (exceptions included).
struct HostWriting {
    bool& flag;
    explicit HostWriting(bool& f) : flag(f) { flag = true; }
    ~HostWriting() { flag = false; }
    HostWriting(const HostWriting&) = delete;
    HostWriting& operator=(const HostWriting&) = delete;
};

// The value self-check gives a character (FR 15-24): the low four bits
// when 0-9, else 0; null and blank are 0.
int check_value(uint8_t c) {
    const int v = c & 0x0F;
    return (c == 0x00 || c == 0x40 || v > 9) ? 0 : v;
}

// Modulus 10 / 11 self-check (FCW B1A0 / B140, FR 15-24). The check digit
// is the last position; the base number's positions count from its units
// digit. M10: weights 2, 1, 2, ... and the digits of each product summed;
// the check digit makes the sum a multiple of 10. M11: weights 2-7 over and
// over; the check digit is 11 minus the remainder, 0 for remainder 0, and a
// remainder of 1 has no valid check digit. [doc: the IBM DDS Reference,
// CHECK(M10)/CHECK(M11), V4R5.] An all-null field checks correctly.
bool self_check_ok(const std::vector<uint8_t>& v, bool mod11) {
    if (std::all_of(v.begin(), v.end(), [](uint8_t c) { return c == 0x00; })) return true;
    if (v.empty()) return true;
    const int check = check_value(v.back());
    int sum = 0, pos = 1;
    for (size_t k = v.size() - 1; k-- > 0; ++pos) {
        const int d = check_value(v[k]);
        if (mod11) {
            sum += d * (2 + (pos - 1) % 6);
        } else {
            const int p = d * ((pos % 2) ? 2 : 1);
            sum += p / 10 + p % 10;
        }
    }
    if (mod11) {
        const int r = sum % 11;
        if (r == 1) return false;
        return check == (r == 0 ? 0 : 11 - r);
    }
    return check == (10 - sum % 10) % 10;
}

// right_adjust on a copy of a field's data positions.
void adjust_copy(std::vector<uint8_t>& v, uint8_t fill) {
    int end = int(v.size()) - 1;
    while (end >= 0 && v[size_t(end)] == 0x00) --end;
    const int shift = int(v.size()) - 1 - end;
    if (shift > 0) {
        for (int a = int(v.size()) - 1; a >= shift; --a) v[size_t(a)] = v[size_t(a - shift)];
        for (int a = 0; a < shift; ++a) v[size_t(a)] = fill;
    }
    for (size_t a = 0; a < v.size() && v[a] == 0x00; ++a) v[a] = fill;
}

// Extended attributes (WEA, EA types 01 and 03) are not claimed in the
// Query reply, so they are refused as a type this display does not have
// (FR 15-14). Claiming them needs READ SCREEN WITH EXTENDED ATTRIBUTES too.
constexpr bool kExtendedAttributes = false;

constexpr uint8_t kImageVersion = 4;
// Largest save image Save Screen returns: with its 04 13 LL prefix it must
// fit a logical record, and its own length field is 16 bits.
constexpr size_t kMaxImageSize = kMaxRecordData - 4;

// Limits on what one host record may make the engine do [design]. A host
// sends one reply-generating command per record and paints a screen with at
// most a few hundred orders, so none of these is reachable in a real session;
// they keep a hostile or broken stream from turning a few kilobytes into
// megabytes of replies or seconds of work.
constexpr unsigned kMaxRepliesPerRecord = 4;
// Cells that repeat-type operations (RA, EA, Clear Unit, CC0, Roll, Restore,
// Write Error Code) may touch per record: 64 times the largest screen.
constexpr size_t kMaxRepeatCellsPerRecord = 64 * 27 * 132;

} // namespace

EngineOptions EngineOptions::for_terminal_type(const std::string& ttype) {
    EngineOptions o;
    // RFC 1205 terminal types look like IBM-tttt-mm.
    std::string type, model;
    if (ttype.size() > 4 && ttype.compare(0, 4, "IBM-") == 0) {
        const size_t dash = ttype.find('-', 4);
        type = ttype.substr(4, dash == std::string::npos ? std::string::npos : dash - 4);
        if (dash != std::string::npos) model = ttype.substr(dash + 1);
    }
    if (type.size() == 4) o.machine_type = type;
    while (model.size() < 3) model.insert(model.begin(), '0');
    o.model = model.substr(model.size() - 3);
    // Screen size and colour as RFC 1205 lists the types: 27x132 for the
    // 3477-FC, 3477-FG and 3180-2; colour for the 3477-FC, 3179-2, 5292-2
    // and 5555-C01; the others 24x80 monochrome.
    const std::string t = type + "-" + model;
    o.wide = t == "3477-0FC" || t == "3477-0FG" || t == "3180-002";
    o.color = t == "3477-0FC" || t == "3179-002" || t == "5292-002" || t == "5555-C01";
    return o;
}

bool Field::transparent() const { return fcw(0x84) >= 0; }

int Field::fcw(uint8_t type) const {
    for (uint16_t w : fcws)
        if ((w >> 8) == type) return w & 0xFF;
    return -1;
}

Engine::Engine(EngineOptions options) : opt_(std::move(options)) {
    if (!opt_.codepage) opt_.codepage = ebcdic::CodePage::find("37");
    cells_.assign(size_t(size()), Cell{});
    dirty_.add(0, 0);
    dirty_.add(rows_ - 1, cols_ - 1);
}

// ---------------------------------------------------------------------------
// Screen primitives

void Engine::set_ch(int addr, uint8_t ch) {
    if (host_writing_ && error_ != ErrorState::None && addr / cols_ == error_row() &&
        int(saved_error_line_.size()) == cols_) {
        saved_error_line_[size_t(addr % cols_)].ch = ch;   // shown after Reset
        return;
    }
    Cell& c = cells_[size_t(addr)];
    if (c.ch == ch) return;
    c.ch = ch;
    dirty_.add(addr / cols_, addr % cols_);
    changed();
}

void Engine::set_ext(int addr, uint8_t primary, uint8_t color) {
    if (host_writing_ && error_ != ErrorState::None && addr / cols_ == error_row() &&
        int(saved_error_line_.size()) == cols_) {
        Cell& s = saved_error_line_[size_t(addr % cols_)];
        s.ext_primary = primary;
        s.ext_color = color;
        return;
    }
    Cell& c = cells_[size_t(addr)];
    if (c.ext_primary == primary && c.ext_color == color) return;
    c.ext_primary = primary;
    c.ext_color = color;
    dirty_.add(addr / cols_, addr % cols_);
    changed();
}

void Engine::set_cursor(int addr) {
    if (addr < 0 || addr >= size()) addr = 0;
    if (cursor_ != addr) {
        cursor_ = addr;
        changed();
    }
}

void Engine::relocate_cursor(int addr) {
    set_cursor(addr);
    // A cursor the host takes out of the field being keyed ends that field
    // without its exit checks, so the next key is judged by where the
    // cursor is now, whichever key it is. FR 15.6.6 lets the host move the
    // cursor in any keyboard state but does not say what becomes of the
    // keystroke state; this follows WRITE ERROR CODE's IC order (FR 15.8,
    // "all past knowledge of processing at the former cursor location
    // disappears") [design]. A cursor left inside the field keeps it active.
    // The engine's own moves (the cursor sent to an unentered mandatory
    // enter field, FR 16-6 step 3; the deferred unlock's home address) end
    // it the same way: the operator keys at the new place.
    if (active_field_ < 0) return;
    const int fi = field_index_at(active_field_);
    if (fi < 0 || cursor_ < fields_[size_t(fi)].start || cursor_ >= fields_[size_t(fi)].end()) {
        active_field_ = -1;
        fer_wait_ = false;
    }
}

void Engine::refresh_attrs() {
    uint8_t cur = 0x20;
    for (int a = 0; a < size(); ++a) {
        Cell& c = cells_[size_t(a)];
        if (c.is_attribute()) cur = c.ch;
        if (c.attr != cur) {
            c.attr = cur;
            dirty_.add(a / cols_, a % cols_);
            changed();
        }
    }
}

Indicators Engine::indicators() const {
    Indicators i;
    i.system_available = system_available_;
    i.message_waiting = message_waiting_;
    i.keyboard_locked = locked_;
    i.input_inhibited = locked_ || error_ != ErrorState::None;
    i.insert_mode = insert_;
    // Blinking: CC1, an operator error, or waiting for Field Exit (FR 15-19:
    // the cursor stays under the last character and blinks).
    i.cursor_blink = blink_ || error_ != ErrorState::None || fer_wait_;
    i.error = error_;
    i.error_code = error_code_;
    i.clicker = !locked_ && error_ == ErrorState::None;
    return i;
}

Rect Engine::take_dirty() {
    Rect r = dirty_;
    dirty_ = Rect{};
    return r;
}

unsigned Engine::take_alarms() {
    unsigned n = alarms_;
    alarms_ = 0;
    return n;
}

void Engine::snapshot(ScreenSnapshot& out) const {
    out.rows = rows_;
    out.cols = cols_;
    out.cells = cells_;
    out.cursor_row = cursor_row();
    out.cursor_col = cursor_col();
    out.indicators = indicators();
    out.generation = generation_;
}

void Engine::set_device_ready(bool ready) {
    if (ready && !device_ready_) {
        dirty_.add(0, 0);
        dirty_.add(rows_ - 1, cols_ - 1);
        changed();
    }
    device_ready_ = ready;
}

void Engine::set_system_available(bool on) {
    if (system_available_ == on) return;
    system_available_ = on;
    if (!on) {
        locked_ = true;
        hex_ = 0;   // only Sys Req and Attn act now (FR 16.1.2)
    }
    changed();
}

int Engine::error_row() const {
    // While an error shows, its row stays the error row even if an SOH
    // selects another (a 5494 rejects such an SOH, FR 15-8).
    if (error_ != ErrorState::None && active_error_row_ >= 0 && active_error_row_ < rows_) return active_error_row_;
    if (error_row_header_ >= 1 && error_row_header_ <= rows_) return error_row_header_ - 1;
    return rows_ - 1;
}

// ---------------------------------------------------------------------------
// Opt-in read-only QCMD discovery. Print geometry and fixed label positions,
// never screen text, field contents, commands, history, or host record bytes.
void Engine::qcmd_diagnostic(const char* event, unsigned opcode) const {
    static const bool enabled = [] {
        const char* v = std::getenv("EM34XX_QCMD_DIAGNOSTICS");
        return v && std::string_view(v) == "1";
    }();
    if (!enabled) return;
    int start = -1, end = -1;
    paste_input_span(start, end);
    const auto form = paste_field();
    const auto ind = indicators();
    std::fprintf(stderr, "[qcmd] %s opcode=%02X host=%llu read=%llu pending=%u aid_pending=%u online=%u locked=%u inhibited=%u error=%u size=%dx%d cursor=%d field=%d:%d form=%d:%d\\n",
        event, opcode, static_cast<unsigned long long>(host_epoch_),
        static_cast<unsigned long long>(input_read_epoch_), unsigned(read_cmd_ != 0),
        unsigned(pending_aid_ != 0), unsigned(system_available_), unsigned(locked_),
        unsigned(ind.input_inhibited), unsigned(error_), rows_, cols_, cursor_, start, end, form.start, form.end);
    const int fi = field_index_at(cursor_);
    if (fi >= 0) {
        const auto& f = fields_[size_t(fi)];
        std::fprintf(stderr, "[qcmd] cursor_field start=%d length=%d ffw=%04X attr=%02X auto_enter=%u monocase=%u adjust=%u fer=%u\\n",
            f.start, f.length, unsigned(f.ffw), unsigned(f.attr), unsigned(f.auto_enter()),
            unsigned(f.monocase()), f.adjust(), unsigned(f.fer()));
    }
    // Fixed public UI labels only. Do not even decode hidden fields.
    if (opt_.codepage) {
        constexpr std::string_view labels[] = {"Command Entry", "Request level:",
            "All previous commands and messages:", "Previous commands and messages:",
            "Bottom", "Type command, press Enter.", "===>", "F3=Exit",
            "F10=Exclude detailed messages", "F11=Display full", "F12=Cancel",
            "Display Program Messages", "Type reply, press Enter.", "Reply . . .",
            "Work with Active Jobs"};
        for (auto label : labels) {
            for (int r = 0; r < rows_; ++r) {
                for (int c = 0; c + int(label.size()) <= cols_; ++c) {
                    bool match = true;
                    for (size_t i = 0; i < label.size(); ++i) {
                        const auto& x = cell(r, c + int(i));
                        if (attr_nondisplay(x.attr) || x.is_attribute() ||
                            opt_.codepage->to_unicode(x.ch) != char32_t(label[i])) {
                            match = false; break;
                        }
                    }
                    if (match) std::fprintf(stderr, "[qcmd] label=%.*s row=%d col=%d\\n",
                        int(label.size()), label.data(), r + 1, c + 1);
                }
            }
        }
    }
    std::fflush(stderr);
}

// ---------------------------------------------------------------------------
// Records and commands

void Engine::send(uint8_t opcode, uint8_t flags, std::vector<uint8_t> data) {
    if (!sink_) return;
    Record r;
    r.opcode = opcode;
    r.flags = flags;
    r.data = std::move(data);
    sink_(r);
}

void Engine::send_negative(uint32_t sense) {
    TN_LOG("tn5250", Warn, "negative response %08X", sense);
    send(kOpNoOp, kFlagErr,
         {uint8_t(sense >> 24), uint8_t(sense >> 16), uint8_t(sense >> 8), uint8_t(sense)});
}

void Engine::receive(const Record& rec) {
    ++host_epoch_;
    switch (rec.opcode) {
    case kOpMessageOn:
        if (!message_waiting_) { message_waiting_ = true; changed(); }
        break;
    case kOpMessageOff:
        if (message_waiting_) { message_waiting_ = false; changed(); }
        break;
    case kOpCancelInvite:
        // RFC 1205 4.2: acknowledge, and stop being invited.
        clear_read();
        send(kOpCancelInvite, 0, {});
        break;
    default: break;
    }
    if (!rec.data.empty()) process_stream(rec.data, rec.opcode);
    qcmd_diagnostic("host", rec.opcode);
}

void Engine::process_stream(const std::vector<uint8_t>& d, uint8_t opcode) {
    (void)opcode;
    record_replies_ = 0;
    record_cells_ = 0;
    size_t i = 0;
    auto need = [&](size_t n) {
        if (i + n > d.size()) throw Error{kSensePrematureEnd};
    };
    // Read Screen, the immediate reads and Save Screen must be the last
    // command in the chain (FR 15-107, 15-112, 15-113); a TN5250 record is
    // the chain. FR gives no sense code: command not valid [design].
    auto must_be_last = [&]() {
        if (i < d.size()) throw Error{kSenseInvalidCommand};
    };
    // SAVE PARTIAL SCREEN's data goes back once the rest of the stream is
    // processed, and no SAVE, SAVE PARTIAL or immediate read may follow it
    // (FR 15-114).
    std::vector<uint8_t> save_partial;
    bool saved_partial = false;
    try {
        while (i < d.size()) {
            if (d[i] != 0x04) throw Error{kSenseNoEscape};
            need(2);
            const uint8_t cmd = d[i + 1];
            i += 2;
            if (saved_partial && (cmd == 0x02 || cmd == 0x03 || cmd == 0x72 || cmd == 0x83))
                throw Error{kSenseAfterSavePartial};
            switch (cmd) {
            case 0x40: cmd_clear_unit(24, 80); break;
            case 0x20: {  // Clear Unit Alternate (FR 15.4)
                need(1);
                const uint8_t p = d[i++];
                if (p == 0x00) {
                    if (!opt_.wide) throw Error{kSenseInvalidCommand};
                    cmd_clear_unit(27, 132);
                } else if (p == 0x80) {
                    cmd_clear_unit(rows_, cols_);
                } else {
                    throw Error{kSenseInvalidClearAlt};
                }
                break;
            }
            case 0x50: cmd_clear_format_table(); break;
            case 0x11: cmd_write_to_display(d, i); break;
            case 0x21: cmd_write_error_code(d, i, false); break;
            case 0x22: cmd_write_error_code(d, i, true); break;
            case 0x42:
            case 0x52:
            case 0x82:
                need(2);
                cmd_read(cmd, d[i], d[i + 1]);
                i += 2;
                break;
            case 0x72:
            case 0x83:
                must_be_last();
                count_reply();
                answer_read(kOpNoOp, cmd, 0x00, true);
                break;
            case 0x62: {  // Read Screen (FR 15.13): the buffer, raw
                must_be_last();
                count_reply();
                std::vector<uint8_t> out;
                out.reserve(cells_.size());
                for (const Cell& c : cells_) out.push_back(c.ch);
                send(kOpNoOp, 0, std::move(out));
                break;
            }
            case 0x02: {  // Save Screen (FR 15.21): reply starts 04 12
                must_be_last();
                count_reply();
                std::vector<uint8_t> out{0x04, 0x12};
                const auto img = save_image();
                if (img.size() > kMaxImageSize) throw Error{kSenseFormatOverflow};
                out.insert(out.end(), img.begin(), img.end());
                send(kOpSaveScreen, 0, std::move(out));
                break;
            }
            case 0x03: {  // Save Partial Screen (FR 15.22): whole screen, 04 13 LL
                need(5);
                i += 5;
                count_reply();
                const auto img = save_image();
                if (img.size() > kMaxImageSize) throw Error{kSenseFormatOverflow};
                save_partial = {0x04, 0x13};
                put16(save_partial, unsigned(img.size() + 2));
                save_partial.insert(save_partial.end(), img.begin(), img.end());
                saved_partial = true;   // sent after the rest of the stream
                break;
            }
            case 0x12: {  // Restore Screen (FR 15.23)
                size_t used = 0;
                count_cells(size_t(size()));
                // Nothing may follow the restore data (FR 15-116).
                if (!restore_image(d.data() + i, d.size() - i, used, true)) throw Error{kSenseRestoreData};
                if (i + used < d.size()) {
                    // Checked before anything is restored: restore_image only
                    // measured (dry run), so the screen is untouched.
                    throw Error{kSenseInvalidCommand};
                }
                restore_image(d.data() + i, d.size() - i, used);
                i += used;
                break;
            }
            case 0x13: {  // Restore Partial Screen: LL includes itself
                need(2);
                const size_t ll = (size_t(d[i]) << 8) | d[i + 1];
                if (ll < 2 || i + ll > d.size()) throw Error{kSenseRestoreData};
                size_t used = 0;
                count_cells(size_t(size()));
                if (!restore_image(d.data() + i + 2, ll - 2, used)) throw Error{kSenseRestoreData};
                i += ll;
                break;
            }
            case 0x23:  // Roll (FR 15.25)
                need(3);
                cmd_roll(d[i], d[i + 1], d[i + 2]);
                i += 3;
                break;
            case 0xF3: cmd_write_structured_field(d, i); break;
            case 0xF4: {  // Write Single Structured Field (FR 15-118): none claimed
                need(2);
                const size_t ll = (size_t(d[i]) << 8) | d[i + 1];
                if (ll < 4) throw Error{kSenseSfLength};
                need(ll);
                const uint8_t cls = d[i + 2], type = d[i + 3];
                TN_LOG("tn5250", Info, "WSSF class %02X type %02X refused", cls, type);
                // Image/fax (D9 66, 67) on a display without it: 10050148 (FR
                // 13-33); anything else (WSC customization, video, True
                // Transparency Write D9 6A, ...) is not claimed in the Query
                // reply: class/type not valid. The 5494 itself does not
                // support True Transparency Write (FR Appendix B), and
                // capability byte 18 bit 7 is reserved in FR 15-137.
                // [documented]
                if (cls == 0xD9 && (type == 0x66 || type == 0x67)) throw Error{kSenseFaxNotSupported};
                throw Error{kSenseSfClassType};
            }
            case 0x16: {  // COPY-TO-PRINTER (FR 15-154): no printer assigned to this display
                need(2);
                i += 2;
                throw Error{kSenseLsidNotAssigned};
            }
            default:
                TN_LOG("tn5250", Warn, "unsupported command %02X", cmd);
                throw Error{kSenseInvalidCommand};
            }
        }
        if (saved_partial) send(kOpSaveScreen, 0, std::move(save_partial));
    } catch (const Error& e) {
        send_negative(e.sense);
    }
    refresh_attrs();
}

void Engine::count_reply() {
    if (++record_replies_ <= kMaxRepliesPerRecord) return;
    TN_LOG("tn5250", Warn, "more than %u reply-generating commands in one record", kMaxRepliesPerRecord);
    throw Error{kSenseInvalidCommand};
}

void Engine::count_cells(size_t n) {
    record_cells_ += n;
    if (record_cells_ <= kMaxRepeatCellsPerRecord) return;
    TN_LOG("tn5250", Warn, "record repeats over more than %zu cells", kMaxRepeatCellsPerRecord);
    throw Error{kSenseInvalidCommand};
}

void Engine::cmd_clear_unit(int r, int c) {
    count_cells(size_t(r * c));
    rows_ = r;
    cols_ = c;
    cells_.assign(size_t(size()), Cell{});
    fields_.clear();
    soh_flags_ = 0;
    resequence_ = 0;
    error_row_header_ = 0;
    pf_no_data_ = 0;
    ic_ = -1;
    cursor_ = 0;
    locked_ = true;
    insert_ = false;
    hex_ = 0;
    blink_ = false;
    error_ = ErrorState::None;
    error_code_ = 0;
    unlock_after_reset_ = false;
    active_error_row_ = -1;
    host_error_col_ = -1;
    saved_error_line_.clear();
    fer_wait_ = false;
    active_field_ = -1;   // "resets any keystroke processing state" (FR 15.3)
    clear_read();
    pending_aid_ = 0;
    // A normal (non-blink, non-reverse, normal intensity) attribute at row
    // 1, column 2 (FR 15-4). FR also has the cursor blinking and 1,1 taken
    // as the insert cursor address; neither is done [design]: no host flow
    // resets the blink, and the IC address would send the cursor to 1,1
    // instead of the first input field on every later unlock without an IC.
    cells_[1].ch = 0x20;
    dirty_ = Rect{};
    dirty_.add(0, 0);
    dirty_.add(rows_ - 1, cols_ - 1);
    changed();
}

void Engine::cmd_clear_format_table() {
    // CLEAR UNIT without the screen, attributes, cursor or error state (FR
    // 15-5/6): the message line goes back to its default too.
    fields_.clear();
    soh_flags_ = 0;
    resequence_ = 0;
    error_row_header_ = 0;
    pf_no_data_ = 0;
    lock_keyboard();
    clear_read();
    pending_aid_ = 0;
    fer_wait_ = false;
    changed();
}

void Engine::apply_cc0(uint8_t cc0) {
    const unsigned v = cc0 >> 5;  // FR Table 43
    if (v == 0) return;
    count_cells(size_t(size()));
    pending_aid_ = 0;
    lock_keyboard();
    for (Field& f : fields_) {
        const bool nb = !f.bypass();
        bool null_it = false;
        switch (v) {
        case 4: null_it = nb && f.mdt(); break;
        case 5: null_it = nb; break;
        case 6: null_it = nb && f.mdt(); break;
        case 7: null_it = nb; break;
        default: break;
        }
        if (null_it)
            for (int a = f.start; a < f.end(); ++a) set_ch(a, kNull);
        bool reset = false;
        switch (v) {
        case 2: case 5: case 6: reset = nb; break;
        case 3: case 7: reset = true; break;
        default: break;
        }
        if (reset) f.ffw = uint16_t(f.ffw & ~0x0800);
    }
}

void Engine::apply_cc1(uint8_t cc1, int cursor_order) {
    // FR Table 44.
    if (cc1 & 0x08) {
        if (error_ != ErrorState::None) {
            // Deferred until Error Reset, all of it (FR 15-10 note 3).
            unlock_after_reset_ = true;
            unlock_after_reset_move_ = !(cc1 & 0x40);
        } else if (locked_) {
            locked_ = false;
            pending_aid_ = 0;
            if (!(cc1 & 0x40)) relocate_cursor(home_address());
            changed();
        }
    }
    if (cursor_order >= 0) relocate_cursor(cursor_order);
    if (cc1 & 0x20) blink_ = false;
    if (cc1 & 0x10) blink_ = true;
    if (cc1 & 0x04) ++alarms_;
    if ((cc1 & 0x03) == 0x02) message_waiting_ = false;
    else if (cc1 & 0x01) message_waiting_ = true;
    changed();
}

void Engine::cmd_write_to_display(const std::vector<uint8_t>& d, size_t& i) {
    const HostWriting writing(host_writing_);
    auto need = [&](size_t n) {
        if (i + n > d.size()) throw Error{kSensePrematureEnd};
    };
    auto address = [&](uint8_t r, uint8_t c) {
        if (r < 1 || r > rows_ || c < 1 || c > cols_) throw Error{kSenseRowCol};
        return (r - 1) * cols_ + (c - 1);
    };
    need(2);
    const uint8_t cc0 = d[i], cc1 = d[i + 1];
    i += 2;
    apply_cc0(cc0);

    int addr = cursor_;
    int mc = -1;              // MC address if MC was the last cursor order
    // An SF's address comes from the SBA before it, or else from the last
    // SF's length (FR 15-17).
    bool have_sf = false;     // an SF was seen in this WTD
    bool sba_since_sf = false;
    int sf_next = 0;

    while (i < d.size() && d[i] != 0x04) {
        const uint8_t b = d[i++];
        switch (b) {
        case 0x11: {  // SBA (FR 15-11): row 1 column 0 only, and only before an SF
            need(2);
            const uint8_t r = d[i], c = d[i + 1];
            i += 2;
            if (c == 0 && r == 1 && i < d.size() && d[i] == 0x1D) addr = -1;
            else addr = address(r, c);
            sba_since_sf = true;
            break;
        }
        case 0x13:  // IC (FR 15.6.5)
            need(2);
            ic_ = address(d[i], d[i + 1]);
            i += 2;
            mc = -1;
            break;
        case 0x14:  // MC (RFC 1205 5.3)
            need(2);
            mc = address(d[i], d[i + 1]);
            i += 2;
            break;
        case 0x02: {  // RA (FR 15.6.7)
            need(3);
            const int t = address(d[i], d[i + 1]);
            const uint8_t ch = d[i + 2];
            i += 3;
            if (addr < 0 || t < addr) throw Error{kSenseRaBackwards};
            count_cells(size_t(t - addr + 1));
            for (int a = addr; a <= t; ++a) set_ch(a, ch);
            addr = t + 1;
            break;
        }
        case 0x03: {  // EA (FR 15.6.8)
            need(3);
            const int t = address(d[i], d[i + 1]);
            const uint8_t ll = d[i + 2];
            i += 3;
            if (ll < 2 || ll > 5) throw Error{kSenseExtAttrType};
            need(size_t(ll - 1));
            bool screen = false, primary = false, color = false;
            for (int k = 0; k < ll - 1; ++k) {
                switch (d[i + size_t(k)]) {
                case 0x00: screen = true; break;
                case 0x01:
                    if (!kExtendedAttributes) throw Error{kSenseExtAttrType};
                    primary = true;
                    break;
                case 0x03:
                    if (!kExtendedAttributes) throw Error{kSenseExtAttrType};
                    color = true;
                    break;
                case 0xFF:
                    screen = true;
                    primary = color = kExtendedAttributes;
                    break;
                default: throw Error{kSenseExtAttrType};
                }
            }
            i += size_t(ll - 1);
            if (addr < 0 || t < addr) throw Error{kSenseRaBackwards};
            count_cells(size_t(t - addr + 1));
            for (int a = addr; a <= t; ++a) {
                if (screen) set_ch(a, kNull);
                const Cell& c = cells_[size_t(a)];
                set_ext(a, primary ? 0 : c.ext_primary, color ? 0 : c.ext_color);
            }
            addr = t + 1;
            break;
        }
        case 0x01: {  // SOH (FR 15.6.9): clears the format table first
            need(1);
            const uint8_t len = d[i++];
            if (len == 0 || len > 7) throw Error{kSenseSohLength};
            need(len);
            const uint8_t* h = &d[i];
            i += len;
            // It clears the format table, which leaves the keyboard locked
            // until a control character unlocks it (FR 15-8, 15-13).
            fields_.clear();
            lock_keyboard();
            ic_ = -1;
            soh_flags_ = h[0];
            resequence_ = len >= 3 ? h[2] : 0;
            error_row_header_ = len >= 4 ? h[3] : 0;
            pf_no_data_ = len >= 7 ? (uint32_t(h[4]) << 16) | (uint32_t(h[5]) << 8) | h[6] : 0;
            break;
        }
        case 0x10: {  // TD (RFC 1205 5.3): length excludes the length bytes
            need(2);
            const size_t len = (size_t(d[i]) << 8) | d[i + 1];
            i += 2;
            need(len);
            if (addr < 0 || addr + int(len) > size()) throw Error{kSenseWritePastEnd};
            for (size_t k = 0; k < len; ++k) set_ch(addr++, d[i + k]);
            i += len;
            break;
        }
        case 0x12: {  // WEA (FR 15.6.11); does not move the address
            need(2);
            const uint8_t type = d[i], v = d[i + 1];
            i += 2;
            if (addr < 0 || addr >= size()) throw Error{kSenseWritePastEnd};
            const Cell& c = cells_[size_t(addr)];
            if (!kExtendedAttributes || (type != 0x01 && type != 0x03)) throw Error{kSenseExtAttrType};
            // Valid values (FR 15-14/15): primary 00, 80-9F; colour 00, 80-8F.
            if (type == 0x01) {
                if (v != 0 && (v < 0x80 || v > 0x9F)) throw Error{kSenseExtAttr};
                set_ext(addr, v, c.ext_color);
            } else {
                if (v != 0 && (v < 0x80 || v > 0x8F)) throw Error{kSenseExtAttr};
                set_ext(addr, c.ext_primary, v);
            }
            break;
        }
        case 0x1D: {  // SF (FR 15-17)
            if (have_sf && !sba_since_sf) addr = sf_next;
            need(1);
            uint16_t ffw = 0;
            bool input = false;
            std::vector<uint16_t> fcws;
            size_t nfcws = 0;
            if ((d[i] & 0xC0) == 0x40) {
                need(2);
                ffw = uint16_t((d[i] << 8) | d[i + 1]);
                i += 2;
                input = true;
                while (i < d.size() && (d[i] & 0xC0) == 0x80) {
                    need(2);
                    // Counted past the limit but not kept: an SF that
                    // modifies an existing field ignores its FCWs (below).
                    if (++nfcws <= kMaxFcws) fcws.push_back(uint16_t((d[i] << 8) | d[i + 1]));
                    i += 2;
                }
            }
            need(3);
            const uint8_t attr = d[i];
            int len = (d[i + 1] << 8) | d[i + 2];
            i += 3;
            if ((attr & 0xE0) != 0x20) throw Error{kSenseFieldAttr};
            const int start = addr + 1;
            if (start < 0 || start >= size()) throw Error{kSenseFieldAddress};
            // FR 15-17/18: an SF at an existing entry's start modifies its
            // FFW and leading attribute. Its FCWs are ignored (FR 15-21),
            // and so is its length: FR names only those two, so neither is
            // checked.
            const auto it = input ? std::find_if(fields_.begin(), fields_.end(),
                                                 [&](const Field& f) { return f.start == start; })
                                  : fields_.end();
            const bool modify = input && it != fields_.end();
            if (modify) len = it->length;
            if (input && !modify) {
                if (nfcws > kMaxFcws) throw Error{kSenseFormatOverflow};
                if (len < 1) throw Error{kSenseFieldLength};
            }
            // RFC 1205 5.2: a Row 1/Column 1 input field has no attribute
            // position, so it may not be nondisplay. The RFC names no sense
            // code; the invalid-attribute one is used [design].
            if (input && addr < 0 && attr_nondisplay(attr)) throw Error{kSenseFieldAttr};
            // A signed numeric field is at least 2 long (FR 15-20).
            if (input && ((ffw >> 8) & 0x07) == 7 && len < 2) throw Error{kSenseFieldLength};
            if (start + len > size()) throw Error{kSenseFieldPastEnd};
            if (input) check_continued_entry(ffw, modify ? it->fcws : fcws);
            if (input) {
                // A new field must come after the last one on the screen.
                // Its leading attribute may be that field's ending attribute.
                // FR does not say that a field before it is refused, nor
                // with which code: 10050126 is the engine's choice [design].
                if (!modify && !fields_.empty() && start - 1 < fields_.back().end())
                    throw Error{kSenseFieldAddress};
                if (!modify && fields_.size() >= 256) throw Error{kSenseFormatOverflow};
                if (addr >= 0) set_ch(addr, attr);
                lock_keyboard();
                insert_ = false;
                pending_aid_ = 0;
                if (modify) {
                    it->ffw = ffw;
                    it->attr = attr;
                } else {
                    Field f;
                    f.start = start;
                    f.length = len;
                    f.ffw = ffw;
                    f.fcws = std::move(fcws);
                    f.attr = attr;
                    fields_.push_back(std::move(f));
                    if (start + len < size()) set_ch(start + len, 0x20);   // ending attribute
                }
            } else if (addr >= 0) {
                set_ch(addr, attr);
            }
            addr = start;
            have_sf = true;
            sba_since_sf = false;
            sf_next = start + len;
            break;
        }
        case 0x15: {  // WDSF (FR 15-34): GUI constructs, not claimed
            need(2);
            const size_t ll = (size_t(d[i]) << 8) | d[i + 1];
            // At least the length, class and type; at most 8191 (FR 15-34).
            if (ll < 4 || ll > 8191) throw Error{kSenseSfLength};
            need(ll);
            // No GUI support is claimed in the Query reply, so no class and
            // type is valid: refused like an unclaimed WSF (FR 13-32).
            TN_LOG("tn5250", Info, "WDSF class %02X type %02X refused", d[i + 2], d[i + 3]);
            throw Error{kSenseSfClassType};
        }
        default:  // data: characters, attributes and the low controls FR 15.6.2 allows
            if (b == 0xFF) throw Error{kSenseWriteFF};
            if (addr < 0 || addr >= size()) throw Error{kSenseWritePastEnd};
            set_ch(addr++, b);
            break;
        }
    }
    apply_cc1(cc1, mc);
}

void Engine::cmd_write_error_code(const std::vector<uint8_t>& d, size_t& i, bool window) {
    int sc = 0, ec = cols_ - 1;
    if (window) {  // FR 15-104
        if (i + 2 > d.size()) throw Error{kSensePrematureEnd};
        sc = d[i] - 1;
        ec = d[i + 1] - 1;
        i += 2;
        if (sc < 0 || ec <= sc || ec >= cols_) throw Error{kSenseWecwRowCol};
    }
    // "A parameter error negative response results if either an IC order or
    // data does not follow" (FR 15-103); the code is not given there. It is
    // refused before anything changes.
    if (i >= d.size() || d[i] == 0x04) throw Error{kSensePrematureEnd};
    count_cells(size_t(cols_));
    // Step 1 (FR 15-103): pre-help error state; the lock state is cleared
    // if the station is locked and not in post-help error state, so after
    // Reset the operator can key again.
    const bool post_help = error_ == ErrorState::PostHelp;
    const bool was_locked = locked_;
    enter_error_state();
    if (was_locked && !post_help) locked_before_error_ = false;
    const int row = error_row();
    error_code_ = 0;
    insert_ = false;
    pending_aid_ = 0;                        // step 4
    host_error_col_ = sc;
    // Step 3: the line (or the window's part of it) is cleared, extended
    // attributes included: column 1 gets a normal one.
    for (int c = sc; c <= ec; ++c) {
        set_ch(row * cols_ + c, kNull);
        set_ext(row * cols_ + c, 0, 0);
    }
    bool ic = false;
    int col = sc;
    while (i < d.size() && d[i] != 0x04) {
        // Step 2: an optional IC order. The syntax diagram shows it first,
        // but step 3 puts on the error line all the data "other than the
        // 3-byte IC order", and OS/400 (V4R5, DDS ERRMSG) sends it after
        // the 80-column message. One IC order, wherever it comes; it moves
        // the cursor only, not the system IC address.
        if (d[i] == 0x13 && !ic) {
            if (i + 3 > d.size()) throw Error{kSensePrematureEnd};
            const uint8_t r = d[i + 1], c = d[i + 2];
            if (r < 1 || r > rows_ || c < 1 || c > cols_) throw Error{kSenseRowCol};
            set_cursor((r - 1) * cols_ + (c - 1));
            // "All past knowledge of processing at the former cursor
            // location disappears": no field is being keyed any more, so
            // its exit checks do not run when the cursor next moves.
            active_field_ = -1;
            fer_wait_ = false;
            i += 3;
            ic = true;
            continue;
        }
        const uint8_t b = d[i++];
        if (col <= ec) set_ch(row * cols_ + col++, b);
    }
    changed();
}

void Engine::cmd_read(uint8_t cmd, uint8_t cc0, uint8_t cc1) {
    // The control characters act after the read is serviced (FR 15-105,
    // 15-106): an AID held while no read was outstanding (FR 16.2.1) is
    // answered first, with the fields as the operator left them, and then
    // CC0 and CC1 take effect, both of them.
    if (pending_aid_) {
        count_reply();
        answer_read(kOpPutGet, cmd, pending_aid_, false);
        pending_aid_ = 0;
        clear_read();
        apply_cc0(cc0);
        apply_cc1(cc1, -1);
    } else {
        // No AID yet: the read waits for one, and its control characters
        // wait with it (send_aid applies them). Applied now, a CC0 that
        // locks the keyboard (SST's Hardware Service Manager sends 20 00)
        // would lock out the AID the read needs [observed: issue #25].
        read_cmd_ = cmd;
        read_cc0_ = cc0;
        read_cc1_ = cc1;
        ++input_read_epoch_;
    }
}

void Engine::clear_read() {
    read_cmd_ = 0;
    read_cc0_ = 0;
    read_cc1_ = 0;
}

void Engine::cmd_roll(uint8_t b1, uint8_t top, uint8_t bottom) {
    const HostWriting writing(host_writing_);
    const int n = b1 & 0x1F;
    const bool down = (b1 & 0x80) != 0;
    if (top == 0 || bottom > rows_ || top >= bottom || n > bottom - top) throw Error{kSenseRollParam};
    if (n == 0) return;
    count_cells(size_t((bottom - top + 1) * cols_));
    const int t = top - 1, btm = bottom - 1;
    std::vector<Cell> old(cells_.begin() + t * cols_, cells_.begin() + (btm + 1) * cols_);
    // Rows move by n; vacated rows keep their old contents (FR 15.25).
    for (int r = t; r <= btm; ++r) {
        const int src = down ? r - n : r + n;
        if (src < t || src > btm) continue;
        for (int c = 0; c < cols_; ++c) {
            const Cell& s = old[size_t((src - t) * cols_ + c)];
            set_ch(r * cols_ + c, s.ch);
            set_ext(r * cols_ + c, s.ext_primary, s.ext_color);
        }
    }
}

namespace {
// The continued entry segment a field's FCWs define (FR 15-24/25). Word wrap
// (8680) and continued entry (8601-8603) are both FCWs of type 86, and only
// the first FCW of a type is used (FR 15-21). A low byte with its top bit
// set is word wrap; otherwise its bits 6-7 are the segment: 1 first, 2 last,
// 3 middle, and B'00' not valid (-1). 0: no continued entry.
int continued_segment(const std::vector<uint16_t>& fcws) {
    for (uint16_t w : fcws)
        if ((w >> 8) == 0x86) {
            if (w & 0x80) return 0;
            const int seg = w & 0x03;
            return seg ? seg : -1;
        }
    return 0;
}

int first_fcw(const std::vector<uint16_t>& fcws, uint8_t type) {
    for (uint16_t w : fcws)
        if ((w >> 8) == type) return w & 0xFF;
    return -1;
}
} // namespace

void Engine::check_continued_entry(uint16_t ffw, const std::vector<uint16_t>& fcws) const {
    // FR 15-25: segment bits B'00' cause a negative response, and so do
    // resequencing on a screen with continued entry fields, and a first
    // segment that is self-check, right adjust, I/O attention, signed
    // numeric, mandatory fill, selector light pen or MSR. FR names no code:
    // 10050135, continued entry field segment not valid (FR 13-33). The
    // checks apply to a new field and to an SF that modifies one (its new
    // FFW against the FCWs it has).
    const int seg = continued_segment(fcws);
    if (seg < 0) throw Error{kSenseContinuedEntry};
    const bool resequenced = resequence_ != 0 || first_fcw(fcws, 0x80) >= 0 ||
        std::any_of(fields_.begin(), fields_.end(), [](const Field& f) { return f.fcw(0x80) >= 0; });
    const bool continued = seg > 0 ||
        std::any_of(fields_.begin(), fields_.end(), [](const Field& f) { return continued_segment(f.fcws) > 0; });
    if (continued && resequenced) throw Error{kSenseContinuedEntry};
    if (seg != 1) return;
    const int shift = (ffw >> 8) & 0x07, adjust = ffw & 0x07;
    const int pen = first_fcw(fcws, 0x81);   // MSR 01, light pen 02, both 03, I/O attention 06
    if (shift == 7 || adjust >= 5 || first_fcw(fcws, 0xB1) >= 0 ||
        pen == 0x01 || pen == 0x02 || pen == 0x03 || pen == 0x06)
        throw Error{kSenseContinuedEntry};
}

void Engine::cmd_write_structured_field(const std::vector<uint8_t>& d, size_t& i) {
    // FR 15.27.2 says 5250 QUERY is the last command of its chain; every
    // WSF is taken so [design], so structured fields run to the end of the
    // record. An 04 here is the high byte of a
    // length, not the ESC of another command.
    // Every structured field is checked before any Query is answered, so a
    // record that is refused gets only the negative response.
    int queries = 0;
    while (i < d.size()) {
        if (i + 4 > d.size()) throw Error{kSensePrematureEnd};
        const size_t ll = (size_t(d[i]) << 8) | d[i + 1];
        if (ll < 4) throw Error{kSenseSfLength};
        if (i + ll > d.size()) throw Error{kSensePrematureEnd};
        const uint8_t cls = d[i + 2], type = d[i + 3];
        if (cls == 0xD9 && type == 0x70) {
            // 5250 QUERY: LL 0005, F1 00 (FR 15-133, Table 87).
            if (ll != 5) throw Error{kSenseSfLength};
            if (d[i + 4] != 0x00) throw Error{kSenseSfParameter};
            count_reply();
            ++queries;
        } else {
            // Query Station State, text support, pass-through and the rest
            // are not claimed in the Query reply: class/type not valid
            // (FR 13-32), so a host waiting for an answer gets one.
            TN_LOG("tn5250", Info, "structured field class %02X type %02X refused", cls, type);
            throw Error{kSenseSfClassType};
        }
        i += ll;
    }
    for (int q = 0; q < queries; ++q) send(kOpNoOp, 0, query_reply());
}

std::vector<uint8_t> Engine::query_reply() const {
    // FR 15.27.2 Tables 88 and 89, preceded by cursor 0000 and AID 88 (FR
    // 15.27, RFC 1205 section 5). The controller class 0600 is RFC 1205's
    // "other WSF or any other 5250 emulator", which is what we are.
    std::vector<uint8_t> r{0x00, 0x00, 0x88};
    put16(r, 0x0044);
    r.insert(r.end(), {0xD9, 0x70, 0x80});
    put16(r, 0x0600);                                   // controller hardware class
    r.insert(r.end(), {0x01, 0x03, 0x00});              // code level
    r.insert(r.end(), 16, 0x00);                        // reserved
    r.push_back(0x01);                                  // display station
    for (size_t k = 0; k < 4; ++k) r.push_back(ebcdic_invariant(k < opt_.machine_type.size() ? opt_.machine_type[k] : ' '));
    for (size_t k = 0; k < 3; ++k) r.push_back(ebcdic_invariant(k < opt_.model.size() ? opt_.model[k] : ' '));
    r.push_back(opt_.keyboard_id);
    r.push_back(0x00);                                  // extended keyboard ID
    r.push_back(0x00);                                  // reserved
    r.insert(r.end(), 4, 0x00);                         // serial number
    put16(r, 0x0100);                                   // 256 input fields
    r.push_back(0x00);                                  // no WSC customization
    r.insert(r.end(), 2, 0x00);                         // reserved
    // Device capabilities, 22 bytes (FR 15-134 to 15-139). Byte 0: Read MDT
    // Alternate (0x20), PA1/PA2 (0x10), PA3 (0x08), MC/TD/transparent FCW
    // (0x02), Read Modified Immediate Alternate (0x01), and row 1/column 1
    // fields (0x40): FR calls B'01' "limited support" without saying what
    // the limit is, RFC 1205 section 5 calls the same value "Row 1/Col 1
    // support" and section 5.2 defines the field, which is what the engine
    // implements [observed: OS/400 V5R2 accepts the reply]. Byte 1:
    // 27x132 (0x20) when the type has it, 24x80 (0x10) always, colour
    // (0x01). Byte 4 bit 7: WRITE ERROR CODE TO WINDOW (0x01). Nothing else:
    // no extended attributes, enhanced interface, DBCS or graphics.
    r.push_back(0x7B);
    r.push_back(uint8_t(0x10 | (opt_.wide ? 0x20 : 0) | (opt_.color ? 0x01 : 0)));
    r.insert(r.end(), {0x00, 0x00, 0x01});      // bytes 2, 3, 4
    r.insert(r.end(), 17, 0x00);
    return r;
}

// ---------------------------------------------------------------------------
// Inbound data (FR 15.10-15.20)

bool Engine::aid_includes_data(uint8_t aid, uint8_t cmd) const {
    // Read Input (and the immediate reads): Enter / Record Advance, Roll Up,
    // Down, Left, Right, PF keys unless masked, light pen and forward edge
    // trigger auto enter (FR 15-105). Read MDT and MDT Alternate: Enter,
    // Roll Up / Down and the PF keys only (FR 15-106).
    const bool mdt_read = cmd == 0x52 || cmd == 0x82;
    switch (aid) {
    case 0xF1: case 0xF4: case 0xF5: return true;
    case 0xD9: case 0xDA: case 0x3F: case 0x50: return !mdt_read;
    default: break;
    }
    int pf = 0;
    if (aid >= 0x31 && aid <= 0x3C) pf = aid - 0x30;
    else if (aid >= 0xB1 && aid <= 0xBC) pf = aid - 0xB0 + 12;
    if (pf == 0) return false;
    return (pf_no_data_ & (1u << (pf - 1))) == 0;
}

std::vector<int> Engine::field_order(bool* loop) const {
    if (loop) *loop = false;
    std::vector<int> out;
    const int n = int(fields_.size());
    if (resequence_ == 0 || resequence_ > n) {
        for (int k = 0; k < n; ++k) out.push_back(k);
        return out;
    }
    // Resequencing chain (FR 15.6.12.2): start at the SOH's field number,
    // follow 80nn FCWs (missing = next field), stop at 80FF or a loop.
    std::vector<bool> seen(size_t(n), false);
    int k = resequence_;
    while (k >= 1 && k <= n) {
        if (seen[size_t(k - 1)]) {
            // A closed loop is a resequencing error (FR 15-23).
            if (loop) *loop = true;
            break;
        }
        seen[size_t(k - 1)] = true;
        out.push_back(k - 1);
        const int nx = fields_[size_t(k - 1)].fcw(0x80);
        if (nx == 0xFF) break;
        k = nx >= 0 ? nx : k + 1;
    }
    return out;
}

std::vector<uint8_t> Engine::field_data(const Field& f, bool keep_nulls, bool pad) const {
    std::vector<uint8_t> v;
    if (f.transparent()) {
        for (int a = f.start; a < f.end(); ++a) v.push_back(cells_[size_t(a)].ch);
        return v;
    }
    const bool sn = f.signed_numeric() && f.length >= 2;
    const int dn = sn ? f.length - 1 : f.length;
    for (int a = f.start; a < f.start + dn; ++a) v.push_back(cells_[size_t(a)].ch);
    if (sn && cells_[size_t(f.end() - 1)].ch == kMinus) {
        // Negative: the zone of the second-to-last position becomes D,
        // whatever it holds (FR 15-105); the sign itself is never sent.
        uint8_t& last = v.back();
        last = uint8_t(0xD0 | (last & 0x0F));
    }
    if (!pad)
        while (!v.empty() && v.back() == kNull) v.pop_back();
    if (!keep_nulls)
        for (uint8_t& b : v)
            if (b == kNull) b = kBlank;
    return v;
}

void Engine::answer_read(uint8_t opcode, uint8_t cmd, uint8_t aid, bool immediate) {
    std::vector<uint8_t> out;
    if (!build_read_reply(cmd, aid, immediate, out)) {
        // A 5494 reports the error in a LUSTAT (00000103, FR 13-13), which
        // TN5250 does not have; the nearest is a negative response with the
        // data stream sense code for it [design].
        TN_LOG("tn5250", Warn, "resequencing loop: no read data");
        send_negative(kSenseResequence);
        return;
    }
    send(opcode, 0, std::move(out));
}

bool Engine::build_read_reply(uint8_t cmd, uint8_t aid, bool immediate, std::vector<uint8_t>& out) const {
    const int cur = immediate ? cursor_ : (pending_aid_ ? pending_aid_cursor_ : cursor_);
    out = {uint8_t(cur / cols_ + 1), uint8_t(cur % cols_ + 1), aid};
    if (!immediate && !aid_includes_data(aid, cmd)) return true;
    bool loop = false;
    const auto order = field_order(&loop);
    if (loop) return false;
    if (cmd == 0x42 || cmd == 0x72) {
        if (cmd == 0x42) {
            bool any = false;
            for (const Field& f : fields_) any = any || f.mdt();
            if (!any) return true;
        }
        for (int k : order) {
            const auto v = field_data(fields_[size_t(k)], false, true);
            out.insert(out.end(), v.begin(), v.end());
        }
        return true;
    }
    // 52 Read MDT, 82 Read MDT Alternate, 83 Read Modified Immediate Alternate.
    const bool keep_nulls = cmd != 0x52;
    for (int k : order) {
        const Field& f = fields_[size_t(k)];
        if (!f.mdt()) continue;
        out.push_back(0x11);
        out.push_back(uint8_t(f.start / cols_ + 1));
        out.push_back(uint8_t(f.start % cols_ + 1));
        const auto v = field_data(f, keep_nulls, false);
        if (f.transparent()) {
            out.push_back(0x10);
            put16(out, unsigned(v.size()));
        }
        out.insert(out.end(), v.begin(), v.end());
    }
    return true;
}

// ---------------------------------------------------------------------------
// Save / restore image. Our own format; the host stores it opaquely.
//   'T' '3' '4' 'S' version length(2, whole image)
//   rows cols(2) cursor(2) ic(2, FFFF none)
//   locked insert blink error error_code(2) locked_before_error unlock_after_reset
//   unlock_after_reset_move active_error_row(FF none) host_error_col(FF none)
//   soh_flags resequence error_row pf_no_data(3) read_cmd read_cc0 read_cc1
//   pending_aid aid_cursor(2)
//   active_field(2, FFFF none) fer_wait
//   field count(2) { start(2) length(2) ffw(2) attr fcw_count fcw(2)... }
//   RLE(ch plane) RLE(ext primary) RLE(ext colour)
//   saved error line: count(2), then RLE(ch) RLE(primary) RLE(colour)
// With at most 256 fields of kMaxFcws FCWs each the image stays under 32 KiB,
// so the 16-bit lengths cannot wrap; Save Screen checks kMaxImageSize anyway.

std::vector<uint8_t> Engine::save_image() const {
    std::vector<uint8_t> v{'T', '3', '4', 'S', kImageVersion, 0, 0};
    v.push_back(uint8_t(rows_));
    put16(v, unsigned(cols_));
    put16(v, unsigned(cursor_));
    put16(v, ic_ < 0 ? 0xFFFFu : unsigned(ic_));
    v.push_back(locked_);
    v.push_back(insert_);
    v.push_back(blink_);
    v.push_back(uint8_t(error_));
    put16(v, error_code_);
    v.push_back(locked_before_error_);
    v.push_back(unlock_after_reset_);
    v.push_back(unlock_after_reset_move_);
    v.push_back(active_error_row_ < 0 ? 0xFF : uint8_t(active_error_row_));
    v.push_back(host_error_col_ < 0 ? 0xFF : uint8_t(host_error_col_));
    v.push_back(soh_flags_);
    v.push_back(resequence_);
    v.push_back(uint8_t(error_row_header_));
    v.push_back(uint8_t(pf_no_data_ >> 16));
    v.push_back(uint8_t(pf_no_data_ >> 8));
    v.push_back(uint8_t(pf_no_data_));
    v.push_back(read_cmd_);
    v.push_back(read_cc0_);
    v.push_back(read_cc1_);
    v.push_back(pending_aid_);
    put16(v, unsigned(pending_aid_cursor_));
    put16(v, active_field_ < 0 ? 0xFFFFu : unsigned(active_field_));
    v.push_back(fer_wait_);
    put16(v, unsigned(fields_.size()));
    for (const Field& f : fields_) {
        put16(v, unsigned(f.start));
        put16(v, unsigned(f.length));
        put16(v, f.ffw);
        v.push_back(f.attr);
        const size_t nfcw = std::min(f.fcws.size(), kMaxFcws);
        v.push_back(uint8_t(nfcw));
        for (size_t w = 0; w < nfcw; ++w) put16(v, f.fcws[w]);
    }
    auto planes = [&](const std::vector<Cell>& cells) {
        std::vector<uint8_t> a, b, c;
        for (const Cell& x : cells) {
            a.push_back(x.ch);
            b.push_back(x.ext_primary);
            c.push_back(x.ext_color);
        }
        rle_encode(v, a);
        rle_encode(v, b);
        rle_encode(v, c);
    };
    planes(cells_);
    put16(v, unsigned(saved_error_line_.size()));
    planes(saved_error_line_);
    v[5] = uint8_t(v.size() >> 8);
    v[6] = uint8_t(v.size());
    return v;
}

bool Engine::restore_image(const uint8_t* p, size_t n, size_t& used, bool dry_run) {
    if (n < 7 || p[0] != 'T' || p[1] != '3' || p[2] != '4' || p[3] != 'S' || p[4] != kImageVersion) return false;
    const size_t len = (size_t(p[5]) << 8) | p[6];
    if (len > n || len < 7) return false;
    Reader rd(p + 7, len - 7);
    const int r = rd.u8();
    const int c = int(rd.u16());
    if (!((r == 24 && c == 80) || (r == 27 && c == 132 && opt_.wide))) return false;
    const int sz = r * c;
    const int cursor = int(rd.u16());
    const unsigned ic = rd.u16();
    const bool locked = rd.u8() != 0;
    const bool insert = rd.u8() != 0;
    const bool blink = rd.u8() != 0;
    const uint8_t err = rd.u8();
    const uint16_t err_code = uint16_t(rd.u16());
    const bool lbe = rd.u8() != 0;
    const bool uar = rd.u8() != 0;
    const bool uarm = rd.u8() != 0;
    const uint8_t aer = rd.u8();
    const uint8_t hec = rd.u8();
    const uint8_t sohf = rd.u8();
    const uint8_t reseq = rd.u8();
    const int erow = rd.u8();
    uint32_t pf = uint32_t(rd.u8()) << 16;
    pf |= uint32_t(rd.u8()) << 8;
    pf |= rd.u8();
    const uint8_t rcmd = rd.u8();
    const uint8_t rcc0 = rd.u8();
    const uint8_t rcc1 = rd.u8();
    const uint8_t paid = rd.u8();
    const int pcur = int(rd.u16());
    const unsigned active = rd.u16();
    const bool fer = rd.u8() != 0;
    const unsigned nf = rd.u16();
    if (!rd.ok() || nf > 256 || cursor >= sz || pcur >= sz || (active != 0xFFFF && active >= unsigned(sz)) || err > 2 || (aer != 0xFF && aer >= r) || (hec != 0xFF && hec >= c)) return false;
    std::vector<Field> fields;
    for (unsigned k = 0; k < nf; ++k) {
        Field f;
        f.start = int(rd.u16());
        f.length = int(rd.u16());
        f.ffw = uint16_t(rd.u16());
        f.attr = rd.u8();
        const unsigned nfcw = rd.u8();
        if (nfcw > kMaxFcws) return false;
        for (unsigned w = 0; w < nfcw; ++w) f.fcws.push_back(uint16_t(rd.u16()));
        if (!rd.ok() || f.start + f.length > sz) return false;
        fields.push_back(std::move(f));
    }
    auto planes = [&](std::vector<Cell>& out, size_t count) {
        std::vector<uint8_t> a, b, cc;
        if (!rd.rle(a, count) || !rd.rle(b, count) || !rd.rle(cc, count)) return false;
        out.assign(count, Cell{});
        for (size_t k = 0; k < count; ++k) {
            out[k].ch = a[k];
            out[k].ext_primary = b[k];
            out[k].ext_color = cc[k];
        }
        return true;
    };
    std::vector<Cell> cells, saved;
    if (!planes(cells, size_t(sz))) return false;
    const unsigned ns = rd.u16();
    if (!rd.ok() || (ns != 0 && ns != unsigned(c))) return false;
    if (ns && !planes(saved, ns)) return false;
    if (!rd.ok()) return false;
    if (dry_run) {
        used = len;
        return true;
    }

    rows_ = r;
    cols_ = c;
    cells_ = std::move(cells);
    cursor_ = cursor;
    ic_ = ic == 0xFFFF ? -1 : int(ic);
    locked_ = locked;
    insert_ = insert;
    hex_ = 0;
    blink_ = blink;
    error_ = ErrorState(err);
    error_code_ = err_code;
    locked_before_error_ = lbe;
    unlock_after_reset_ = uar;
    unlock_after_reset_move_ = uarm;
    active_error_row_ = aer == 0xFF ? -1 : int(aer);
    host_error_col_ = hec == 0xFF ? -1 : int(hec);
    soh_flags_ = sohf;
    resequence_ = reseq;
    error_row_header_ = erow;
    pf_no_data_ = pf;
    read_cmd_ = rcmd;
    read_cc0_ = rcmd ? rcc0 : 0;
    read_cc1_ = rcmd ? rcc1 : 0;
    pending_aid_ = paid;
    pending_aid_cursor_ = pcur;
    fields_ = std::move(fields);
    saved_error_line_ = std::move(saved);
    active_field_ = active == 0xFFFF ? -1 : int(active);
    fer_wait_ = fer;
    for (Cell& x : cells_) x.attr = 0;  // force refresh_attrs to recompute
    dirty_ = Rect{};
    dirty_.add(0, 0);
    dirty_.add(rows_ - 1, cols_ - 1);
    changed();
    used = len;
    return true;
}

// ---------------------------------------------------------------------------
// Operator input (FR chapter 16)

int Engine::field_index_at(int addr) const {
    for (size_t k = 0; k < fields_.size(); ++k)
        if (addr >= fields_[k].start && addr < fields_[k].end()) return int(k);
    return -1;
}

int Engine::home_address() const {
    if (ic_ >= 0) return ic_;
    for (const Field& f : fields_)
        if (!f.bypass()) return f.start;
    return 0;
}

int Engine::next_input_field(int from, bool forward) const {
    const int n = int(fields_.size());
    if (forward) {
        for (int k = 0; k < n; ++k)
            if (!fields_[size_t(k)].bypass() && fields_[size_t(k)].start > from) return k;
        for (int k = 0; k < n; ++k)
            if (!fields_[size_t(k)].bypass()) return k;
    } else {
        for (int k = n - 1; k >= 0; --k)
            if (!fields_[size_t(k)].bypass() && fields_[size_t(k)].start < from) return k;
        for (int k = n - 1; k >= 0; --k)
            if (!fields_[size_t(k)].bypass()) return k;
    }
    return -1;
}

void Engine::lock_keyboard() {
    if (!locked_) {
        locked_ = true;
        changed();
    }
    insert_ = false;
    hex_ = 0;
    active_field_ = -1;
    if (error_ != ErrorState::None) {
        // The host locked the keyboard during the error: it stays locked
        // after Reset, and an earlier deferred unlock is superseded.
        locked_before_error_ = true;
        unlock_after_reset_ = false;
    }
}

void Engine::enter_error_state() {
    if (error_ == ErrorState::None) {
        const int row = error_row();
        saved_error_line_.assign(cells_.begin() + row * cols_, cells_.begin() + (row + 1) * cols_);
        locked_before_error_ = locked_;
        unlock_after_reset_ = false;
        active_error_row_ = row;
    }
    error_ = ErrorState::PreHelp;
    // An error ends a hexadecimal entry: in the error state only Reset,
    // Help and Attn act (FR 16.1.5), and Reset must leave the error.
    hex_ = 0;
}

KeyResult Engine::post_error(uint16_t code) {
    enter_error_state();
    const int row = error_row();
    error_code_ = code;
    insert_ = false;
    hex_ = 0;
    ++alarms_;
    // Show the code on the error line: reverse-image attribute, four
    // digits (columns 2-5, which Help sends back), normal attribute.
    for (int c = 0; c < cols_; ++c) set_ch(row * cols_ + c, kNull);
    set_ch(row * cols_, 0x21);
    for (int k = 0; k < 4; ++k) set_ch(row * cols_ + 1 + k, uint8_t(0xF0 | ((code >> (12 - 4 * k)) & 0x0F)));
    set_ch(row * cols_ + 5, 0x20);
    refresh_attrs();
    changed();
    return KeyResult::Error;
}

void Engine::restore_error_line() {
    const int row = error_row();
    const std::vector<Cell> saved = std::move(saved_error_line_);
    saved_error_line_.clear();
    error_ = ErrorState::None;
    error_code_ = 0;
    active_error_row_ = -1;
    host_error_col_ = -1;
    if (int(saved.size()) == cols_)
        for (int c = 0; c < cols_; ++c) {
            const Cell& s = saved[size_t(c)];
            set_ch(row * cols_ + c, s.ch);
            set_ext(row * cols_ + c, s.ext_primary, s.ext_color);
        }
    locked_ = locked_before_error_;
    if (unlock_after_reset_) {
        // The deferred CC1 unlock, the whole process (FR 15-10 note 3):
        // unlock, clear any AID, and move the cursor to the IC position or
        // the first input field, unless CC1 bit 1 said not to.
        locked_ = false;
        pending_aid_ = 0;
        if (unlock_after_reset_move_) relocate_cursor(home_address());
    }
    unlock_after_reset_ = false;
    refresh_attrs();
    changed();
}

bool Engine::right_adjust(Field& f, uint8_t fill) {
    const int first = f.start, last = f.last_enterable();
    int end = last;
    while (end >= first && cells_[size_t(end)].ch == kNull) --end;
    const int shift = last - end;
    if (end < first) {
        for (int a = first; a <= last; ++a) set_ch(a, fill);
        return true;
    }
    if (shift > 0) {
        for (int a = last; a >= first + shift; --a) set_ch(a, cells_[size_t(a - shift)].ch);
        for (int a = first; a < first + shift; ++a) set_ch(a, fill);
    }
    // Leading nulls become the fill character too.
    for (int a = first; a <= last && cells_[size_t(a)].ch == kNull; ++a) set_ch(a, fill);
    return true;
}

// Cursor progression (FCW 88nn, FR 15-30/31): the field a forward field
// exit from field fi goes to, -1 for the next field as usual. Fields are
// numbered from 1 in screen order, bypass fields included. Ignored when
// resequencing is on, for nn = 00 and for an undefined field; a bypass
// target is skipped too [design].
int Engine::progression_target(int fi) const {
    if (resequence_ != 0 || fi < 0) return -1;
    const int cp = fields_[size_t(fi)].fcw(0x88);
    if (cp < 1 || cp > int(fields_.size()) || fields_[size_t(cp - 1)].bypass()) return -1;
    return cp - 1;
}

// The reverse (FR 15-31): a backward field exit from field fi goes to the
// field whose cursor progression FCW targets fi, -1 if none.
int Engine::progression_source(int fi) const {
    if (resequence_ != 0 || fi < 0) return -1;
    for (size_t k = 0; k < fields_.size(); ++k)
        if (fields_[k].fcw(0x88) == fi + 1 && !fields_[k].bypass()) return int(k);
    return -1;
}

// The lowercase letters monocase translates on World Trade keyboards (FR
// 15.6.12.1, the monocase entry: Austria/Germany, Brazil, Denmark, Finland,
// Norway, Portugal, Spain, Spanish-speaking, Sweden): a-umlaut, o-umlaut,
// u-umlaut, a-tilde, c-cedilla, e-acute, o-tilde, a-ring, ae, o-slash,
// n-tilde. FR translates only the letters of the keyboard's own country; the
// engine does not know the country, so it translates all of them [design].
// Alphabetic-only fields accept the same set [hyp]: FR names no letters there.
namespace {
constexpr char32_t kNationalLower[] = {U'\u00E4', U'\u00F6', U'\u00FC', U'\u00E3', U'\u00E7', U'\u00E9',
                                       U'\u00F5', U'\u00E5', U'\u00E6', U'\u00F8', U'\u00F1'};
bool is_national_lower(char32_t u) {
    return std::find(std::begin(kNationalLower), std::end(kNationalLower), u) != std::end(kNationalLower);
}
} // namespace

uint8_t Engine::monocase(uint8_t c) const {
    if (is_lower(c)) return to_upper(c);
    const char32_t u = opt_.codepage ? opt_.codepage->to_unicode(c) : 0;
    uint8_t up = c;
    // Latin-1 lowercase letters are 0x20 above their capitals.
    if (is_national_lower(u) && opt_.codepage->from_unicode(u - 0x20, up)) return up;
    return c;
}

bool Engine::national_letter(uint8_t c) const {
    if (!opt_.codepage) return false;
    const char32_t u = opt_.codepage->to_unicode(c);
    return is_national_lower(u) || is_national_lower(u + 0x20);
}

bool Engine::paste_input_span(int& start, int& end) const {
    const int fi = field_index_at(cursor_);
    if (fi < 0 || insert_ || hex_ || fer_wait_) return false;
    const Field& f = fields_[size_t(fi)];
    // Exclude hidden, bypass and I/O fields and any field which could
    // send an AID simply by being filled. Block paste is not submission.
    if (f.bypass() || attr_nondisplay(f.attr) || f.shift() == 6 ||
        f.auto_enter() || f.fcw(0x85) == 0x01 ||
        cursor_ > f.last_enterable()) return false;
    start = f.start;
    end = f.last_enterable() + 1;
    return true;
}

PasteField Engine::paste_field() const {
    PasteField out;
    const int fi = field_index_at(cursor_);
    if (fi < 0 || insert_ || hex_ || fer_wait_) return out;
    const Field& f = fields_[size_t(fi)];
    // Initially support ordinary overwrite fields. Field-exit-required,
    // signed numeric, right-adjusted and auto-AID fields need separate
    // completion semantics; fail closed instead of submitting data.
    if (f.bypass() || f.shift() == 6 || f.signed_numeric() || f.fer() ||
        f.adjust() != 0 || f.auto_enter() || f.fcw(0x85) == 0x01 ||
        cursor_ > f.last_enterable()) return out;
    out.start = f.start;
    out.end = f.last_enterable() + 1;
    const int cp = progression_target(fi);
    const int n = cp >= 0 ? cp : next_input_field(f.start, true);
    if (n >= 0) out.next = fields_[size_t(n)].start;
    const int next_row = (cursor_ / cols_ + 1) * cols_;
    for (const Field& candidate : fields_) {
        if (!candidate.bypass() && candidate.start >= next_row) {
            out.newline = candidate.start;
            break;
        }
    }
    if (out.newline < 0) {
        const int first = next_input_field(-1, true);
        if (first >= 0) out.newline = fields_[size_t(first)].start;
    }
    // Never disclose the actual contents or occupied length of hidden
    // fields. Clearing their suffix always uses the entire remaining span.
    if (attr_nondisplay(f.attr)) out.tail = out.end - cursor_;
    else {
        for (int a = out.end - 1; a >= cursor_; --a) {
            const uint8_t ch = cells_[size_t(a)].ch;
            if (ch != kNull && ch != kBlank) { out.tail = a - cursor_ + 1; break; }
        }
    }
    return out;
}

bool Engine::input_capable(int addr) const {
    const int fi = field_index_at(addr);
    return fi >= 0 && !fields_[size_t(fi)].bypass();
}

// Where a cursor key moves the cursor: one position or row, wrapping. With
// SOH flag bit 3 the cursor may move only to input-capable positions (FR
// 15-13): left and right go on to the next such position; up and down go
// row by row to the input position nearest the column [design: FR does not
// say how]. With no input position the cursor stays.
int Engine::cursor_key_target(int delta) const {
    const int sz = size();
    const int plain = ((cursor_ + delta) % sz + sz) % sz;
    if (!(soh_flags_ & 0x10)) return plain;
    if (delta == 1 || delta == -1) {
        for (int k = 1, a = plain; k <= sz; ++k, a = ((a + delta) % sz + sz) % sz)
            if (input_capable(a)) return a;
        return cursor_;
    }
    const int col = cursor_ % cols_;
    const int step = delta > 0 ? 1 : -1;
    for (int k = 1; k <= rows_; ++k) {
        const int row = ((cursor_ / cols_ + step * k) % rows_ + rows_) % rows_;
        int best = -1;
        for (int c = 0; c < cols_; ++c)
            if (input_capable(row * cols_ + c) && (best < 0 || std::abs(c - col) < std::abs(best - col))) best = c;
        if (best >= 0) return row * cols_ + best;
    }
    return cursor_;
}

std::vector<uint8_t> Engine::field_contents(const Field& f) const {
    std::vector<uint8_t> v;
    for (int a = f.start; a <= f.last_enterable(); ++a) v.push_back(cells_[size_t(a)].ch);
    return v;
}

uint16_t Engine::completion_error(const Field& f, const std::vector<uint8_t>& v, bool exit_key) const {
    if (f.adjust() == 7) {
        // Mandatory fill: completely filled, or nothing in it (FR 15-20).
        const size_t filled = size_t(std::count_if(v.begin(), v.end(), [](uint8_t c) { return c != 0x00; }));
        if (filled != 0 && filled != v.size()) return exit_key ? kErrMandatoryFillExit : kErrMandatoryFill;
    }
    const int sc = f.fcw(0xB1);
    // Self-check fields hold at most 33 positions (a signed numeric field 32
    // digits and its sign). A 5494 reports a longer one in a LUSTAT (FR
    // 15-24), and Table 40 lists the data-stream sense 10050187 for it, which
    // the engine could send; it neither checks nor refuses one [design].
    // v is without the sign position.
    const size_t limit = f.signed_numeric() ? 32 : 33;
    if ((sc == 0x40 || sc == 0xA0) && v.size() <= limit && !self_check_ok(v, sc == 0x40)) return kErrSelfCheck;
    return 0;
}

KeyResult Engine::leave_active_field(int to) {
    if (active_field_ < 0) return KeyResult::Accepted;
    const int fi = field_index_at(active_field_);
    if (fi < 0 || fields_[size_t(fi)].start != active_field_) {
        active_field_ = -1;
        return KeyResult::Accepted;
    }
    const Field& f = fields_[size_t(fi)];
    if (to >= f.start && to < f.end()) return KeyResult::Accepted;   // still in it
    if (const uint16_t e = completion_error(f, field_contents(f), false)) return post_error(e);
    active_field_ = -1;
    return KeyResult::Accepted;
}

uint16_t Engine::active_field_error() const {
    // FR 16.2.1.2/16.2.1.7 and UG 0014/0015/0020: in an active field, mandatory fill
    // and self-check must be complete, and an active right-adjust field must
    // be exited with Field Exit/+/- first.
    const int fi = field_index_at(cursor_);
    if (fi < 0 || fields_[size_t(fi)].start != active_field_) return 0;
    const Field& f = fields_[size_t(fi)];
    if (const uint16_t e = completion_error(f, field_contents(f), false)) return e;
    if (f.adjust() == 5 || f.adjust() == 6) return kErrRightAdjustKey;
    return 0;
}

KeyResult Engine::aid_checks(Aid aid) {
    if (const uint16_t e = active_field_error()) return post_error(e);
    // With the master MDT on, an unentered mandatory enter field stops the
    // AID and gets the cursor (FR 16-6 step 3; UG 0007).
    if (aid_includes_data(uint8_t(aid))) {
        bool master = false;
        for (const Field& f : fields_) master = master || f.mdt();
        if (master)
            for (const Field& f : fields_)
                if (!f.bypass() && f.mandatory_enter() && !f.mdt()) {
                    relocate_cursor(f.start);
                    return post_error(kErrMandatoryEnterAid);
                }
    }
    return send_aid(aid);
}

KeyResult Engine::advance_after_field(int fi) {
    const Field& f = fields_[size_t(fi)];
    active_field_ = -1;   // exited
    if (f.auto_enter()) return aid_checks(Aid::Enter);   // as if Enter were pressed
    // Forward edge trigger "has the same function as the auto enter" with
    // its own AID (FR 15.6.12.2): the same checks.
    if (f.fcw(0x85) == 0x01) return aid_checks(Aid::ForwardEdgeTrigger);
    const int cp = progression_target(fi);
    if (cp >= 0) {
        set_cursor(fields_[size_t(cp)].start);
        return KeyResult::Accepted;
    }
    const int nf = next_input_field(f.start, true);
    set_cursor(nf >= 0 ? fields_[size_t(nf)].start : home_address());
    return KeyResult::Accepted;
}

KeyResult Engine::key_data(uint8_t c) {
    if (error_ != ErrorState::None || locked_) return KeyResult::Ignored;
    if (hex_ != 0) return hex_digit(c);
    return enter_data(c, Entry::Typed);
}

// Hexadecimal entry (FR 16.2.3.5; UG 0023): two hex digits make one
// character, X'40' to X'FE'. The first digit is 4-9 or A-F, the second 0-9
// or A-F; anything else is error 0023.
KeyResult Engine::hex_digit(uint8_t c) {
    int v = -1;
    if (is_digit(c)) v = c & 0x0F;
    else if ((c >= 0xC1 && c <= 0xC6) || (c >= 0x81 && c <= 0x86)) v = 9 + (c & 0x0F);
    if (hex_ == 1) {
        if (v < 4) return post_error(kErrHexEntry);
        hex_high_ = uint8_t(v);
        hex_ = 2;
        return KeyResult::Accepted;
    }
    const int ch = v < 0 ? -1 : (hex_high_ << 4 | v);
    hex_ = 0;
    if (ch < 0 || ch == 0xFF) return post_error(kErrHexEntry);
    return enter_data(uint8_t(ch), Entry::Hex);
}

KeyResult Engine::enter_data(uint8_t c, Entry how) {
    const int fi = field_index_at(cursor_);
    if (fi < 0 || fields_[size_t(fi)].bypass()) return post_error(kErrProtected);
    Field& f = fields_[size_t(fi)];
    if (fer_wait_) return post_error(kErrExitKey);
    if (f.signed_numeric() && cursor_ > f.last_enterable()) return post_error(kErrSignPosition);
    // A hexadecimal entry is not valid in an alphabetic-only, numeric-only,
    // digits-only, signed numeric or I/O field (FR 16.2.3.5; UG 0023).
    if (how == Entry::Hex && (f.shift() == 1 || f.shift() == 3 || f.shift() >= 5)) return post_error(kErrHexEntry);
    uint8_t ch = how == Entry::Typed && f.monocase() ? monocase(c) : c;
    // Field Mark is taken in any field that allows it (FR 16.3.3.2); the
    // field type is not checked, except that an I/O field takes no keyboard
    // data at all [design: FR does not say].
    switch (how == Entry::Typed || f.shift() == 6 ? f.shift() : 0u) {
    case 1:  // alphabetic only: A-Z, comma, period, dash, blank (FR 15-19), the
             // apostrophe (UG 0008) and World Trade letters (FR 15-19)
        if (!(is_lower(ch) || is_upper(ch) || national_letter(ch) || ch == 0x6B || ch == 0x4B ||
              ch == kMinus || ch == kBlank || ch == 0x7D))
            return post_error(kErrAlphaOnly);
        break;
    case 3:  // numeric only
        if (!(is_digit(ch) || ch == 0x4E || ch == 0x6B || ch == 0x4B || ch == kMinus || ch == kBlank))
            return post_error(kErrNumericOnly);
        break;
    case 5:  // digits only
        if (!is_digit(ch)) return post_error(kErrDigitsOnly);
        break;
    case 7:  // signed numeric
        if (!is_digit(ch)) return post_error(kErrSignedNumeric);
        break;
    case 6:  // I/O: only MSR or light pen may enter data
        return post_error(kErrDataNotAllowed);
    default: break;
    }
    const int last = f.last_enterable();
    if (insert_) {
        // Insert needs a free last position. FR says null; a blank is
        // accepted too, as screens often pad fields with blanks [design].
        // The last character of a field cannot be entered in insert mode
        // (UG 0012): it would leave the field, which insert mode forbids.
        const uint8_t tail = cells_[size_t(last)].ch;
        if (cursor_ == last || (tail != kNull && tail != kBlank)) return post_error(kErrInsertFull);
        for (int a = last; a > cursor_; --a) set_ch(a, cells_[size_t(a - 1)].ch);
    }
    set_ch(cursor_, ch);
    set_mdt(f);
    active_field_ = f.start;
    KeyResult r = KeyResult::Accepted;
    if (cursor_ < last) {
        set_cursor(cursor_ + 1);
    } else if (f.fer()) {
        fer_wait_ = true;
    } else if (const uint16_t e = completion_error(f, field_contents(f), false)) {
        r = post_error(e);   // filling the last position exits; the field does not check
    } else {
        r = advance_after_field(fi);
    }
    refresh_attrs();
    changed();
    return r;
}

KeyResult Engine::field_exit(Key how) {
    const int fi = field_index_at(cursor_);
    if (fi < 0 || fields_[size_t(fi)].bypass()) return post_error(kErrProtected);
    Field& f = fields_[size_t(fi)];
    // Insert mode must be reset before the operator leaves the field (FR
    // 16.2.3.7; UG 0013).
    if (insert_) return post_error(kErrInsertExit);
    // Field- is valid in numeric-only, digits-only and signed numeric fields
    // (UG 0016).
    const bool numeric = f.shift() == 3 || f.shift() == 5 || f.signed_numeric();
    if (how == Key::FieldMinus && !numeric) return post_error(kErrFieldMinus);
    const int last = f.last_enterable();
    const int null_from = fer_wait_ ? last + 1 : cursor_;
    if (f.mandatory_enter() && !f.mdt()) return post_error(kErrMandatoryEnter);
    {
        // The field as the exit will leave it (nulled from the cursor, right
        // adjusted) must be complete: mandatory fill, self-check.
        std::vector<uint8_t> after = field_contents(f);
        for (int a = std::max(null_from, f.start); a <= last; ++a) after[size_t(a - f.start)] = kNull;
        const unsigned adj = f.adjust();
        if (adj == 5 || adj == 6 || f.signed_numeric()) adjust_copy(after, adj == 5 ? 0xF0 : adj == 6 ? kBlank : kNull);
        if (const uint16_t e = completion_error(f, after, true)) return post_error(e);
    }
    const bool zone_d = how == Key::FieldMinus && (f.shift() == 3 || f.shift() == 5);
    if (zone_d) {
        // Field- on numeric-only: zone D on the low-order position, which
        // must be a digit (FR 15-20; UG 0026). Digits-only the same [hyp].
        int a = std::min(null_from, last + 1) - 1;
        while (a >= f.start && cells_[size_t(a)].ch == kNull) --a;
        if (a < f.start || !is_digit(cells_[size_t(a)].ch)) return post_error(kErrFieldMinusDigit);
    }
    for (int a = null_from; a <= last; ++a) set_ch(a, kNull);
    set_mdt(f);
    const unsigned adj = f.adjust();
    if (adj == 5 || adj == 6 || f.signed_numeric())
        right_adjust(f, adj == 5 ? 0xF0 : adj == 6 ? kBlank : kNull);
    if (f.signed_numeric()) set_ch(f.end() - 1, how == Key::FieldMinus ? kMinus : kBlank);
    if (zone_d) {
        int a = last;
        while (a >= f.start && cells_[size_t(a)].ch == kNull) --a;
        if (a >= f.start) set_ch(a, uint8_t(0xD0 | (cells_[size_t(a)].ch & 0x0F)));
    }
    fer_wait_ = false;
    return advance_after_field(fi);
}

KeyResult Engine::send_aid(Aid aid) {
    const uint8_t a = uint8_t(aid);
    if (aid == Aid::Enter) qcmd_diagnostic("enter-before", a);
    const bool serviced = read_cmd_ != 0;
    const uint8_t cc0 = read_cc0_, cc1 = read_cc1_;
    if (serviced) {
        answer_read(kOpPutGet, read_cmd_, a, false);
        clear_read();
    } else {
        pending_aid_ = a;
        pending_aid_cursor_ = cursor_;
    }
    lock_keyboard();
    fer_wait_ = false;
    if (serviced) {
        // The read is serviced: now its control characters act (FR 15-105,
        // 15-106), after the AID's lock, as when a held AID answers a read.
        apply_cc0(cc0);
        apply_cc1(cc1, -1);
    }
    changed();
    if (aid == Aid::Enter) qcmd_diagnostic("enter-accepted", a);
    return KeyResult::Accepted;
}

KeyResult Engine::key_aid(Aid aid) {
    if (aid == Aid::Help) return key_function(Key::Help);
    if (aid == Aid::None || aid == Aid::QueryReply) return KeyResult::Ignored;
    if (error_ != ErrorState::None || locked_) return KeyResult::Ignored;
    if (hex_ != 0) return post_error(kErrHexEntry);   // not a hex digit (UG 0023)
    // A Roll key in insert mode is an error (FR 16.2.1.4). FR names no code;
    // 0013, "insert mode; only data keys permitted", is the one that fits
    // [hyp].
    if (insert_ && (aid == Aid::RollUp || aid == Aid::RollDown)) return post_error(kErrInsertExit);
    return aid_checks(aid);
}

KeyResult Engine::key_function(Key key) {
    // In hexadecimal entry only hex digits are valid (UG 0023). Error Reset
    // leaves the mode [design: FR does not say how to abandon an entry], and
    // Attn is a signal key that touches no keyboard state (FR 16.2.2.1), and
    // Test Request is treated the same [design].
    if (hex_ != 0 && key != Key::Attention && key != Key::TestRequest) {
        if (key != Key::Reset) return post_error(kErrHexEntry);
        hex_ = 0;
        changed();
        return KeyResult::Accepted;
    }
    switch (key) {
    case Key::Attention:  // works locked or unlocked (FR 16.2.2)
        send(kOpNoOp, kFlagAtn, {});
        return KeyResult::Accepted;
    case Key::Reset:
        if (error_ != ErrorState::None) {
            restore_error_line();
            return KeyResult::Accepted;
        }
        if (insert_) {
            insert_ = false;
            changed();
            return KeyResult::Accepted;
        }
        return KeyResult::Ignored;
    case Key::Help:
        if (error_ == ErrorState::PreHelp) {
            // RFC 1205: HLP flag, error code as 4-digit packed decimal,
            // taken from error-line columns 2-5 dezoned (FR 15.8).
            const int base = error_row() * cols_;
            uint8_t nib[4];
            for (int k = 0; k < 4; ++k) nib[k] = uint8_t(cells_[size_t(base + 1 + k)].ch & 0x0F);
            send(kOpNoOp, kFlagHlp, {uint8_t(nib[0] << 4 | nib[1]), uint8_t(nib[2] << 4 | nib[3])});
            // In post-help the leading attribute of the error line is
            // highlighted (FR 16.1.6): high intensity, non-blink, in column
            // 1 whatever was there (FR 15-103); after WRITE ERROR CODE TO
            // WINDOW, in the window's start column [design].
            set_ch(base + (host_error_col_ >= 0 ? host_error_col_ : 0), 0x22);
            refresh_attrs();
            error_ = ErrorState::PostHelp;
            changed();
            return KeyResult::Accepted;
        }
        if (error_ != ErrorState::None || locked_) return KeyResult::Ignored;
        return aid_checks(Aid::Help);   // UG 0020 lists Help among the AID keys
    case Key::TestRequest:
        // RFC 1205 section 3: a header-only record with TRQ, the telnet
        // form of the 5494's REQTEST (FR 13). Like Attention it works
        // locked or unlocked.
        send(kOpNoOp, kFlagTrq, {});
        return KeyResult::Accepted;
    case Key::SysReq:
        // RFC 1205 4.3: a header-only record with SRQ; the host answers
        // with Cancel Invite / Save Screen / its menu.
        if (error_ != ErrorState::None) return KeyResult::Ignored;
        // Used to exit a field, Sys Req must find the field's requirements
        // met, or it is an error and Sys Req is ignored (FR 16.2.4.1; UG
        // 0020 lists it for a right-adjust field).
        if (!locked_)
            if (const uint16_t e = active_field_error()) return post_error(e);
        send(kOpNoOp, kFlagSrq, {});
        return KeyResult::Accepted;
    default: break;
    }
    if (error_ != ErrorState::None || locked_) return KeyResult::Ignored;

    const bool keep_fer = key == Key::FieldExit || key == Key::FieldPlus || key == Key::FieldMinus ||
                          key == Key::Insert || key == Key::FieldMark || key == Key::Dup ||
                          key == Key::Hex;
    // Any other key ends the field exit wait, but only once it is accepted:
    // a refused key leaves the cursor on the last position, still waiting
    // (UG 0018).
    const int fi = field_index_at(cursor_);
    const bool in_input = fi >= 0 && !fields_[size_t(fi)].bypass();
    const int sz = size();
    // A key that moves the cursor out of the field the operator is keying
    // in must find that field complete (FR 15-20; UG 0014, 0015).
    // Insert mode must be reset before the cursor leaves the field (FR
    // 16.2.3.7; UG 0013).
    auto leaves_in_insert = [&](int to) {
        return insert_ && in_input && (to < fields_[size_t(fi)].start || to >= fields_[size_t(fi)].end());
    };
    auto move_to = [&](int to) {
        if (leaves_in_insert(to)) return post_error(kErrInsertExit);
        const KeyResult r = leave_active_field(to);
        if (r == KeyResult::Accepted) set_cursor(to);
        return r;
    };
    switch (key) {
    case Key::CursorUp:
        if (move_to(cursor_key_target(-cols_)) != KeyResult::Accepted) return KeyResult::Error;
        break;
    case Key::CursorDown:
        if (move_to(cursor_key_target(cols_)) != KeyResult::Accepted) return KeyResult::Error;
        break;
    case Key::CursorLeft:
    case Key::Backspace:
        if (move_to(cursor_key_target(-1)) != KeyResult::Accepted) return KeyResult::Error;
        break;
    case Key::CursorRight:
        if (move_to(cursor_key_target(1)) != KeyResult::Accepted) return KeyResult::Error;
        break;
    case Key::Home: {
        const int h = home_address();
        if (cursor_ == h) {   // Record Backspace (FR 16.2.3)
            const KeyResult r = aid_checks(Aid::RecordBackspace);
            if (r == KeyResult::Accepted) fer_wait_ = false;
            return r;
        }
        if (move_to(h) != KeyResult::Accepted) return KeyResult::Error;
        break;
    }
    case Key::FieldAdvance: {
        // Forward field exit (FR 15-27): cursor progression applies.
        const int cp = in_input ? progression_target(fi) : -1;
        const int n = cp >= 0 ? cp : next_input_field(cursor_, true);
        if (move_to(n >= 0 ? fields_[size_t(n)].start : 0) != KeyResult::Accepted) return KeyResult::Error;
        break;
    }
    case Key::FieldBackspace: {
        int to;
        if (in_input && cursor_ > fields_[size_t(fi)].start) {
            to = fields_[size_t(fi)].start;
        } else {
            // Backward field exit: to the field whose cursor progression
            // targets this one, if any (FR 15-31), else the previous field.
            const int src = in_input ? progression_source(fi) : -1;
            const int n = src >= 0 ? src : next_input_field(fi >= 0 ? fields_[size_t(fi)].start : cursor_, false);
            to = n >= 0 ? fields_[size_t(n)].start : 0;
        }
        if (move_to(to) != KeyResult::Accepted) return KeyResult::Error;
        break;
    }
    case Key::NewLine: {
        const int next_row = (cursor_ / cols_ + 1) * cols_;
        int target = -1;
        for (const Field& f : fields_)
            if (!f.bypass() && f.start >= next_row) { target = f.start; break; }
        if (target < 0) {
            const int n = next_input_field(-1, true);
            target = n >= 0 ? fields_[size_t(n)].start : next_row % sz;
        }
        if (move_to(target) != KeyResult::Accepted) return KeyResult::Error;
        break;
    }
    case Key::Insert:
        insert_ = !insert_;
        changed();
        break;
    case Key::Hex:
        hex_ = 1;
        changed();
        break;
    case Key::Delete: {
        if (!in_input) return post_error(kErrProtected);
        Field& f = fields_[size_t(fi)];
        const int last = f.last_enterable();
        if (cursor_ > last) return post_error(kErrSignPosition);
        for (int a = cursor_; a < last; ++a) set_ch(a, cells_[size_t(a + 1)].ch);
        set_ch(last, kNull);
        set_mdt(f);
        active_field_ = f.start;
        break;
    }
    case Key::EraseEof: {
        if (!in_input) return post_error(kErrProtected);
        Field& f = fields_[size_t(fi)];
        // Through the end of the field, a signed numeric field's sign
        // position included, and the character attributes of the nulled
        // positions go back to their defaults (FR 16.3.3.1).
        for (int a = cursor_; a < f.end(); ++a) {
            set_ch(a, kNull);
            set_ext(a, 0, 0);
        }
        set_mdt(f);
        active_field_ = f.start;
        break;
    }
    case Key::EraseInput: {
        // Every modified field is cleared to nulls and the cursor goes to
        // the first input field; the MDT bits stay on (FR 16.2.3.3).
        const int n = next_input_field(-1, true);
        const int to = n >= 0 ? fields_[size_t(n)].start : home_address();
        if (leaves_in_insert(to)) return post_error(kErrInsertExit);
        for (Field& f : fields_)
            if (!f.bypass() && f.mdt())
                for (int a = f.start; a < f.end(); ++a) set_ch(a, kNull);
        active_field_ = -1;   // every modified field is empty now
        set_cursor(to);
        break;
    }
    case Key::Dup: {
        if (!in_input) return post_error(kErrProtected);
        Field& f = fields_[size_t(fi)];
        if (!f.dup_enabled()) return post_error(kErrDupNotAllowed);
        // Insert mode refuses Dup whether it leaves the field or, in a field
        // exit required field, waits at its last position: either way it
        // ends the insertion (UG 0013) [design].
        if (insert_) return post_error(kErrInsertExit);
        // Dup enters data (UG 0008-0010, 0024 list it among a field's valid
        // entries), so a field waiting for its exit key refuses it (UG 0018),
        // and in a field exit required field it fills to the last position
        // and waits there like a typed last character (FR 15-19).
        if (fer_wait_) return post_error(kErrExitKey);
        const int last = f.last_enterable();
        for (int a = cursor_; a <= last; ++a) set_ch(a, kDupChar);
        set_mdt(f);
        active_field_ = f.start;
        if (f.fer()) {
            set_cursor(last);
            fer_wait_ = true;
            break;
        }
        if (const uint16_t e = completion_error(f, field_contents(f), false)) return post_error(e);
        if (advance_after_field(fi) == KeyResult::Error) return KeyResult::Error;
        break;
    }
    case Key::FieldMark: {
        if (!in_input) return post_error(kErrProtected);
        Field& f = fields_[size_t(fi)];
        if (!f.dup_enabled()) return post_error(kErrDupNotAllowed);
        // Processed the same as a data character key (FR 16.3.3.2).
        return enter_data(kFieldMarkChar, Entry::FieldMark);
    }
    case Key::FieldExit:
    case Key::FieldPlus:
    case Key::FieldMinus: {
        const KeyResult r = field_exit(key);
        refresh_attrs();
        return r;
    }
    default: return KeyResult::Ignored;
    }
    if (!keep_fer) fer_wait_ = false;
    refresh_attrs();
    changed();
    return KeyResult::Accepted;
}

} // namespace tn5250
} // namespace em34xx
