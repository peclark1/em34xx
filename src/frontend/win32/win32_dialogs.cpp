// SPDX-License-Identifier: GPL-3.0-or-later
#include "frontend/win32/win32_dialogs.hpp"

#include "frontend/win32/resource.h"
#include "em34xx_version.h"
#include "models/model.hpp"
#include "pcl/font.hpp"
#include "tray/host_fonts.hpp"
#include "tray/paper.hpp"
#include "telnet/tls_policy.hpp"
#include "util/fingerprint.hpp"
#include "util/strings.hpp"

#include <commctrl.h>
#include <uxtheme.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <set>
#include <memory>
#include <mutex>
#include <thread>

namespace em34xx {
namespace win32 {

namespace {

HINSTANCE instance() { return GetModuleHandleW(nullptr); }

template <class T>
T* dialog_data(HWND dlg) {
    return reinterpret_cast<T*>(GetWindowLongPtrW(dlg, DWLP_USER));
}

template <class T>
T* init_dialog_data(HWND dlg, LPARAM lp) {
    SetWindowLongPtrW(dlg, DWLP_USER, lp);
    return reinterpret_cast<T*>(lp);
}

void combo_add(HWND dlg, int id, const std::string& text) {
    SendDlgItemMessageW(dlg, id, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(widen(text).c_str()));
}

int combo_sel(HWND dlg, int id) { return int(SendDlgItemMessageW(dlg, id, CB_GETCURSEL, 0, 0)); }
void combo_set_sel(HWND dlg, int id, int i) { SendDlgItemMessageW(dlg, id, CB_SETCURSEL, WPARAM(i), 0); }

void lv_add_column(HWND lv, int index, const wchar_t* title, int width_dlu_px) {
    LVCOLUMNW c;
    ZeroMemory(&c, sizeof c);
    c.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
    c.pszText = const_cast<wchar_t*>(title);
    c.cx = width_dlu_px;
    c.iSubItem = index;
    ListView_InsertColumn(lv, index, &c);
}

void lv_set(HWND lv, int row, int col, const std::string& text) {
    std::wstring w = widen(text);
    if (col == 0) {
        LVITEMW it;
        ZeroMemory(&it, sizeof it);
        it.mask = LVIF_TEXT;
        it.iItem = row;
        it.pszText = &w[0];
        ListView_InsertItem(lv, &it);
    } else {
        ListView_SetItemText(lv, row, col, &w[0]);
    }
}

int lv_selected(HWND lv) { return ListView_GetNextItem(lv, -1, LVNI_SELECTED); }

void lv_select(HWND lv, int row) {
    if (row < 0) return;
    ListView_SetItemState(lv, row, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    ListView_EnsureVisible(lv, row, FALSE);
}

// Dialog units -> pixels for a list column.
int dlu_x(HWND dlg, int dlu) {
    RECT r{0, 0, dlu, 0};
    MapDialogRect(dlg, &r);
    return r.right;
}

} // namespace

namespace {

const TlsVersion kTlsVersions[] = {TlsVersion::Ssl3, TlsVersion::Tls1_0, TlsVersion::Tls1_1, TlsVersion::Tls1_2,
                                   TlsVersion::Tls1_3};

std::string tls_version_label(TlsVersion v) {
    switch (v) {
    case TlsVersion::Ssl3: return "SSL 3.0 (broken)";
    case TlsVersion::Tls1_0: return "TLS 1.0 (legacy)";
    case TlsVersion::Tls1_1: return "TLS 1.1 (legacy)";
    case TlsVersion::Tls1_2: return "TLS 1.2";
    case TlsVersion::Tls1_3: return "TLS 1.3";
    case TlsVersion::Any: break;
    }
    return "?";
}

std::string certificate_text(const telnet::PeerCertificate& c) {
    std::string t;
    t += "Subject:\t" + c.subject + "\r\n";
    t += "Issuer:\t" + c.issuer + "\r\n";
    t += "Valid from:\t" + (c.valid_from.empty() ? std::string("?") : c.valid_from) + "\r\n";
    t += "Valid until:\t" + c.expires + (c.expired ? "  (EXPIRED)" : "") + "\r\n";
    t += "SHA-256:\t" + (c.have_digest ? format_sha256_fingerprint(c.sha256) : std::string("unavailable")) + "\r\n";
    t += c.chain_ok ? std::string("Verification:\tOK\r\n") : "Verification:\tfailed: " + c.chain_error + "\r\n";
    // Validity period and revocation, apart from trust: a pin does not
    // settle these.
    for (const std::string& e : telnet::tls_validity_errors(c)) t += "NOT VALID:\t" + e + "\r\n";
    if (!c.revoked)
        t += c.revocation_checked ? std::string("Revocation:\tnot revoked\r\n")
                                  : "Revocation:\tnot checked" +
                                        (c.revocation_note.empty() ? std::string() : " (" + c.revocation_note + ")") +
                                        "\r\n";
    return t;
}

} // namespace

// ---------------------------------------------------------------------------
// ROM images

namespace {

struct RomDlg {
    const UserDirs* dirs;
    const Model* required;
    bool need_any;
    std::vector<RomStatusRow> rows;
    const ModelVariant* required_variant = nullptr;
};

void rom_fill(HWND dlg, RomDlg& d) {
    HWND lv = GetDlgItem(dlg, IDC_ROM_LIST);
    const int keep = lv_selected(lv);
    ListView_DeleteAllItems(lv);
    d.rows = rom_status(d.dirs->roms());
    if (d.required) {
        std::stable_sort(d.rows.begin(), d.rows.end(), [&](const RomStatusRow& a, const RomStatusRow& b) {
            return (a.model == d.required->info().name) > (b.model == d.required->info().name);
        });
    }
    int row = 0;
    for (const RomStatusRow& r : d.rows) {
        std::string state = rom_file_state_name(r.status.state);
        if (!r.status.note.empty()) state += " (" + r.status.note + ")";
        lv_set(lv, row, 0, "IBM " + r.model + (r.model_status == "bring-up" ? "" : " [" + r.model_status + "]"));
        lv_set(lv, row, 1, r.spec.file);
        lv_set(lv, row, 2, r.spec.label);
        lv_set(lv, row, 3, state);
        ++row;
    }
    lv_select(lv, std::min(keep, row - 1));
}

INT_PTR CALLBACK rom_proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG: {
        RomDlg* d = init_dialog_data<RomDlg>(dlg, lp);
        HWND lv = GetDlgItem(dlg, IDC_ROM_LIST);
        ListView_SetExtendedListViewStyle(lv, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        lv_add_column(lv, 0, L"Model", dlu_x(dlg, 70));
        lv_add_column(lv, 1, L"File", dlu_x(dlg, 50));
        lv_add_column(lv, 2, L"ROM", dlu_x(dlg, 130));
        lv_add_column(lv, 3, L"Status", dlu_x(dlg, 110));
        set_text(dlg, IDC_ROM_FOLDER, d->dirs->roms());
        if (d->required && !model_roms_ready(*d->required, d->dirs->roms(), d->required_variant))
            SetDlgItemTextW(dlg, IDC_STATIC_TEXT, load_string(IDS_ROMS_MISSING).c_str());
        else if (d->need_any && ready_models(d->dirs->roms()).empty())
            SetDlgItemTextW(dlg, IDC_STATIC_TEXT, load_string(IDS_ROMS_NONE).c_str());
        rom_fill(dlg, *d);
        SetFocus(GetDlgItem(dlg, d->required || d->need_any ? IDC_ROM_IMPORT : IDC_ROM_LIST));
        return FALSE;   // focus set
    }
    case WM_COMMAND: {
        RomDlg* d = dialog_data<RomDlg>(dlg);
        switch (LOWORD(wp)) {
        case IDC_ROM_IMPORT: {
            const auto files = open_files_dialog(dlg, L"Import ROM Images", load_string(IDS_FILTER_ROMS));
            std::string report;
            for (const std::string& f : files) {
                std::string stored, note, error;
                if (d->dirs->import_rom(f, stored, note, error)) report += stored + ": " + note + "\n";
                else report += error + "\n";
            }
            rom_fill(dlg, *d);
            if (!report.empty()) message_box(dlg, report, MB_OK | MB_ICONINFORMATION);
            return TRUE;
        }
        case IDC_ROM_REMOVE: {
            const int sel = lv_selected(GetDlgItem(dlg, IDC_ROM_LIST));
            if (sel < 0 || size_t(sel) >= d->rows.size()) return TRUE;
            const RomStatusRow& r = d->rows[size_t(sel)];
            if (r.status.state == RomFileStatus::State::Missing) return TRUE;
            if (message_box(dlg, "Remove " + r.spec.file + " from the ROM folder?", MB_YESNO | MB_ICONQUESTION) !=
                IDYES)
                return TRUE;
            std::string error;
            if (!d->dirs->remove_rom(r.spec.file, error)) error_box(dlg, error);
            rom_fill(dlg, *d);
            return TRUE;
        }
        case IDC_ROM_RECHECK:
            rom_fill(dlg, *d);
            return TRUE;
        case IDOK:
        case IDCANCEL:
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        break;
    }
    }
    return FALSE;
}

} // namespace

bool rom_manager_dialog(HWND owner, const UserDirs& dirs, const Model* required, bool need_any,
                        const ModelVariant* required_variant) {
    RomDlg d{&dirs, required, need_any, {}, required_variant};
    DialogBoxParamW(instance(), MAKEINTRESOURCEW(IDD_ROMS), owner, guarded_dialog<rom_proc>,
                    reinterpret_cast<LPARAM>(&d));
    if (required) return model_roms_ready(*required, dirs.roms(), required_variant);
    return !need_any || !ready_models(dirs.roms()).empty();
}

bool ensure_model_roms(HWND owner, const UserDirs& dirs, const Model& model, const std::string& what,
                       const ModelVariant* variant) {
    if (model_roms_ready(model, dirs.roms(), variant)) return true;
    const std::string name = "IBM " + (variant ? variant->id : model.info().name);
    const std::string text = (what.empty() ? "The " + name + " needs" : what + " is for the " + name + ", which needs") +
                             " ROM images that are not in the ROM folder:\n\n" +
                             unusable_roms_text(model, dirs.roms(), variant) + "\nImport the missing images now?";
    if (message_box(owner, text, MB_YESNO | MB_ICONWARNING) != IDYES) return false;
    return rom_manager_dialog(owner, dirs, &model, false, variant);
}

// ---------------------------------------------------------------------------
// Settings

namespace {

struct SettingsDlg {
    const UserDirs* dirs;
    AppSettings s;
    std::vector<std::string> profiles;   // the startup combo's entries after the blank one
};

void settings_update_startup(HWND dlg) {
    EnableWindow(GetDlgItem(dlg, IDC_SET_STARTUP_PROFILE), IsDlgButtonChecked(dlg, IDC_SET_STARTUP) == BST_CHECKED);
}

INT_PTR CALLBACK settings_proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG: {
        SettingsDlg* d = init_dialog_data<SettingsDlg>(dlg, lp);
        CheckDlgButton(dlg, IDC_SET_STARTUP, d->s.startup_open ? BST_CHECKED : BST_UNCHECKED);
        d->profiles = d->dirs->list_profiles();
        combo_add(dlg, IDC_SET_STARTUP_PROFILE, "");
        combo_set_sel(dlg, IDC_SET_STARTUP_PROFILE, 0);
        for (size_t i = 0; i < d->profiles.size(); ++i) {
            combo_add(dlg, IDC_SET_STARTUP_PROFILE, d->profiles[i]);
            if (d->profiles[i] == d->s.startup_profile) combo_set_sel(dlg, IDC_SET_STARTUP_PROFILE, int(i + 1));
        }
        settings_update_startup(dlg);
        for (size_t i = 0; i < 5; ++i) {
            combo_add(dlg, IDC_SET_TLSMIN, tls_version_label(kTlsVersions[i]));
            if (kTlsVersions[i] == d->s.tls_min_version) combo_set_sel(dlg, IDC_SET_TLSMIN, int(i));
        }
        for (const char* label : {"Off", "Slow", "Fast", "Hyper"}) combo_add(dlg, IDC_SET_BURN, label);
        combo_set_sel(dlg, IDC_SET_BURN, int(d->s.burn_in));
        CheckDlgButton(dlg, IDC_SET_SOUND, d->s.sound ? BST_CHECKED : BST_UNCHECKED);
        set_text(dlg, IDC_SET_FOLDER, "User folder: " + d->dirs->root());
        return TRUE;
    }
    case WM_COMMAND: {
        SettingsDlg* d = dialog_data<SettingsDlg>(dlg);
        switch (LOWORD(wp)) {
        case IDC_SET_STARTUP:
            settings_update_startup(dlg);
            return TRUE;
        case IDC_SET_ROMS:
            rom_manager_dialog(dlg, *d->dirs, nullptr);
            return TRUE;
        case IDC_SET_ASSOC: {
            if (MessageBoxW(dlg, load_string(IDS_ASSOC_CONFIRM).c_str(), load_string(IDS_APP_TITLE).c_str(),
                            MB_YESNO | MB_ICONQUESTION) != IDYES)
                return TRUE;
            std::string error;
            if (register_file_association(error))
                MessageBoxW(dlg, load_string(IDS_ASSOC_DONE).c_str(), load_string(IDS_APP_TITLE).c_str(),
                            MB_OK | MB_ICONINFORMATION);
            else
                error_box(dlg, error);
            return TRUE;
        }
        case IDOK: {
            d->s.startup_open = IsDlgButtonChecked(dlg, IDC_SET_STARTUP) == BST_CHECKED;
            const int pr = combo_sel(dlg, IDC_SET_STARTUP_PROFILE);
            d->s.startup_profile = pr > 0 && size_t(pr) <= d->profiles.size() ? d->profiles[size_t(pr - 1)] : "";
            const int tv = combo_sel(dlg, IDC_SET_TLSMIN);
            if (tv >= 0 && tv < 5) d->s.tls_min_version = kTlsVersions[tv];
            const int burn = combo_sel(dlg, IDC_SET_BURN);
            if (burn >= 0 && burn <= int(BurnSpeed::Hyper)) d->s.burn_in = BurnSpeed(burn);
            d->s.sound = IsDlgButtonChecked(dlg, IDC_SET_SOUND) == BST_CHECKED;
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        case IDCANCEL:
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    }
    return FALSE;
}

} // namespace

bool settings_dialog(HWND owner, const UserDirs& dirs, AppSettings& s) {
    SettingsDlg d{&dirs, s, {}};
    if (DialogBoxParamW(instance(), MAKEINTRESOURCEW(IDD_SETTINGS), owner, guarded_dialog<settings_proc>,
                        reinterpret_cast<LPARAM>(&d)) != IDOK)
        return false;
    s = d.s;
    return true;
}

// ---------------------------------------------------------------------------
// Name prompt

namespace {
struct NameDlg {
    std::wstring title, prompt;
    std::string name;
};

INT_PTR CALLBACK name_proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG: {
        NameDlg* d = init_dialog_data<NameDlg>(dlg, lp);
        SetWindowTextW(dlg, d->title.c_str());
        SetDlgItemTextW(dlg, IDC_NAME_PROMPT, d->prompt.c_str());
        set_text(dlg, IDC_NAME_EDIT, d->name);
        SendDlgItemMessageW(dlg, IDC_NAME_EDIT, EM_SETSEL, 0, -1);
        return TRUE;
    }
    case WM_COMMAND: {
        NameDlg* d = dialog_data<NameDlg>(dlg);
        if (LOWORD(wp) == IDOK) {
            const std::string name = trim(get_text(dlg, IDC_NAME_EDIT));
            std::string why;
            if (!UserDirs::valid_profile_name(name, why)) {
                error_box(dlg, why);
                return TRUE;
            }
            d->name = name;
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) {
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    }
    return FALSE;
}
} // namespace

bool name_dialog(HWND owner, const std::wstring& title, const std::wstring& prompt, std::string& name) {
    NameDlg d{title, prompt, name};
    if (DialogBoxParamW(instance(), MAKEINTRESOURCEW(IDD_NAME), owner, guarded_dialog<name_proc>,
                        reinterpret_cast<LPARAM>(&d)) != IDOK)
        return false;
    name = d.name;
    return true;
}

// ---------------------------------------------------------------------------
// TLS settings

namespace {

constexpr UINT WM_APP_FETCHED = WM_APP + 1;

// A certificate fetch runs on its own thread; the dialog may close first.
struct FetchJob {
    std::mutex mu;
    HWND target = nullptr;   // null once the dialog is gone
    bool ok = false;
    telnet::PeerCertificate peer;
    std::string error;
};

struct TlsDlg {
    ProfileSession p;
    std::string title;
    const AppSettings* s;
    std::shared_ptr<FetchJob> job;
};

void tls_enable(HWND dlg) {
    const bool hash = IsDlgButtonChecked(dlg, IDC_TLS_HASH) == BST_CHECKED;
    EnableWindow(GetDlgItem(dlg, IDC_TLS_HASH_EDIT), hash);
}

INT_PTR CALLBACK tls_proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG: {
        TlsDlg* d = init_dialog_data<TlsDlg>(dlg, lp);
        SetWindowTextW(dlg, widen(d->title).c_str());
        const int radio = d->p.tls_mode == ProfileTlsMode::System      ? IDC_TLS_SYSTEM
                          : d->p.tls_mode == ProfileTlsMode::AcceptAll ? IDC_TLS_ANY
                                                                       : IDC_TLS_HASH;
        CheckRadioButton(dlg, IDC_TLS_SYSTEM, IDC_TLS_HASH, radio);
        set_text(dlg, IDC_TLS_HASH_EDIT, d->p.cert_sha256);
        set_text(dlg, IDC_TLS_FETCH_HOST,
                 d->p.used() ? format("from %s:%u", d->p.host.c_str(), d->p.port)
                             : std::string("enter the host first"));
        EnableWindow(GetDlgItem(dlg, IDC_TLS_FETCH), d->p.used());
        combo_add(dlg, IDC_TLS_MINVER, "Default (" + tls_version_label(d->s->tls_min_version) + ")");
        combo_set_sel(dlg, IDC_TLS_MINVER, 0);
        for (size_t i = 0; i < 5; ++i) {
            combo_add(dlg, IDC_TLS_MINVER, tls_version_label(kTlsVersions[i]));
            TlsVersion v;
            if (!d->p.tls_min_version.empty() && parse_tls_version(d->p.tls_min_version, v) && v == kTlsVersions[i])
                combo_set_sel(dlg, IDC_TLS_MINVER, int(i + 1));
        }
        const UINT tabs = 44;   // dialog units
        SendDlgItemMessageW(dlg, IDC_TLS_CERT, EM_SETTABSTOPS, 1, reinterpret_cast<LPARAM>(&tabs));
        tls_enable(dlg);
        return TRUE;
    }
    case WM_APP_FETCHED: {
        TlsDlg* d = dialog_data<TlsDlg>(dlg);
        if (!d->job) return TRUE;
        std::lock_guard<std::mutex> g(d->job->mu);
        SetCursor(LoadCursor(nullptr, IDC_ARROW));
        EnableWindow(GetDlgItem(dlg, IDC_TLS_FETCH), TRUE);
        if (d->job->ok) {
            set_text(dlg, IDC_TLS_CERT, certificate_text(d->job->peer));
            if (d->job->peer.have_digest) {
                set_text(dlg, IDC_TLS_HASH_EDIT, format_sha256_fingerprint(d->job->peer.sha256));
                CheckRadioButton(dlg, IDC_TLS_SYSTEM, IDC_TLS_HASH, IDC_TLS_HASH);
                tls_enable(dlg);
            }
        } else {
            set_text(dlg, IDC_TLS_CERT, "Could not fetch the certificate:\r\n" + d->job->error);
        }
        return TRUE;
    }
    case WM_DESTROY: {
        TlsDlg* d = dialog_data<TlsDlg>(dlg);
        if (d && d->job) {
            std::lock_guard<std::mutex> g(d->job->mu);
            d->job->target = nullptr;
        }
        break;
    }
    case WM_COMMAND: {
        TlsDlg* d = dialog_data<TlsDlg>(dlg);
        switch (LOWORD(wp)) {
        case IDC_TLS_SYSTEM:
        case IDC_TLS_ANY:
        case IDC_TLS_HASH:
            tls_enable(dlg);
            return TRUE;
        case IDC_TLS_FETCH: {
            if (d->job) {
                std::lock_guard<std::mutex> g(d->job->mu);
                d->job->target = nullptr;   // forget an earlier fetch still running
            }
            auto job = std::make_shared<FetchJob>();
            job->target = dlg;
            d->job = job;
            TelnetConfig cfg;
            cfg.host = d->p.host;
            cfg.port = d->p.port;
            cfg.tls = true;
            cfg.tls_min_version = d->s->tls_min_version;
            const int mv = combo_sel(dlg, IDC_TLS_MINVER);
            if (mv > 0) cfg.tls_min_version = kTlsVersions[mv - 1];
            EnableWindow(GetDlgItem(dlg, IDC_TLS_FETCH), FALSE);
            set_text(dlg, IDC_TLS_CERT, format("Connecting to %s:%u...", cfg.host.c_str(), cfg.port));
            std::thread([job, cfg] {
                telnet::PeerCertificate peer;
                std::string error;
                const bool ok = telnet::tls_fetch_certificate(cfg, peer, error);
                std::lock_guard<std::mutex> g(job->mu);
                job->ok = ok;
                job->peer = peer;
                job->error = error;
                if (job->target) PostMessageW(job->target, WM_APP_FETCHED, 0, 0);
            }).detach();
            return TRUE;
        }
        case IDOK: {
            ProfileSession p = d->p;
            p.tls_mode = IsDlgButtonChecked(dlg, IDC_TLS_ANY) == BST_CHECKED    ? ProfileTlsMode::AcceptAll
                         : IsDlgButtonChecked(dlg, IDC_TLS_HASH) == BST_CHECKED ? ProfileTlsMode::Fingerprint
                                                                                : ProfileTlsMode::System;
            p.cert_sha256 = trim(get_text(dlg, IDC_TLS_HASH_EDIT));
            Sha256Digest digest;
            if (!p.cert_sha256.empty() && parse_sha256_fingerprint(p.cert_sha256, digest))
                p.cert_sha256 = format_sha256_fingerprint(digest);   // canonical form
            if (p.tls_mode == ProfileTlsMode::Fingerprint && !parse_sha256_fingerprint(p.cert_sha256, digest)) {
                error_box(dlg, "Not a SHA-256 fingerprint.");
                return TRUE;
            }
            const int mv = combo_sel(dlg, IDC_TLS_MINVER);
            p.tls_min_version = mv > 0 ? tls_version_name(kTlsVersions[mv - 1]) : "";
            d->p = p;
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        case IDCANCEL:
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    }
    return FALSE;
}

} // namespace

// ---------------------------------------------------------------------------
// Printer settings

namespace {

struct PrinterDlg {
    ProfilePrinter p;
    std::string title;
    bool laserjet;
};

constexpr uint16_t kPrinterFaces[] = {pcl::kCourier, pcl::kLinePrinter, pcl::kCgTimes, pcl::kUnivers};

std::string& printer_font(ProfilePrinter& p, uint16_t t) {
    return t == pcl::kLinePrinter ? p.line_printer : t == pcl::kCgTimes ? p.cg_times : t == pcl::kUnivers ? p.univers : p.courier;
}

int CALLBACK collect_family(const LOGFONTW* lf, const TEXTMETRICW*, DWORD, LPARAM lp) {
    if (lf->lfFaceName[0] != L'@')   // not the vertical twin of a CJK font
        reinterpret_cast<std::set<std::wstring>*>(lp)->insert(lf->lfFaceName);
    return 1;
}

// The font families Windows has, sorted.
std::set<std::wstring> host_families() {
    std::set<std::wstring> out;
    HDC dc = GetDC(nullptr);
    LOGFONTW lf;
    ZeroMemory(&lf, sizeof lf);
    lf.lfCharSet = DEFAULT_CHARSET;
    EnumFontFamiliesExW(dc, &lf, collect_family, reinterpret_cast<LPARAM>(&out), 0);
    ReleaseDC(nullptr, dc);
    return out;
}

INT_PTR CALLBACK printer_proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG: {
        PrinterDlg* d = init_dialog_data<PrinterDlg>(dlg, lp);
        SetWindowTextW(dlg, widen(d->title).c_str());
        for (PaperStyle st : {PaperStyle::Plain, PaperStyle::GreenBar, PaperStyle::BlueBar})
            combo_add(dlg, IDC_PRN_PAPER, paper_style_label(st));
        PaperStyle chosen = PaperStyle::Plain;
        parse_paper_style(d->p.paper, chosen);
        combo_set_sel(dlg, IDC_PRN_PAPER, int(chosen));
        const std::set<std::wstring> families = host_families();
        for (int i = 0; i < 4; ++i) {
            const int label = IDC_PRN_FONT_LABEL1 + 2 * i, box = IDC_PRN_FONT1 + 2 * i;
            if (i > 0 && !d->laserjet) {
                ShowWindow(GetDlgItem(dlg, label), SW_HIDE);
                ShowWindow(GetDlgItem(dlg, box), SW_HIDE);
                continue;
            }
            const uint16_t t = kPrinterFaces[i];
            set_text(dlg, label, format("%s font:", laserjet_font_name(t)));
            // Default first (with the family it stands for), then Windows' families.
            combo_add(dlg, box, format("Default (%s)", default_host_family(t, FontPlatform::Windows)));
            for (const std::wstring& f : families)
                SendDlgItemMessageW(dlg, box, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(f.c_str()));
            combo_set_sel(dlg, box, 0);
            const std::string& now = printer_font(d->p, t);
            if (!now.empty()) {
                const std::wstring w = widen(now);
                LRESULT at = SendDlgItemMessageW(dlg, box, CB_FINDSTRINGEXACT, WPARAM(0), reinterpret_cast<LPARAM>(w.c_str()));
                if (at == CB_ERR)   // not installed here
                    at = SendDlgItemMessageW(dlg, box, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(w.c_str()));
                combo_set_sel(dlg, box, int(at));
            }
        }
        if (!d->laserjet) {
            // Close the gap the hidden rows leave.
            RECT r{0, 0, 0, 18 * 3};
            MapDialogRect(dlg, &r);
            for (int id : {IDOK, IDCANCEL}) {
                HWND b = GetDlgItem(dlg, id);
                RECT br;
                GetWindowRect(b, &br);
                MapWindowPoints(nullptr, dlg, reinterpret_cast<POINT*>(&br), 2);
                SetWindowPos(b, nullptr, br.left, br.top - r.bottom, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
            }
            RECT wr;
            GetWindowRect(dlg, &wr);
            SetWindowPos(dlg, nullptr, 0, 0, wr.right - wr.left, wr.bottom - wr.top - r.bottom,
                         SWP_NOMOVE | SWP_NOZORDER);
        }
        return TRUE;
    }
    case WM_COMMAND: {
        PrinterDlg* d = dialog_data<PrinterDlg>(dlg);
        switch (LOWORD(wp)) {
        case IDOK: {
            const int paper = combo_sel(dlg, IDC_PRN_PAPER);
            d->p.paper = paper_style_name(paper == 1   ? PaperStyle::GreenBar
                                          : paper == 2 ? PaperStyle::BlueBar
                                                       : PaperStyle::Plain);
            for (int i = 0; i < (d->laserjet ? 4 : 1); ++i) {
                const int box = IDC_PRN_FONT1 + 2 * i;
                const int sel = combo_sel(dlg, box);
                std::string family;
                if (sel > 0) {
                    const LRESULT n = SendDlgItemMessageW(dlg, box, CB_GETLBTEXTLEN, WPARAM(sel), 0);
                    std::wstring w(size_t(n > 0 ? n : 0) + 1, L'\0');
                    SendDlgItemMessageW(dlg, box, CB_GETLBTEXT, WPARAM(sel), reinterpret_cast<LPARAM>(&w[0]));
                    w.resize(size_t(n > 0 ? n : 0));
                    family = narrow(w);
                }
                printer_font(d->p, kPrinterFaces[i]) = family;
            }
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        case IDCANCEL:
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    }
    return FALSE;
}

} // namespace

bool printer_settings_dialog(HWND owner, ProfilePrinter& p, const std::string& title, bool laserjet) {
    PrinterDlg d{p, title, laserjet};
    if (DialogBoxParamW(instance(), MAKEINTRESOURCEW(IDD_PRINTER), owner, guarded_dialog<printer_proc>,
                        reinterpret_cast<LPARAM>(&d)) != IDOK)
        return false;
    p = d.p;
    return true;
}

bool tls_settings_dialog(HWND owner, ProfileSession& p, const std::string& title, const AppSettings& s) {
    TlsDlg d{p, title, &s, nullptr};
    if (DialogBoxParamW(instance(), MAKEINTRESOURCEW(IDD_TLS), owner, guarded_dialog<tls_proc>,
                        reinterpret_cast<LPARAM>(&d)) != IDOK)
        return false;
    p = d.p;
    return true;
}

// ---------------------------------------------------------------------------
// Profile editor

namespace {

// One entry of the terminal type list: a variant of a model.
struct TerminalChoice {
    const Model* model;
    const ModelVariant* variant;
    bool ready;   // the model has its ROM images
};

struct ProfileDlg {
    Profile p;
    ProfileEditMode mode;
    const AppSettings* s;
    const UserDirs* dirs;
    std::string title;
    std::vector<TerminalChoice> choices;   // the terminal type list, in order
    int model_sel = 0;                     // the selection to fall back to
    size_t session = 0;                    // the session the fields show (its tab)
    HWND page = nullptr;                   // the fields: IDD_PROFILE_SESSION on the tabs
    std::vector<const Attachment*> kinds;  // the Protocol list, in order
};

// The terminal type list: every variant of every model that can be
// emulated. One whose model lacks its ROM images says so (and is drawn
// grey, profile_draw_model).
void profile_fill_models(HWND dlg, ProfileDlg& d, const std::string& select) {
    SendDlgItemMessageW(dlg, IDC_PE_MODEL, CB_RESETCONTENT, 0, 0);
    d.choices.clear();
    int sel = 0;
    for (const TerminalVariant& t : runnable_variants()) {
        const Model* m = t.model;
        const ModelVariant& v = *t.variant;
        const bool ready = model_roms_ready(*m, d.dirs->roms(), &v);
        combo_add(dlg, IDC_PE_MODEL,
                  "IBM " + v.id + " (" + variant_label(m->info(), v) + (ready ? ")" : ", ROM images needed)"));
        if (v.id == select) sel = int(d.choices.size());
        d.choices.push_back(TerminalChoice{m, &v, ready});
    }
    combo_set_sel(dlg, IDC_PE_MODEL, sel);
    d.model_sel = sel;
}

// The CRT type list: the tubes the selected variant can be shown with. A
// colour unit has one tube, and the list says so.
void profile_fill_phosphors(HWND dlg, ProfileDlg& d, const std::string& select) {
    SendDlgItemMessageW(dlg, IDC_PE_SUBTYPE, CB_RESETCONTENT, 0, 0);
    const int sel = combo_sel(dlg, IDC_PE_MODEL);
    const ModelVariant* v = sel >= 0 && size_t(sel) < d.choices.size() ? d.choices[size_t(sel)].variant : nullptr;
    if (!v || v->phosphors.empty()) {
        combo_add(dlg, IDC_PE_SUBTYPE, v ? "Colour" : "");
        combo_set_sel(dlg, IDC_PE_SUBTYPE, 0);
        EnableWindow(GetDlgItem(dlg, IDC_PE_SUBTYPE), FALSE);
        return;
    }
    int at = 0;
    for (size_t k = 0; k < v->phosphors.size(); ++k) {
        combo_add(dlg, IDC_PE_SUBTYPE, v->phosphors[k].label);
        if (v->phosphors[k].id == select) at = int(k);
    }
    combo_set_sel(dlg, IDC_PE_SUBTYPE, at);
    EnableWindow(GetDlgItem(dlg, IDC_PE_SUBTYPE), TRUE);
}

// The phosphor selected in the CRT type list ("" for a colour unit).
std::string profile_phosphor(HWND dlg, const ProfileDlg& d) {
    const int sel = combo_sel(dlg, IDC_PE_MODEL);
    if (sel < 0 || size_t(sel) >= d.choices.size()) return {};
    const std::vector<Phosphor>& tubes = d.choices[size_t(sel)].variant->phosphors;
    const int st = combo_sel(dlg, IDC_PE_SUBTYPE);
    return st >= 0 && size_t(st) < tubes.size() ? tubes[size_t(st)].id : std::string();
}

void profile_draw_model(const ProfileDlg& d, const DRAWITEMSTRUCT& di) {
    const bool selected = (di.itemState & ODS_SELECTED) != 0;
    const bool ready = di.itemID == UINT(-1) || di.itemID >= d.choices.size() || d.choices[di.itemID].ready;
    const bool disabled = (di.itemState & ODS_DISABLED) != 0;
    const bool dark = dialog_is_dark(di.hwndItem);
    if (dark) fill(di.hDC, di.rcItem, selected ? kDarkHighlight : kDarkField);
    else FillRect(di.hDC, &di.rcItem, GetSysColorBrush(selected ? COLOR_HIGHLIGHT : COLOR_WINDOW));
    if (di.itemID != UINT(-1)) {
        wchar_t text[128] = L"";
        if (SendMessageW(di.hwndItem, CB_GETLBTEXTLEN, di.itemID, 0) < 127)
            SendMessageW(di.hwndItem, CB_GETLBTEXT, di.itemID, reinterpret_cast<LPARAM>(text));
        // Grey for a model that cannot run yet; on the selection bar the
        // highlight colours keep it readable, and its text still says why.
        const int colour = selected ? COLOR_HIGHLIGHTTEXT : (!ready || disabled) ? COLOR_GRAYTEXT : COLOR_WINDOWTEXT;
        const COLORREF fore = !dark                    ? GetSysColor(colour)
                              : selected                 ? kDarkText
                              : (!ready || disabled)     ? kDarkTextDisabled
                                                         : kDarkText;
        const COLORREF old = SetTextColor(di.hDC, fore);
        const int mode = SetBkMode(di.hDC, TRANSPARENT);
        RECT r = di.rcItem;
        r.left += 3;
        DrawTextW(di.hDC, text, -1, &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
        SetBkMode(di.hDC, mode);
        SetTextColor(di.hDC, old);
    }
    if ((di.itemState & ODS_FOCUS) && !(di.itemState & ODS_NOFOCUSRECT)) DrawFocusRect(di.hDC, &di.rcItem);
}

bool checked(HWND dlg, int id) { return IsDlgButtonChecked(dlg, id) == BST_CHECKED; }

// The session page passes its controls' commands to the editor.
INT_PTR CALLBACK profile_page_proc(HWND page, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_COMMAND) {
        SendMessageW(GetParent(page), WM_COMMAND, wp, lp);
        return TRUE;
    }
    return FALSE;
}

// The session page, with the tab's themed background.
void profile_make_page(HWND dlg, ProfileDlg& d) {
    d.page = CreateDialogParamW(instance(), MAKEINTRESOURCEW(IDD_PROFILE_SESSION), dlg,
                                guarded_dialog<profile_page_proc>, 0);
    if (d.page) EnableThemeDialogTexture(d.page, dialog_is_dark(dlg) ? ETDT_DISABLE : ETDT_ENABLETAB);
}

// Lay the page on the tab control's display area (below the tab row, which
// depends on the tabs there are). A protocol for the whole cable has no
// tabs: the page then takes their place on the dialog's own background.
void profile_place_page(HWND dlg, const ProfileDlg& d) {
    if (!d.page) return;
    const HWND tabs = GetDlgItem(dlg, IDC_PE_SESSIONS);
    RECT r;
    GetWindowRect(tabs, &r);
    MapWindowPoints(nullptr, dlg, reinterpret_cast<POINT*>(&r), 2);
    const bool cable = d.p.whole_cable();
    if (cable) {
        RECT indent{4, 0, 0, 0};
        MapDialogRect(dlg, &indent);
        r.left += indent.left;
    } else {
        TabCtrl_AdjustRect(tabs, FALSE, &r);
    }
    ShowWindow(tabs, cable ? SW_HIDE : SW_SHOW);
    EnableThemeDialogTexture(d.page, cable || dialog_is_dark(dlg) ? ETDT_DISABLE : ETDT_ENABLETAB);
    // Directly above the tabs in Z order: under them, Windows paints the
    // tab control over the page's labels and check box (observed on
    // Windows 11; Wine draws it either way). The page is then just before
    // the tabs in the tab order.
    const HWND above = GetWindow(tabs, GW_HWNDPREV);
    SetWindowPos(d.page, above ? above : HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top,
                 SWP_SHOWWINDOW);
    RedrawWindow(d.page, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

// The kinds the terminal's line has into the Protocol list.
void profile_fill_protocols(HWND dlg, ProfileDlg& d) {
    d.p.fit_attachment();
    d.kinds = profile_attachments(d.p.line());
    SendDlgItemMessageW(dlg, IDC_PE_PROTOCOL, CB_RESETCONTENT, 0, 0);
    for (size_t k = 0; k < d.kinds.size(); ++k) {
        combo_add(dlg, IDC_PE_PROTOCOL, d.kinds[k]->label);
        if (d.kinds[k] == d.p.attachment()) combo_set_sel(dlg, IDC_PE_PROTOCOL, int(k));
    }
}

// The page's buttons for the session shown: TLS Settings while Use TLS is
// ticked, Printer Settings for a session that can be the printer (twinax units).
void profile_enable_settings(const ProfileDlg& d) {
    EnableWindow(GetDlgItem(d.page, IDC_PE_TLS_SETTINGS), checked(d.page, IDC_PE_TLS1));
    EnableWindow(GetDlgItem(d.page, IDC_PE_PRINTER_SETTINGS), d.p.can_print(d.session));
}

// Show session d.session in the fields: the ones the protocol uses.
void profile_show_session(HWND, const ProfileDlg& d) {
    const HWND dlg = d.page;
    const ProfileSession& ps = d.p.session(d.session);
    const Attachment* kind = d.p.attachment();
    set_text(dlg, IDC_PE_HOST1, ps.host);
    set_text(dlg, IDC_PE_PORT1, ps.used() || (d.session == 0 && ps.port) ? std::to_string(ps.port) : std::string());
    set_text(dlg, IDC_PE_DEV1, ps.device_name);
    CheckDlgButton(dlg, IDC_PE_TLS1, ps.tls ? BST_CHECKED : BST_UNCHECKED);
    auto field = [&](std::initializer_list<int> ids, AttachmentField f) {
        const bool uses = kind && kind->uses(f);
        for (int id : ids) {
            ShowWindow(GetDlgItem(dlg, id), uses ? SW_SHOW : SW_HIDE);
            EnableWindow(GetDlgItem(dlg, id), uses);
        }
    };
    field({IDC_PE_HOST_LABEL, IDC_PE_HOST1}, kFieldHost);
    field({IDC_PE_PORT_LABEL, IDC_PE_PORT1}, kFieldPort);
    field({IDC_PE_DEV_LABEL, IDC_PE_DEV1, IDC_PE_DEV_HINT}, kFieldDeviceName);
    field({IDC_PE_TLS1, IDC_PE_TLS_SETTINGS}, kFieldTls);
    // Printer Settings moves up where the row above it is empty.
    const bool second_row = kind && (kind->uses(kFieldDeviceName) || kind->uses(kFieldTls));
    RECT at{187, second_row ? 38 : 20, 0, 0};
    MapDialogRect(dlg, &at);
    SetWindowPos(GetDlgItem(dlg, IDC_PE_PRINTER_SETTINGS), nullptr, at.left, at.top, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    profile_enable_settings(d);
}

// Read the fields into session d.session; false (with a message unless
// quiet) when the port is invalid.
bool profile_store_session(HWND owner, ProfileDlg& d, bool quiet) {
    const HWND dlg = d.page;
    const Attachment* kind = d.p.attachment();
    ProfileSession s = d.p.session(d.session);
    s.host = trim(get_text(dlg, IDC_PE_HOST1));
    s.device_name = trim(get_text(dlg, IDC_PE_DEV1));
    s.tls = checked(dlg, IDC_PE_TLS1) && kind && kind->uses(kFieldTls);
    if (kind) s.protocol = kind->id;
    const std::string port = trim(get_text(dlg, IDC_PE_PORT1));
    uint64_t v = 0;
    if (port.empty() && kind && (s.tls ? kind->tls_port : kind->port)) v = s.tls ? kind->tls_port : kind->port;
    else if (port.empty() && !s.used()) v = 0;
    else if (!parse_uint(port, v) || v == 0 || v > 65535) {
        if (!quiet) error_box(owner,
                      (d.p.whole_cable() ? std::string("The port") : format("Session %zu: the port", d.session + 1)) +
                          " must be a number from 1 to 65535.");
        return false;
    }
    s.port = uint16_t(v);
    if (s.used() || d.session < d.p.sessions.size()) d.p.session(d.session) = s;
    return true;
}

// The session tabs: one per session of the selected terminal, and one for
// each used session past them (so that it can be cleared).
void profile_fill_sessions(HWND dlg, ProfileDlg& d) {
    profile_fill_protocols(dlg, d);
    const HWND tabs = GetDlgItem(dlg, IDC_PE_SESSIONS);
    TabCtrl_DeleteAllItems(tabs);
    const size_t n = d.p.session_slots();
    for (size_t i = 0; i < n; ++i) {
        std::wstring label = widen(format("Session %zu", i + 1));
        TCITEMW item;
        ZeroMemory(&item, sizeof item);
        item.mask = TCIF_TEXT;
        item.pszText = &label[0];
        SendMessageW(tabs, TCM_INSERTITEMW, WPARAM(i), reinterpret_cast<LPARAM>(&item));
    }
    profile_place_page(dlg, d);
    if (d.session >= n || d.p.whole_cable()) d.session = 0;
    TabCtrl_SetCurSel(tabs, int(d.session));
    profile_show_session(dlg, d);
}

// The mouse box follows the terminal type: a type without the
// pointing-device port takes no mouse.
void profile_fit_mouse(HWND dlg, ProfileDlg& d) {
    const int m = combo_sel(dlg, IDC_PE_MODEL);
    const bool port = m >= 0 && size_t(m) < d.choices.size() &&
                      pointing_device_error(d.choices[size_t(m)].model->info(), "mouse").empty();
    if (!port) d.p.pointing_device.clear();
    EnableWindow(GetDlgItem(dlg, IDC_PE_MOUSE), port);
    CheckDlgButton(dlg, IDC_PE_MOUSE, port && d.p.pointing_device == "mouse" ? BST_CHECKED : BST_UNCHECKED);
}

// Read the fields into d.p; false (with a message) when a port is invalid.
bool profile_read(HWND dlg, ProfileDlg& d, bool quiet) {
    const int m = combo_sel(dlg, IDC_PE_MODEL);
    if (m >= 0 && size_t(m) < d.choices.size()) {
        d.p.model = d.choices[size_t(m)].model->info().name;
        d.p.variant = d.choices[size_t(m)].variant->id;
        d.p.phosphor = profile_phosphor(dlg, d);
    }
    d.p.crt = checked(dlg, IDC_PE_CRT);
    d.p.pointing_device = checked(dlg, IDC_PE_MOUSE) ? "mouse" : "";
    return profile_store_session(dlg, d, quiet);
}

INT_PTR CALLBACK profile_proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG: {
        ProfileDlg* d = init_dialog_data<ProfileDlg>(dlg, lp);
        SetWindowTextW(dlg, widen(d->title).c_str());
        SetDlgItemTextW(dlg, IDOK,
                        d->mode == ProfileEditMode::Connect ? L"Connect"
                        : d->mode == ProfileEditMode::Save  ? L"Save"
                                                            : L"OK");
        // The owner-drawn list takes the row heights of its plain neighbour.
        for (int part : {-1, 0}) {
            const LRESULT height = SendDlgItemMessageW(dlg, IDC_PE_SUBTYPE, CB_GETITEMHEIGHT, WPARAM(part), 0);
            if (height != CB_ERR) SendDlgItemMessageW(dlg, IDC_PE_MODEL, CB_SETITEMHEIGHT, WPARAM(part), height);
        }
        d->p.normalize();
        profile_fill_models(dlg, *d, d->p.variant);
        profile_fill_phosphors(dlg, *d, d->p.phosphor);
        CheckDlgButton(dlg, IDC_PE_CRT, d->p.crt ? BST_CHECKED : BST_UNCHECKED);
        profile_fit_mouse(dlg, *d);
        profile_make_page(dlg, *d);
        SendDlgItemMessageW(d->page, IDC_PE_DEV1, EM_LIMITTEXT, 10, 0);
        SendDlgItemMessageW(d->page, IDC_PE_PORT1, EM_LIMITTEXT, 5, 0);
        profile_fill_sessions(dlg, *d);
        return TRUE;
    }
    case WM_NOTIFY: {
        const NMHDR* nh = reinterpret_cast<const NMHDR*>(lp);
        ProfileDlg* d = dialog_data<ProfileDlg>(dlg);
        if (!d || !nh || nh->idFrom != IDC_PE_SESSIONS) break;
        if (nh->code == TCN_SELCHANGING) {
            // Keep the tab while its port is not a number.
            SetWindowLongPtrW(dlg, DWLP_MSGRESULT, profile_store_session(dlg, *d, false) ? FALSE : TRUE);
            return TRUE;
        }
        if (nh->code == TCN_SELCHANGE) {
            const int sel = TabCtrl_GetCurSel(nh->hwndFrom);
            d->session = sel < 0 ? 0 : size_t(sel);
            profile_show_session(dlg, *d);
            return TRUE;
        }
        break;
    }
    case WM_DRAWITEM: {
        const DRAWITEMSTRUCT* di = reinterpret_cast<const DRAWITEMSTRUCT*>(lp);
        ProfileDlg* d = dialog_data<ProfileDlg>(dlg);
        if (!d || !di || di->CtlID != IDC_PE_MODEL) break;
        profile_draw_model(*d, *di);
        return TRUE;
    }
    case WM_COMMAND: {
        ProfileDlg* d = dialog_data<ProfileDlg>(dlg);
        switch (LOWORD(wp)) {
        case IDC_PE_MODEL: {
            if (HIWORD(wp) != CBN_SELCHANGE) break;
            // A model without its ROM images: say which files, offer to
            // import them, and go back to the previous choice when they are
            // still not there.
            const int sel = combo_sel(dlg, IDC_PE_MODEL);
            if (sel < 0 || size_t(sel) >= d->choices.size()) return TRUE;
            // The tube carries over when the new variant has it too.
            const std::string tube = d->p.phosphor;
            const TerminalChoice choice = d->choices[size_t(sel)];
            // The session tabs follow the terminal's sessions.
            auto follow = [&] {
                // Keep a tick made before the type changed.
                if (IsWindowEnabled(GetDlgItem(dlg, IDC_PE_MOUSE)))
                    d->p.pointing_device = IsDlgButtonChecked(dlg, IDC_PE_MOUSE) == BST_CHECKED ? "mouse" : "";
                profile_fit_mouse(dlg, *d);
                profile_read(dlg, *d, true);
                profile_fill_sessions(dlg, *d);
            };
            if (choice.ready) {
                d->model_sel = sel;
                profile_fill_phosphors(dlg, *d, tube);
                d->p.phosphor = profile_phosphor(dlg, *d);
                follow();
                return TRUE;
            }
            const std::string back = d->choices[size_t(d->model_sel)].variant->id;
            const bool ok = ensure_model_roms(dlg, *d->dirs, *choice.model, "", choice.variant);
            profile_fill_models(dlg, *d, ok ? choice.variant->id : back);   // an import can ready several models
            profile_fill_phosphors(dlg, *d, tube);
            d->p.phosphor = profile_phosphor(dlg, *d);
            follow();
            return TRUE;
        }
        case IDC_PE_SUBTYPE:
            if (HIWORD(wp) == CBN_SELCHANGE) d->p.phosphor = profile_phosphor(dlg, *d);
            return TRUE;
        case IDC_PE_TLS1: {
            // Switch the session's conventional port along with TLS.
            const bool on = checked(d->page, IDC_PE_TLS1);
            const Attachment* kind = d->p.attachment();
            const std::string port = trim(get_text(d->page, IDC_PE_PORT1));
            if (kind && port == std::to_string(on ? kind->port : kind->tls_port))
                set_text(d->page, IDC_PE_PORT1, std::to_string(on ? kind->tls_port : kind->port));
            profile_enable_settings(*d);
            return TRUE;
        }
        case IDC_PE_PROTOCOL: {
            if (HIWORD(wp) != CBN_SELCHANGE) break;
            const int sel = combo_sel(dlg, IDC_PE_PROTOCOL);
            if (sel < 0 || size_t(sel) >= d->kinds.size()) return TRUE;
            profile_store_session(dlg, *d, true);
            d->p.set_attachment(*d->kinds[size_t(sel)]);
            profile_fill_sessions(dlg, *d);
            return TRUE;
        }
        case IDC_PE_TLS_SETTINGS:
            if (!profile_read(dlg, *d, false)) return TRUE;
            tls_settings_dialog(dlg, d->p.session(d->session), format("TLS Settings: Session %zu", d->session + 1),
                                *d->s);
            return TRUE;
        case IDC_PE_PRINTER_SETTINGS: {
            profile_read(dlg, *d, true);
            const Model* m = find_model(d->p.model);
            printer_settings_dialog(dlg, d->p.session(d->session).printer,
                                    d->p.whole_cable() ? "Printer Settings"
                                                       : format("Printer Settings: Session %zu", d->session + 1),
                                    m && m->info().laserjet_printer);
            return TRUE;
        }
        case IDOK: {
            if (!profile_read(dlg, *d, false)) return TRUE;
            const std::string why = d->p.validate();
            if (!why.empty()) {
                error_box(dlg, why);
                return TRUE;
            }
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        case IDCANCEL:
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    }
    return FALSE;
}

} // namespace

bool profile_editor_dialog(HWND owner, Profile& p, ProfileEditMode mode, const AppSettings& s,
                           const UserDirs& dirs, const std::string& title) {
    ProfileDlg d{p, mode, &s, &dirs, title, {}, 0, 0, nullptr, {}};
    if (DialogBoxParamW(instance(), MAKEINTRESOURCEW(IDD_PROFILE), owner, guarded_dialog<profile_proc>,
                        reinterpret_cast<LPARAM>(&d)) != IDOK)
        return false;
    p = d.p;
    return true;
}

// ---------------------------------------------------------------------------
// Profile manager

namespace {

struct ManagerDlg {
    const UserDirs* dirs;
    const AppSettings* s;
    std::vector<std::string> names;
    std::string chosen;
};

void manager_fill(HWND dlg, ManagerDlg& d, const std::string& select) {
    HWND lb = GetDlgItem(dlg, IDC_PROF_LIST);
    SendMessageW(lb, LB_RESETCONTENT, 0, 0);
    d.names = d.dirs->list_profiles();
    int sel = d.names.empty() ? -1 : 0;
    for (size_t i = 0; i < d.names.size(); ++i) {
        SendMessageW(lb, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(widen(d.names[i]).c_str()));
        if (d.names[i] == select) sel = int(i);
    }
    SendMessageW(lb, LB_SETCURSEL, WPARAM(sel), 0);
    for (int id : {IDC_PROF_CONNECT, IDC_PROF_EDIT, IDC_PROF_RENAME, IDC_PROF_COPY, IDC_PROF_DELETE})
        EnableWindow(GetDlgItem(dlg, id), sel >= 0);
}

std::string manager_selected(HWND dlg, const ManagerDlg& d) {
    const LRESULT i = SendDlgItemMessageW(dlg, IDC_PROF_LIST, LB_GETCURSEL, 0, 0);
    return i >= 0 && size_t(i) < d.names.size() ? d.names[size_t(i)] : std::string();
}

INT_PTR CALLBACK manager_proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG: {
        ManagerDlg* d = init_dialog_data<ManagerDlg>(dlg, lp);
        manager_fill(dlg, *d, std::string());
        return TRUE;
    }
    case WM_COMMAND: {
        ManagerDlg* d = dialog_data<ManagerDlg>(dlg);
        const std::string sel = manager_selected(dlg, *d);
        std::string error;
        switch (LOWORD(wp)) {
        case IDC_PROF_LIST:
            if (HIWORD(wp) == LBN_DBLCLK && !sel.empty()) {
                d->chosen = sel;
                EndDialog(dlg, IDOK);
            }
            return TRUE;
        case IDC_PROF_CONNECT:
            if (sel.empty()) return TRUE;
            d->chosen = sel;
            EndDialog(dlg, IDOK);
            return TRUE;
        case IDC_PROF_NEW: {
            std::string name = d->dirs->unique_profile_name("New Profile");
            if (!name_dialog(dlg, L"New Profile", L"&Name of the new profile:", name)) return TRUE;
            if (d->dirs->profile_exists(name)) {
                error_box(dlg, "A profile named \"" + name + "\" already exists.");
                return TRUE;
            }
            Profile p;
            // A new profile is for a terminal that can run.
            const StartModel start = choose_start_model(p.model, d->dirs->roms());
            if (start.model) {
                p.model = start.model->info().name;
                if (start.variant) p.variant = start.variant->id;
            }
            if (!profile_editor_dialog(dlg, p, ProfileEditMode::Save, *d->s, *d->dirs, "New Profile: " + name)) return TRUE;
            if (!save_profile(d->dirs->profile_path(name), p, error)) error_box(dlg, error);
            manager_fill(dlg, *d, name);
            return TRUE;
        }
        case IDC_PROF_EDIT: {
            if (sel.empty()) return TRUE;
            Profile p;
            if (!load_profile(d->dirs->profile_path(sel), p, error)) {
                error_box(dlg, error);
                return TRUE;
            }
            if (!profile_editor_dialog(dlg, p, ProfileEditMode::Save, *d->s, *d->dirs, "Profile: " + sel)) return TRUE;
            if (!save_profile(d->dirs->profile_path(sel), p, error)) error_box(dlg, error);
            return TRUE;
        }
        case IDC_PROF_RENAME: {
            if (sel.empty()) return TRUE;
            std::string name = sel;
            if (!name_dialog(dlg, L"Rename Profile", L"&New name:", name) || name == sel) return TRUE;
            if (!d->dirs->rename_profile(sel, name, error)) error_box(dlg, error);
            manager_fill(dlg, *d, name);
            return TRUE;
        }
        case IDC_PROF_COPY: {
            if (sel.empty()) return TRUE;
            const std::string name = d->dirs->unique_profile_name(sel + " (copy)");
            if (!d->dirs->copy_profile(sel, name, error)) error_box(dlg, error);
            manager_fill(dlg, *d, name);
            return TRUE;
        }
        case IDC_PROF_DELETE: {
            if (sel.empty()) return TRUE;
            if (message_box(dlg, string_with(IDS_DELETE_CONFIRM, sel), MB_YESNO | MB_ICONQUESTION) != IDYES)
                return TRUE;
            if (!d->dirs->delete_profile(sel, error)) error_box(dlg, error);
            manager_fill(dlg, *d, std::string());
            return TRUE;
        }
        case IDCANCEL:
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    }
    return FALSE;
}

} // namespace

std::string profile_manager_dialog(HWND owner, const UserDirs& dirs, const AppSettings& s) {
    ManagerDlg d{&dirs, &s, {}, {}};
    if (DialogBoxParamW(instance(), MAKEINTRESOURCEW(IDD_PROFILES), owner, guarded_dialog<manager_proc>,
                        reinterpret_cast<LPARAM>(&d)) != IDOK)
        return std::string();
    return d.chosen;
}

// ---------------------------------------------------------------------------
// Trust prompt

namespace {
struct TrustDlg {
    const telnet::TlsTrustRequest* req;
    std::string profile;
};

INT_PTR CALLBACK trust_proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG: {
        TrustDlg* d = init_dialog_data<TrustDlg>(dlg, lp);
        const telnet::TlsTrustRequest& r = *d->req;
        SendDlgItemMessageW(dlg, IDC_TRUST_ICON, STM_SETICON,
                            reinterpret_cast<WPARAM>(LoadIconW(nullptr, MAKEINTRESOURCEW(32515) /* IDI_WARNING */)),
                            0);
        std::string text = format("The server certificate of %s:%u (session %u) is not trusted", r.host.c_str(),
                                  r.port, r.station + 1);
        text += r.problem == telnet::TlsTrustProblem::PinMismatch
                    ? ": it does not match the certificate saved in this profile."
                    : ". Someone may be intercepting the connection; connect only if you know this certificate.";
        set_text(dlg, IDC_TRUST_TEXT, text);
        std::string details = "Reason:\t" + r.reason + "\r\n\r\n" + certificate_text(r.peer);
        details += "\r\nTrust Permanently stores the SHA-256 in the profile \"" + d->profile +
                   "\"; only this certificate is accepted afterwards.";
        const UINT tabs = 44;   // dialog units
        SendDlgItemMessageW(dlg, IDC_TRUST_DETAILS, EM_SETTABSTOPS, 1, reinterpret_cast<LPARAM>(&tabs));
        set_text(dlg, IDC_TRUST_DETAILS, details);
        SetFocus(GetDlgItem(dlg, IDCANCEL));
        MessageBeep(MB_ICONWARNING);
        return FALSE;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_TRUST_ONCE:
            EndDialog(dlg, int(telnet::TlsTrustDecision::AcceptOnce) + 100);
            return TRUE;
        case IDC_TRUST_ALWAYS:
            EndDialog(dlg, int(telnet::TlsTrustDecision::AcceptPermanently) + 100);
            return TRUE;
        case IDCANCEL:
            EndDialog(dlg, int(telnet::TlsTrustDecision::Reject) + 100);
            return TRUE;
        }
        break;
    }
    return FALSE;
}
} // namespace

telnet::TlsTrustDecision trust_dialog(HWND owner, const telnet::TlsTrustRequest& req, const std::string& profile) {
    TrustDlg d{&req, profile};
    const INT_PTR r = DialogBoxParamW(instance(), MAKEINTRESOURCEW(IDD_TRUST), owner, guarded_dialog<trust_proc>,
                                      reinterpret_cast<LPARAM>(&d));
    if (r == int(telnet::TlsTrustDecision::AcceptOnce) + 100) return telnet::TlsTrustDecision::AcceptOnce;
    if (r == int(telnet::TlsTrustDecision::AcceptPermanently) + 100) return telnet::TlsTrustDecision::AcceptPermanently;
    return telnet::TlsTrustDecision::Reject;
}

// ---------------------------------------------------------------------------
// Invalid certificate prompt

namespace {
INT_PTR CALLBACK invalid_proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG: {
        const telnet::TlsTrustRequest& r = *init_dialog_data<const telnet::TlsTrustRequest>(dlg, lp);
        SendDlgItemMessageW(dlg, IDC_INVALID_ICON, STM_SETICON,
                            reinterpret_cast<WPARAM>(LoadIconW(nullptr, MAKEINTRESOURCEW(32515) /* IDI_WARNING */)),
                            0);
        set_text(dlg, IDC_INVALID_TEXT,
                 format("The server certificate of %s:%u (session %u) is not valid.", r.host.c_str(), r.port,
                        r.station + 1));
        std::string errors;
        for (const std::string& e : r.errors) errors += e + "\r\n";
        if (errors.empty()) errors = r.reason + "\r\n";
        set_text(dlg, IDC_INVALID_ERRORS, errors);
        const UINT tabs = 44;   // dialog units
        SendDlgItemMessageW(dlg, IDC_INVALID_DETAILS, EM_SETTABSTOPS, 1, reinterpret_cast<LPARAM>(&tabs));
        set_text(dlg, IDC_INVALID_DETAILS, certificate_text(r.peer));
        EnableWindow(GetDlgItem(dlg, IDC_INVALID_CONNECT), FALSE);
        SetFocus(GetDlgItem(dlg, IDCANCEL));
        MessageBeep(MB_ICONWARNING);
        return FALSE;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_INVALID_UNDERSTAND:
            EnableWindow(GetDlgItem(dlg, IDC_INVALID_CONNECT),
                         IsDlgButtonChecked(dlg, IDC_INVALID_UNDERSTAND) == BST_CHECKED);
            return TRUE;
        case IDC_INVALID_CONNECT:
            // Only with the box ticked (an accelerator reaches a disabled
            // button's command through no path, but be sure).
            if (IsDlgButtonChecked(dlg, IDC_INVALID_UNDERSTAND) == BST_CHECKED) EndDialog(dlg, IDOK);
            return TRUE;
        case IDCANCEL:
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    return FALSE;
}
} // namespace

bool certificate_invalid_dialog(HWND owner, const telnet::TlsTrustRequest& req) {
    return DialogBoxParamW(instance(), MAKEINTRESOURCEW(IDD_CERT_INVALID), owner, guarded_dialog<invalid_proc>,
                           reinterpret_cast<LPARAM>(&req)) == IDOK;
}

// ---------------------------------------------------------------------------
// Keymap editor

namespace {

struct EntryDlg {
    KeymapEntry e;
    std::string original_mods;
    bool orig_shift = false, orig_ctrl = false, orig_alt = false, orig_any = false;
};

void mods_flags(const std::string& mods, bool& shift, bool& ctrl, bool& alt, bool& any) {
    shift = ctrl = alt = any = false;
    for (const std::string& w : split_words(to_lower(mods))) {
        if (w == "*" || w == "any") any = true;
        else if (w.find("shift") != std::string::npos) shift = true;
        else if (w.find("ctrl") != std::string::npos || w == "control") ctrl = true;
        else if (w.find("alt") != std::string::npos) alt = true;
    }
}

const char* const kKeyboards[] = {"Both", "122-key", "Enhanced"};
const char* const kKeyboardValues[] = {"", "122", "enhanced"};

constexpr UINT_PTR kCaptureSubclass = 1;

LRESULT capture_message(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

LRESULT CALLBACK capture_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    return guarded(GetParent(hwnd), LRESULT(0), [&] { return capture_message(hwnd, msg, wp, lp); });
}

LRESULT capture_message(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_GETDLGCODE:
        return DLGC_WANTALLKEYS | DLGC_WANTCHARS;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        const uint32_t hid = hid_from_key_message(wp, lp);
        if (!hid) return 0;
        HWND dlg = GetParent(hwnd);
        const bool shift = GetKeyState(VK_SHIFT) < 0, ctrl = GetKeyState(VK_CONTROL) < 0,
                   alt = GetKeyState(VK_MENU) < 0;
        const uint8_t own = host_modifier_bit(hid);
        // A modifier pressed on its own is the key itself, without modifiers.
        const bool m_shift = shift && !(own & (kModLShift | kModRShift));
        const bool m_ctrl = ctrl && !(own & (kModLCtrl | kModRCtrl));
        const bool m_alt = alt && !(own & (kModLAlt | kModRAlt));
        const std::string name = host_key_name(hid);
        SetDlgItemTextW(dlg, IDC_KE_HOST, widen(name).c_str());
        CheckDlgButton(dlg, IDC_KE_SHIFT, m_shift ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_KE_CTRL, m_ctrl ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_KE_ALT, m_alt ? BST_CHECKED : BST_UNCHECKED);
        std::string shown = (m_ctrl ? "Ctrl+" : "") + std::string(m_alt ? "Alt+" : "") + (m_shift ? "Shift+" : "") + name;
        SetWindowTextW(hwnd, widen(shown).c_str());
        return 0;
    }
    case WM_KEYUP:
    case WM_SYSKEYUP:
    case WM_CHAR:
    case WM_SYSCHAR:
        return 0;
    case WM_NCDESTROY:
        RemoveWindowSubclass(hwnd, capture_proc, kCaptureSubclass);
        break;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

INT_PTR CALLBACK entry_proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG: {
        EntryDlg* d = init_dialog_data<EntryDlg>(dlg, lp);
        SetWindowSubclass(GetDlgItem(dlg, IDC_KE_CAPTURE), capture_proc, kCaptureSubclass, 0);
        SetDlgItemTextW(dlg, IDC_KE_CAPTURE, L"(click here, then press a key)");
        for (uint32_t hid = 0x04; hid <= 0xE7; ++hid) {
            const std::string n = host_key_name(hid);
            if (n.rfind("0x", 0) != 0) combo_add(dlg, IDC_KE_HOST, n);
        }
        set_text(dlg, IDC_KE_HOST, d->e.host);
        mods_flags(d->e.mods, d->orig_shift, d->orig_ctrl, d->orig_alt, d->orig_any);
        d->original_mods = d->e.mods;
        CheckDlgButton(dlg, IDC_KE_SHIFT, d->orig_shift ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_KE_CTRL, d->orig_ctrl ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_KE_ALT, d->orig_alt ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_KE_ANY, d->orig_any ? BST_CHECKED : BST_UNCHECKED);
        combo_add(dlg, IDC_KE_TO, "none");
        combo_add(dlg, IDC_KE_TO, "positional");
        for (const std::string& f : terminal_function_names()) combo_add(dlg, IDC_KE_TO, f);
        set_text(dlg, IDC_KE_TO, d->e.to);
        for (int i = 0; i < 3; ++i) {
            combo_add(dlg, IDC_KE_KEYBOARD, kKeyboards[i]);
            if (to_lower(d->e.keyboard) == kKeyboardValues[i] || (i == 0 && to_lower(d->e.keyboard) == "both"))
                combo_set_sel(dlg, IDC_KE_KEYBOARD, i);
        }
        if (combo_sel(dlg, IDC_KE_KEYBOARD) < 0) combo_set_sel(dlg, IDC_KE_KEYBOARD, 0);
        CheckDlgButton(dlg, IDC_KE_TAP, d->e.tap ? BST_CHECKED : BST_UNCHECKED);
        return TRUE;
    }
    case WM_COMMAND: {
        EntryDlg* d = dialog_data<EntryDlg>(dlg);
        if (LOWORD(wp) == IDOK) {
            KeymapEntry e = d->e;
            e.host = trim(get_text(dlg, IDC_KE_HOST));
            e.to = trim(get_text(dlg, IDC_KE_TO));
            const bool shift = IsDlgButtonChecked(dlg, IDC_KE_SHIFT) == BST_CHECKED;
            const bool ctrl = IsDlgButtonChecked(dlg, IDC_KE_CTRL) == BST_CHECKED;
            const bool alt = IsDlgButtonChecked(dlg, IDC_KE_ALT) == BST_CHECKED;
            const bool any = IsDlgButtonChecked(dlg, IDC_KE_ANY) == BST_CHECKED;
            if (shift == d->orig_shift && ctrl == d->orig_ctrl && alt == d->orig_alt && any == d->orig_any) {
                e.mods = d->original_mods;   // keep left/right detail the boxes cannot show
            } else {
                std::string m;
                if (shift) m += "shift ";
                if (ctrl) m += "ctrl ";
                if (alt) m += "alt ";
                if (any) m += "*";
                e.mods = trim(m);
            }
            const int kb = combo_sel(dlg, IDC_KE_KEYBOARD);
            e.keyboard = kb > 0 && kb < 3 ? kKeyboardValues[kb] : "";
            e.tap = IsDlgButtonChecked(dlg, IDC_KE_TAP) == BST_CHECKED;
            std::string error;
            if (!check_keymap_entry(e, error)) {
                error_box(dlg, error);
                return TRUE;
            }
            d->e = e;
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) {
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    }
    return FALSE;
}

bool entry_dialog(HWND owner, KeymapEntry& e) {
    EntryDlg d;
    d.e = e;
    if (DialogBoxParamW(instance(), MAKEINTRESOURCEW(IDD_KEYMAP_ENTRY), owner, guarded_dialog<entry_proc>,
                        reinterpret_cast<LPARAM>(&d)) != IDOK)
        return false;
    e = d.e;
    return true;
}

struct KeymapDlg {
    KeymapFile file;
    std::vector<const KeymapTemplate*> choices;
};

void keymap_fill(HWND dlg, KeymapDlg& d, int select) {
    d.choices = keymap_layout_choices(d.file.base);
    SendDlgItemMessageW(dlg, IDC_KM_LAYOUT, CB_RESETCONTENT, 0, 0);
    for (size_t i = 0; i < d.choices.size(); ++i) {
        combo_add(dlg, IDC_KM_LAYOUT, d.choices[i]->name);
        if (find_keymap_template(d.file.base) == d.choices[i]) combo_set_sel(dlg, IDC_KM_LAYOUT, int(i));
    }
    HWND lv = GetDlgItem(dlg, IDC_KM_LIST);
    ListView_DeleteAllItems(lv);
    int row = 0;
    for (const KeymapEntry& e : d.file.entries) {
        lv_set(lv, row, 0, e.host);
        lv_set(lv, row, 1, e.mods.empty() ? std::string("-") : e.mods == "*" ? std::string("any") : e.mods);
        lv_set(lv, row, 2, e.to);
        lv_set(lv, row, 3, e.keyboard.empty() ? std::string("both") : e.keyboard);
        std::string opt;
        if (e.tap) opt += "tap ";
        if (!e.shift.empty()) opt += "shift " + e.shift + " ";
        if (!e.alt.empty()) opt += "alt " + e.alt;
        lv_set(lv, row, 4, trim(opt));
        ++row;
    }
    lv_select(lv, std::min(select, row - 1));
    set_text(dlg, IDC_KM_BASE, keymap_base_text(d.file.base));
}

INT_PTR CALLBACK keymap_proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG: {
        KeymapDlg* d = init_dialog_data<KeymapDlg>(dlg, lp);
        HWND lv = GetDlgItem(dlg, IDC_KM_LIST);
        ListView_SetExtendedListViewStyle(lv, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        lv_add_column(lv, 0, L"PC key", dlu_x(dlg, 60));
        lv_add_column(lv, 1, L"Modifiers", dlu_x(dlg, 48));
        lv_add_column(lv, 2, L"Terminal key", dlu_x(dlg, 58));
        lv_add_column(lv, 3, L"Keyboard", dlu_x(dlg, 42));
        lv_add_column(lv, 4, L"Options", dlu_x(dlg, 70));
        keymap_fill(dlg, *d, 0);
        return TRUE;
    }
    case WM_NOTIFY: {
        const NMHDR* n = reinterpret_cast<const NMHDR*>(lp);
        if (n->idFrom == IDC_KM_LIST && n->code == NM_DBLCLK) {
            SendMessageW(dlg, WM_COMMAND, IDC_KM_EDIT, 0);
            return TRUE;
        }
        break;
    }
    case WM_COMMAND: {
        KeymapDlg* d = dialog_data<KeymapDlg>(dlg);
        const int sel = lv_selected(GetDlgItem(dlg, IDC_KM_LIST));
        switch (LOWORD(wp)) {
        case IDC_KM_ADD: {
            KeymapEntry e;
            e.host = "F1";
            e.to = "f1";
            if (!entry_dialog(dlg, e)) return TRUE;
            d->file.entries.push_back(e);
            keymap_fill(dlg, *d, int(d->file.entries.size()) - 1);
            return TRUE;
        }
        case IDC_KM_EDIT:
            if (sel < 0 || size_t(sel) >= d->file.entries.size()) return TRUE;
            if (entry_dialog(dlg, d->file.entries[size_t(sel)])) keymap_fill(dlg, *d, sel);
            return TRUE;
        case IDC_KM_REMOVE:
            if (sel < 0 || size_t(sel) >= d->file.entries.size()) return TRUE;
            d->file.entries.erase(d->file.entries.begin() + sel);
            keymap_fill(dlg, *d, sel);
            return TRUE;
        case IDC_KM_LAYOUT: {
            if (HIWORD(wp) != CBN_SELCHANGE) break;
            const int i = combo_sel(dlg, IDC_KM_LAYOUT);
            if (i < 0 || size_t(i) >= d->choices.size()) return TRUE;
            d->file.base = d->choices[size_t(i)]->id;
            keymap_fill(dlg, *d, sel);
            return TRUE;
        }
        case IDC_KM_RESET:
            if (message_box(dlg,
                            "Restore the default keymap? Your changes are removed and the layout becomes IBM "
                            "Personal Communications.",
                            MB_YESNO | MB_ICONQUESTION) != IDYES)
                return TRUE;
            d->file = KeymapFile();   // base "pcomm", no changes
            keymap_fill(dlg, *d, 0);
            return TRUE;
        case IDOK:
            EndDialog(dlg, IDOK);
            return TRUE;
        case IDCANCEL:
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    }
    return FALSE;
}

} // namespace

bool keymap_dialog(HWND owner, KeymapFile& file) {
    KeymapDlg d{file, {}};
    if (DialogBoxParamW(instance(), MAKEINTRESOURCEW(IDD_KEYMAP), owner, guarded_dialog<keymap_proc>,
                        reinterpret_cast<LPARAM>(&d)) != IDOK)
        return false;
    file = d.file;
    return true;
}

// ---------------------------------------------------------------------------
// About

namespace {
// The third-party notices, embedded as RCDATA (res/notices.txt, UTF-8 with
// LF line ends), converted for a multi-line edit control.
std::wstring load_notices() {
    HRSRC r = FindResourceW(instance(), MAKEINTRESOURCEW(IDR_NOTICES), MAKEINTRESOURCEW(10) /* RT_RCDATA */);
    if (!r) return L"(notices not found)";
    HGLOBAL g = LoadResource(instance(), r);
    const char* data = g ? static_cast<const char*>(LockResource(g)) : nullptr;
    if (!data) return L"(notices not found)";
    std::string text(data, SizeofResource(instance(), r));
    std::string crlf;
    crlf.reserve(text.size() + text.size() / 32);
    for (char c : text) {
        if (c == '\r') continue;
        if (c == '\n') crlf += '\r';
        crlf += c;
    }
    return widen(crlf);
}

INT_PTR CALLBACK about_proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG: {
        const UserDirs* dirs = reinterpret_cast<const UserDirs*>(lp);
        set_text(dlg, IDC_ABOUT_TEXT,
                 std::string("em34xxw version ") + EM34XX_VERSION_STRING +
                     "\r\nIBM 34xx Display Station Emulator"
                     "\r\nFree software under the GNU GPL, version 3 or later; no warranty."
                     "\r\n\r\nUser folder: " +
                     dirs->root() + "\r\nTLS: " + (telnet::tls_backend_name() ? telnet::tls_backend_name() : "none"));
        const std::string url = EM34XX_HOMEPAGE_URL;
        set_text(dlg, IDC_ABOUT_LINK,
                 url.empty() ? std::string("Project page: to be announced")
                             : "Project page: <a href=\"" + url + "\">" + url + "</a>");
        SetDlgItemTextW(dlg, IDC_ABOUT_NOTICES, load_notices().c_str());
        return TRUE;
    }
    case WM_NOTIFY: {
        const NMHDR* h = reinterpret_cast<const NMHDR*>(lp);
        if (h->idFrom == IDC_ABOUT_LINK && (h->code == NM_CLICK || h->code == NM_RETURN)) {
            const NMLINK* link = reinterpret_cast<const NMLINK*>(lp);
            if (link->item.szUrl[0])
                ShellExecuteW(dlg, L"open", link->item.szUrl, nullptr, nullptr, SW_SHOWNORMAL);
            return TRUE;
        }
        break;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL) {
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        break;
    }
    return FALSE;
}
} // namespace

void about_dialog(HWND owner, const UserDirs& dirs) {
    DialogBoxParamW(instance(), MAKEINTRESOURCEW(IDD_ABOUT), owner, guarded_dialog<about_proc>,
                    reinterpret_cast<LPARAM>(const_cast<UserDirs*>(&dirs)));
}

// ---------------------------------------------------------------------------
// File association

namespace {
bool set_reg(const std::wstring& key, const std::wstring& value, std::string& error) {
    HKEY h = nullptr;
    LONG r = RegCreateKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &h, nullptr);
    if (r == ERROR_SUCCESS) {
        r = RegSetValueExW(h, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
                           DWORD((value.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(h);
    }
    if (r != ERROR_SUCCESS) {
        error = "cannot write HKEY_CURRENT_USER\\" + narrow(key) + format(" (error %ld)", long(r));
        return false;
    }
    return true;
}
} // namespace

bool register_file_association(std::string& error) {
    const std::wstring exe = widen(module_path());
    const std::wstring base = L"Software\\Classes\\";
    const std::wstring prog = L"em34xx.Profile";
    if (!set_reg(base + L".em34xx", prog, error)) return false;
    if (!set_reg(base + prog, load_string(IDS_FILE_TYPE_NAME), error)) return false;
    if (!set_reg(base + prog + L"\\DefaultIcon", L"\"" + exe + L"\",-" + std::to_wstring(IDI_PROFILE), error))
        return false;
    if (!set_reg(base + prog + L"\\shell\\open\\command", L"\"" + exe + L"\" \"%1\"", error)) return false;
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return true;
}

} // namespace win32
} // namespace em34xx
