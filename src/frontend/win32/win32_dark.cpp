// SPDX-License-Identifier: GPL-3.0-or-later
#include "frontend/win32/win32_dark.hpp"

#include <commctrl.h>
#include <uxtheme.h>
#include <vssym32.h>

#include <iterator>
#include <string>

namespace em34xx {
namespace win32 {

void fill(HDC dc, const RECT& r, COLORREF c) {
    const COLORREF old = SetDCBrushColor(dc, c);
    FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    SetDCBrushColor(dc, old);
}

bool windows10_build_at_least(DWORD build) {
    OSVERSIONINFOEXW v;
    ZeroMemory(&v, sizeof v);
    v.dwOSVersionInfoSize = sizeof v;
    v.dwMajorVersion = 10;
    v.dwMinorVersion = 0;
    v.dwBuildNumber = build;
    ULONGLONG mask = 0;
    mask = VerSetConditionMask(mask, VER_MAJORVERSION, VER_GREATER_EQUAL);
    mask = VerSetConditionMask(mask, VER_MINORVERSION, VER_GREATER_EQUAL);
    mask = VerSetConditionMask(mask, VER_BUILDNUMBER, VER_GREATER_EQUAL);
    return VerifyVersionInfoW(&v, VER_MAJORVERSION | VER_MINORVERSION | VER_BUILDNUMBER, mask) != FALSE;
}

// Windows 10 1903 (build 18362) and later. The app mode came with 1607 and
// the controls' dark themes (DarkMode_*) with 1809, but on 1809 uxtheme's
// ordinal 135 is AllowDarkModeForApp, which is thought to need further
// undocumented calls per window before a menu turns dark (not tried);
// from 1903 it is SetPreferredAppMode, which is enough alone. Dark before
// 1903 could be dark bars and dialogs among light menus. The manifest
// declares Windows 10, so VerifyVersionInfo sees the real version.
constexpr DWORD kDarkModeBuild = 18362;
bool dark_mode_supported() { return windows10_build_at_least(kDarkModeBuild); }

namespace {
bool high_contrast_on() {
    HIGHCONTRASTW hc;
    ZeroMemory(&hc, sizeof hc);
    hc.cbSize = sizeof hc;
    return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof hc, &hc, 0) && (hc.dwFlags & HCF_HIGHCONTRASTON);
}
} // namespace

bool high_contrast_dark() {
    if (!high_contrast_on()) return false;
    const COLORREF face = GetSysColor(COLOR_BTNFACE);
    // Rec. 601 luma, 0..255: below the middle is a dark face.
    return GetRValue(face) * 299 + GetGValue(face) * 587 + GetBValue(face) * 114 < 128 * 1000;
}

bool dark_mode_enabled() {
    if (high_contrast_on()) return false;
    DWORD light = 1, size = sizeof light;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size) != ERROR_SUCCESS)
        return false;
    return light == 0;
}

// DWMWA_USE_IMMERSIVE_DARK_MODE is 20 from Windows 10 20H1 (build 19041);
// 1903 to 1909 know the same switch as attribute 19 (undocumented), tried
// when 20 is refused. Looked up at run time: dwmapi is not linked.
void dark_title_bar(HWND h, bool dark) {
    using Fn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    static const Fn set = [] {
        HMODULE dwm = LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return dwm ? reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(dwm, "DwmSetWindowAttribute")))
                   : nullptr;
    }();
    if (!set) return;
    const BOOL on = dark ? TRUE : FALSE;
    if (FAILED(set(h, 20, &on, sizeof on))) set(h, 19, &on, sizeof on);
}

// Windows documents no way to make a pop-up menu dark; its own programs,
// and Win32 programs such as Notepad++, call two exports of uxtheme.dll
// that have only an ordinal: 135, SetPreferredAppMode, and 136,
// FlushMenuThemes. They are looked up only where dark mode is followed,
// from Windows 10 1903 (build 18362): on 1809, 135 is another function,
// and on an earlier Windows the ordinals may be anything.
void dark_menus(bool dark) {
    using SetMode = int(WINAPI*)(int);
    using Flush = void(WINAPI*)();
    static const bool have = dark_mode_supported();
    static HMODULE ux = have ? LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) : nullptr;
    if (!ux) return;
    static const auto set_mode =
        reinterpret_cast<SetMode>(reinterpret_cast<void*>(GetProcAddress(ux, MAKEINTRESOURCEA(135))));
    static const auto flush = reinterpret_cast<Flush>(reinterpret_cast<void*>(GetProcAddress(ux, MAKEINTRESOURCEA(136))));
    if (!set_mode || !flush) return;
    // Never called while the app mode has only been light: nothing to undo.
    static bool used = false;
    if (!dark && !used) return;
    used = true;
    set_mode(dark ? 2 : 0);   // ForceDark : Default
    flush();
}

// ---------------------------------------------------------------------------
// Dialog boxes
//
// Each control is given what its class needs while dark:
//   push button            the DarkMode_Explorer theme (Windows' own dark buttons)
//   edit, combo box        DarkMode_CFD (the dark field and border of the file
//                          dialog), colours from WM_CTLCOLOREDIT / LISTBOX
//   list box               DarkMode_Explorer (its scroll bar), colours as above
//   list view              DarkMode_Explorer, its colours; its header DarkMode_ItemsView
//   static, link           colours from WM_CTLCOLORSTATIC
//   check box, radio       painted here (subclassed): a themed button draws
//   button, group box      its text black whatever WM_CTLCOLORSTATIC says
//   tab control            painted here (subclassed): no dark theme has tabs
// and back to the default theme when light. A dialog inside the dialog (a
// tab's page) loses the tab texture while dark.

namespace {

const wchar_t kDarkProp[] = L"em34xx.dark";
constexpr UINT_PTR kSubclassId = 0x3478;

HBRUSH bar_brush() {
    static const HBRUSH b = CreateSolidBrush(kDarkBar);
    return b;
}

HBRUSH field_brush() {
    static const HBRUSH b = CreateSolidBrush(kDarkField);
    return b;
}

bool class_is(HWND h, const wchar_t* name) {
    wchar_t cls[64] = {};
    GetClassNameW(h, cls, int(std::size(cls)));
    return lstrcmpiW(cls, name) == 0;
}

// The dialog a control is in, outermost: what carries the dark flag.
HWND top_dialog(HWND h) {
    HWND top = GetAncestor(h, GA_ROOT);
    return top ? top : h;
}

UINT button_type(HWND h) { return UINT(GetWindowLongPtrW(h, GWL_STYLE) & BS_TYPEMASK); }

bool is_check_or_radio(UINT type) {
    return type == BS_CHECKBOX || type == BS_AUTOCHECKBOX || type == BS_3STATE || type == BS_AUTO3STATE ||
           type == BS_RADIOBUTTON || type == BS_AUTORADIOBUTTON;
}

bool hide_accel(HWND h) { return (SendMessageW(h, WM_QUERYUISTATE, 0, 0) & UISF_HIDEACCEL) != 0; }
bool hide_focus(HWND h) { return (SendMessageW(h, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS) != 0; }

std::wstring window_text(HWND h) {
    std::wstring s(size_t(GetWindowTextLengthW(h)) + 1, L'\0');
    s.resize(size_t(GetWindowTextW(h, &s[0], int(s.size()))));
    return s;
}

void draw_text(HWND h, HDC dc, const std::wstring& text, RECT& r, DWORD flags, bool enabled) {
    if (hide_accel(h)) flags |= DT_HIDEPREFIX;
    const int mode = SetBkMode(dc, TRANSPARENT);
    const COLORREF old = SetTextColor(dc, enabled ? kDarkText : kDarkTextDisabled);
    DrawTextW(dc, text.c_str(), int(text.size()), &r, flags);
    SetTextColor(dc, old);
    SetBkMode(dc, mode);
}

// A check box or radio button: the theme's glyph (dark under
// DarkMode_Explorer), the text in the dark colour, the focus rectangle.
void paint_check(HWND h, HDC dc) {
    RECT c;
    GetClientRect(h, &c);
    fill(dc, c, kDarkBar);
    const UINT type = button_type(h);
    const bool radio = type == BS_RADIOBUTTON || type == BS_AUTORADIOBUTTON;
    const LRESULT check = SendMessageW(h, BM_GETCHECK, 0, 0);
    const LRESULT state = SendMessageW(h, BM_GETSTATE, 0, 0);
    const bool enabled = IsWindowEnabled(h) != FALSE;
    const bool pushed = (state & BST_PUSHED) != 0;
    const bool hot = (state & BST_HOT) != 0;
    const int base = !enabled ? 4 : pushed ? 3 : hot ? 2 : 1;   // NORMAL HOT PRESSED DISABLED
    int part, st;
    if (radio) {
        part = BP_RADIOBUTTON;
        st = (check == BST_CHECKED ? RBS_CHECKEDNORMAL : RBS_UNCHECKEDNORMAL) + base - 1;
    } else {
        part = BP_CHECKBOX;
        st = (check == BST_CHECKED         ? CBS_CHECKEDNORMAL
              : check == BST_INDETERMINATE ? CBS_MIXEDNORMAL
                                           : CBS_UNCHECKEDNORMAL) + base - 1;
    }
    HFONT font = reinterpret_cast<HFONT>(SendMessageW(h, WM_GETFONT, 0, 0));
    HGDIOBJ old_font = font ? SelectObject(dc, font) : nullptr;
    TEXTMETRICW tm;
    GetTextMetricsW(dc, &tm);

    SIZE glyph = {13, 13};
    HTHEME theme = OpenThemeData(h, L"Button");
    if (theme) GetThemePartSize(theme, dc, part, st, nullptr, TS_DRAW, &glyph);
    RECT g = {c.left, c.top + (c.bottom - c.top - glyph.cy) / 2, c.left + glyph.cx, 0};
    g.bottom = g.top + glyph.cy;
    if (theme) {
        DrawThemeBackground(theme, dc, part, st, &g, nullptr);
        CloseThemeData(theme);
    } else {
        DrawFrameControl(dc, &g, DFC_BUTTON,
                         (radio ? DFCS_BUTTONRADIO : DFCS_BUTTONCHECK) | (check == BST_CHECKED ? DFCS_CHECKED : 0) |
                             (enabled ? 0 : DFCS_INACTIVE));
    }

    const std::wstring text = window_text(h);
    RECT t = c;
    t.left = g.right + tm.tmAveCharWidth / 2 + 1;
    const bool multi = (GetWindowLongPtrW(h, GWL_STYLE) & BS_MULTILINE) != 0;
    const DWORD flags = multi ? DT_WORDBREAK : DT_SINGLELINE | DT_VCENTER;
    if (!text.empty()) {
        RECT measure = t;
        DrawTextW(dc, text.c_str(), int(text.size()), &measure, flags | DT_CALCRECT);
        if (!multi) OffsetRect(&measure, 0, (t.bottom - t.top - (measure.bottom - measure.top)) / 2 - (measure.top - t.top));
        draw_text(h, dc, text, t, flags, enabled);
        if (GetFocus() == h && !hide_focus(h)) {
            InflateRect(&measure, 1, 1);
            const COLORREF old = SetTextColor(dc, kDarkText);
            DrawFocusRect(dc, &measure);
            SetTextColor(dc, old);
        }
    }
    if (old_font) SelectObject(dc, old_font);
}

// A group box: its frame in the divider colour and its caption; the inside
// is left alone (its controls are its siblings).
void paint_group(HWND h, HDC dc) {
    RECT c;
    GetClientRect(h, &c);
    HFONT font = reinterpret_cast<HFONT>(SendMessageW(h, WM_GETFONT, 0, 0));
    HGDIOBJ old_font = font ? SelectObject(dc, font) : nullptr;
    TEXTMETRICW tm;
    GetTextMetricsW(dc, &tm);
    const std::wstring text = window_text(h);
    RECT t = {c.left + tm.tmAveCharWidth, c.top, c.right - tm.tmAveCharWidth, c.top + tm.tmHeight};
    if (!text.empty()) DrawTextW(dc, text.c_str(), int(text.size()), &t, DT_SINGLELINE | DT_CALCRECT);
    RECT frame = c;
    frame.top += tm.tmHeight / 2;
    const COLORREF line = kDarkDivider;
    fill(dc, RECT{frame.left, frame.top, frame.left + 1, frame.bottom}, line);
    fill(dc, RECT{frame.right - 1, frame.top, frame.right, frame.bottom}, line);
    fill(dc, RECT{frame.left, frame.bottom - 1, frame.right, frame.bottom}, line);
    if (text.empty()) {
        fill(dc, RECT{frame.left, frame.top, frame.right, frame.top + 1}, line);
    } else {
        fill(dc, RECT{frame.left, frame.top, t.left - 2, frame.top + 1}, line);
        fill(dc, RECT{t.right + 2, frame.top, frame.right, frame.top + 1}, line);
        fill(dc, RECT{t.left - 2, t.top, t.right + 2, t.bottom}, kDarkBar);
        draw_text(h, dc, text, t, DT_SINGLELINE, IsWindowEnabled(h) != FALSE);
    }
    if (old_font) SelectObject(dc, old_font);
}

// A tab control: the tabs, the selected one lighter and joined to the page
// area, and the page area's frame (the page itself is a window over it).
void paint_tabs(HWND h, HDC dc) {
    RECT c;
    GetClientRect(h, &c);
    fill(dc, c, kDarkBar);
    RECT page = c;
    TabCtrl_AdjustRect(h, FALSE, &page);
    InflateRect(&page, 2, 2);
    HFONT font = reinterpret_cast<HFONT>(SendMessageW(h, WM_GETFONT, 0, 0));
    HGDIOBJ old_font = font ? SelectObject(dc, font) : nullptr;
    const int count = TabCtrl_GetItemCount(h);
    const int sel = TabCtrl_GetCurSel(h);
    fill(dc, RECT{page.left, page.top, page.right, page.top + 1}, kDarkDivider);
    fill(dc, RECT{page.left, page.top, page.left + 1, page.bottom}, kDarkDivider);
    fill(dc, RECT{page.right - 1, page.top, page.right, page.bottom}, kDarkDivider);
    fill(dc, RECT{page.left, page.bottom - 1, page.right, page.bottom}, kDarkDivider);
    for (int i = 0; i < count; ++i) {
        RECT r;
        if (!TabCtrl_GetItemRect(h, i, &r)) continue;
        if (i == sel) {
            InflateRect(&r, 2, 2);
            r.bottom += 1;   // over the page frame's top line: the tab opens onto the page
        }
        fill(dc, r, kDarkDivider);
        RECT in = r;
        InflateRect(&in, -1, -1);
        if (i == sel) in.bottom += 1;
        fill(dc, in, i == sel ? kDarkBar : kDarkField);
        wchar_t label[128] = {};
        TCITEMW item;
        ZeroMemory(&item, sizeof item);
        item.mask = TCIF_TEXT;
        item.pszText = label;
        item.cchTextMax = int(std::size(label));
        TabCtrl_GetItem(h, i, &item);
        draw_text(h, dc, label, in, DT_SINGLELINE | DT_CENTER | DT_VCENTER, IsWindowEnabled(h) != FALSE);
        if (i == sel && GetFocus() == h && !hide_focus(h)) {
            RECT f = in;
            InflateRect(&f, -2, -2);
            const COLORREF old = SetTextColor(dc, kDarkText);
            DrawFocusRect(dc, &f);
            SetTextColor(dc, old);
        }
    }
    if (old_font) SelectObject(dc, old_font);
}

// The controls painted here: while their dialog is dark, WM_PAINT is
// theirs; their own drawing outside WM_PAINT (a check, focus, a state
// change) is followed by a repaint.
LRESULT CALLBACK dark_control_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(h, dark_control_proc, id);
        return DefSubclassProc(h, msg, wp, lp);
    }
    if (!dialog_is_dark(h)) return DefSubclassProc(h, msg, wp, lp);
    const bool tabs = class_is(h, WC_TABCONTROLW);
    switch (msg) {
    case WM_ERASEBKGND:
        return TRUE;
    case WM_PAINT:
    case WM_PRINTCLIENT: {
        PAINTSTRUCT ps;
        HDC dc = msg == WM_PAINT ? BeginPaint(h, &ps) : reinterpret_cast<HDC>(wp);
        const bool group = !tabs && button_type(h) == BS_GROUPBOX;
        // Check boxes, radio buttons and tabs fill their whole client area:
        // drawn in a buffer, so a repaint does not flicker. A group box
        // leaves its inside alone and is drawn straight.
        static const HRESULT buffers = BufferedPaintInit();
        HDC mem = nullptr;
        HPAINTBUFFER buf = nullptr;
        if (!group && SUCCEEDED(buffers)) {
            RECT c;
            GetClientRect(h, &c);
            buf = BeginBufferedPaint(dc, &c, BPBF_COMPATIBLEBITMAP, nullptr, &mem);
        }
        HDC target = buf ? mem : dc;
        if (tabs) paint_tabs(h, target);
        else if (group) paint_group(h, target);
        else paint_check(h, target);
        if (buf) EndBufferedPaint(buf, TRUE);
        if (msg == WM_PAINT) EndPaint(h, &ps);
        return 0;
    }
    case WM_MOUSEMOVE:
    case WM_MOUSELEAVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP: {
        // Drawn again only when what is drawn changes (hot, pushed,
        // checked); the tabs draw no hot state.
        if (tabs) return DefSubclassProc(h, msg, wp, lp);
        const LRESULT before = SendMessageW(h, BM_GETSTATE, 0, 0);
        const LRESULT r = DefSubclassProc(h, msg, wp, lp);
        if (SendMessageW(h, BM_GETSTATE, 0, 0) != before) InvalidateRect(h, nullptr, FALSE);
        return r;
    }
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
    case WM_ENABLE:
    case WM_SETTEXT:
    case WM_UPDATEUISTATE:
    case BM_SETCHECK:
    case BM_SETSTATE:
    case TCM_SETCURSEL: {
        const LRESULT r = DefSubclassProc(h, msg, wp, lp);
        InvalidateRect(h, nullptr, FALSE);
        return r;
    }
    default: return DefSubclassProc(h, msg, wp, lp);
    }
}

bool has_border(HWND h) {
    return (GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_CLIENTEDGE) || (GetWindowLongPtrW(h, GWL_STYLE) & WS_BORDER);
}

// A list box or list view while dark: its sunken border is drawn light
// whatever its theme, painted over in the divider colour after Windows
// draws it; and a list view's header, under DarkMode_ItemsView, has a dark
// background but black text, given the light text through the header's
// NM_CUSTOMDRAW (which the header sends to the list view).
LRESULT CALLBACK dark_list_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(h, dark_list_proc, id);
        return DefSubclassProc(h, msg, wp, lp);
    }
    if (msg == WM_NOTIFY && dialog_is_dark(h)) {
        NMCUSTOMDRAW* cd = reinterpret_cast<NMCUSTOMDRAW*>(lp);
        if (cd && cd->hdr.code == NM_CUSTOMDRAW && class_is(cd->hdr.hwndFrom, WC_HEADERW)) {
            if (cd->dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
            if (cd->dwDrawStage == CDDS_ITEMPREPAINT) {
                SetTextColor(cd->hdc, kDarkText);
                return CDRF_DODEFAULT;
            }
        }
    }
    const LRESULT r = DefSubclassProc(h, msg, wp, lp);
    if (msg == WM_NCPAINT && dialog_is_dark(h) && has_border(h)) {
        const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
        const int edge = (ex & WS_EX_CLIENTEDGE) ? GetSystemMetrics(SM_CXEDGE) : 1;
        RECT w;
        GetWindowRect(h, &w);
        OffsetRect(&w, -w.left, -w.top);
        if (HDC dc = GetWindowDC(h)) {
            for (int i = 0; i < edge; ++i) {
                const COLORREF c = i == 0 ? kDarkDivider : kDarkField;
                fill(dc, RECT{w.left, w.top, w.right, w.top + 1}, c);
                fill(dc, RECT{w.left, w.bottom - 1, w.right, w.bottom}, c);
                fill(dc, RECT{w.left, w.top, w.left + 1, w.bottom}, c);
                fill(dc, RECT{w.right - 1, w.top, w.right, w.bottom}, c);
                InflateRect(&w, -1, -1);
            }
            ReleaseDC(h, dc);
        }
    }
    return r;
}

// A disabled push button: Windows' dark theme dims its text so little that
// it reads as enabled; drawn here with the theme's disabled background and
// the disabled text colour. Answered through the dialog's NM_CUSTOMDRAW.
bool paint_disabled_button(NMCUSTOMDRAW& cd) {
    HWND h = cd.hdr.hwndFrom;
    if (cd.dwDrawStage != CDDS_PREPAINT || IsWindowEnabled(h)) return false;
    HTHEME theme = OpenThemeData(h, L"Button");
    if (!theme) return false;
    RECT r = cd.rc;
    if (IsThemeBackgroundPartiallyTransparent(theme, BP_PUSHBUTTON, PBS_DISABLED)) fill(cd.hdc, r, kDarkBar);
    DrawThemeBackground(theme, cd.hdc, BP_PUSHBUTTON, PBS_DISABLED, &r, nullptr);
    CloseThemeData(theme);
    HFONT font = reinterpret_cast<HFONT>(SendMessageW(h, WM_GETFONT, 0, 0));
    HGDIOBJ old_font = font ? SelectObject(cd.hdc, font) : nullptr;
    draw_text(h, cd.hdc, window_text(h), r, DT_SINGLELINE | DT_CENTER | DT_VCENTER, false);
    if (old_font) SelectObject(cd.hdc, old_font);
    return true;
}

void style_control(HWND h, bool dark) {
    const wchar_t* light = nullptr;   // SetWindowTheme(h, nullptr, nullptr): the class's default theme
    if (class_is(h, L"Button")) {
        const UINT type = button_type(h);
        if (type == BS_GROUPBOX || is_check_or_radio(type)) {
            SetWindowSubclass(h, dark_control_proc, kSubclassId, 0);
            SetWindowTheme(h, dark ? L"DarkMode_Explorer" : light, nullptr);
        } else if (type != BS_OWNERDRAW) {
            SetWindowTheme(h, dark ? L"DarkMode_Explorer" : light, nullptr);
        }
    } else if (class_is(h, L"Edit")) {
        SetWindowTheme(h, dark ? L"DarkMode_CFD" : light, nullptr);
    } else if (class_is(h, L"ComboBox")) {
        SetWindowTheme(h, dark ? L"DarkMode_CFD" : light, nullptr);
        // Its drop-down list is a window of the desktop, not of the dialog:
        // found through the combo box (its colours come with
        // WM_CTLCOLORLISTBOX to the dialog; its scroll bar needs the theme).
        COMBOBOXINFO ci;
        ZeroMemory(&ci, sizeof ci);
        ci.cbSize = sizeof ci;
        if (GetComboBoxInfo(h, &ci) && ci.hwndList) SetWindowTheme(ci.hwndList, dark ? L"DarkMode_Explorer" : light, nullptr);
    } else if (class_is(h, L"ListBox")) {
        SetWindowTheme(h, dark ? L"DarkMode_Explorer" : light, nullptr);
        if (has_border(h)) SetWindowSubclass(h, dark_list_proc, kSubclassId, 0);
    } else if (class_is(h, WC_LISTVIEWW)) {
        SetWindowTheme(h, dark ? L"DarkMode_Explorer" : light, nullptr);
        SetWindowSubclass(h, dark_list_proc, kSubclassId, 0);
        const COLORREF back = dark ? kDarkField : GetSysColor(COLOR_WINDOW);
        ListView_SetBkColor(h, back);
        ListView_SetTextBkColor(h, back);
        ListView_SetTextColor(h, dark ? kDarkText : GetSysColor(COLOR_WINDOWTEXT));
        if (HWND header = ListView_GetHeader(h)) SetWindowTheme(header, dark ? L"DarkMode_ItemsView" : light, nullptr);
    } else if (class_is(h, WC_TABCONTROLW)) {
        SetWindowSubclass(h, dark_control_proc, kSubclassId, 0);
    } else if (class_is(h, L"#32770")) {
        // A page on a tab: the tab texture is light.
        EnableThemeDialogTexture(h, dark ? ETDT_DISABLE : ETDT_ENABLETAB);
    }
    SetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    InvalidateRect(h, nullptr, TRUE);
}

BOOL CALLBACK style_child(HWND h, LPARAM dark) {
    style_control(h, dark != 0);
    return TRUE;
}

void apply_dialog(HWND dlg, bool dark) {
    if (dark) SetPropW(dlg, kDarkProp, reinterpret_cast<HANDLE>(1));
    else RemovePropW(dlg, kDarkProp);
    if (GetAncestor(dlg, GA_ROOT) == dlg) dark_title_bar(dlg, dark);
    EnumChildWindows(dlg, style_child, dark ? 1 : 0);   // all descendants, pages included
    RedrawWindow(dlg, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
}

} // namespace

bool dialog_is_dark(HWND dlg) { return GetPropW(top_dialog(dlg), kDarkProp) != nullptr; }

bool dark_dialog_before(HWND dlg, UINT msg, WPARAM wp, LPARAM lp, INT_PTR& result) {
    switch (msg) {
    case WM_NOTIFY: {
        NMHDR* n = reinterpret_cast<NMHDR*>(lp);
        if (!n || n->code != NM_CUSTOMDRAW || !dialog_is_dark(dlg) || !class_is(n->hwndFrom, L"Button")) return false;
        const UINT type = button_type(n->hwndFrom);
        if (type != BS_PUSHBUTTON && type != BS_DEFPUSHBUTTON) return false;
        if (!paint_disabled_button(*reinterpret_cast<NMCUSTOMDRAW*>(lp))) return false;
        SetWindowLongPtrW(dlg, DWLP_MSGRESULT, CDRF_SKIPDEFAULT);
        result = TRUE;
        return true;
    }
    case WM_CTLCOLORDLG:
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
        if (!dialog_is_dark(dlg)) return false;
        HDC dc = reinterpret_cast<HDC>(wp);
        const bool field = msg == WM_CTLCOLOREDIT || msg == WM_CTLCOLORLISTBOX;
        SetTextColor(dc, kDarkText);
        SetBkColor(dc, field ? kDarkField : kDarkBar);
        result = reinterpret_cast<INT_PTR>(field ? field_brush() : bar_brush());
        return true;
    }
    default: return false;
    }
}

void dark_dialog_after(HWND dlg, UINT msg, WPARAM, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG:
        // A page inside a dialog follows that dialog (its flag is the
        // outer dialog's); an outer dialog decides.
        if (GetAncestor(dlg, GA_ROOT) == dlg) {
            apply_dialog(dlg, dark_now());
        } else {
            const bool dark = dialog_is_dark(dlg);
            EnumChildWindows(dlg, style_child, dark ? 1 : 0);
            style_control(dlg, dark);
        }
        break;
    case WM_SETTINGCHANGE:
        if (GetAncestor(dlg, GA_ROOT) != dlg) break;
        if (lp && lstrcmpW(reinterpret_cast<LPCWSTR>(lp), L"ImmersiveColorSet") == 0 && dark_now() != dialog_is_dark(dlg))
            apply_dialog(dlg, !dialog_is_dark(dlg));
        break;
    case WM_THEMECHANGED:
    case WM_SYSCOLORCHANGE:
        if (GetAncestor(dlg, GA_ROOT) == dlg && dark_now() != dialog_is_dark(dlg)) apply_dialog(dlg, dark_now());
        break;
    default: break;
    }
}

} // namespace win32
} // namespace em34xx
