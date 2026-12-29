// SPDX-License-Identifier: GPL-3.0-or-later
// Dark mode for em34xxw: whether Windows runs apps dark, the colours used
// then, and the dark drawing of the title bar, the menus and the dialog
// boxes. Windows documents a dark title bar only; the rest uses what its
// own programs use (themes named DarkMode_*, uxtheme exports with only an
// ordinal), looked up at run time on the Windows 10 builds that have them,
// so nothing changes on Windows 7 or 8 or with the app mode light.
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace em34xx {
namespace win32 {

// The colours while dark.
constexpr COLORREF kDarkBar = RGB(32, 32, 32);         // bars, dialog background
constexpr COLORREF kDarkField = RGB(45, 45, 45);       // edit, list, combo fields; tabs not selected
constexpr COLORREF kDarkHot = RGB(60, 60, 60);
constexpr COLORREF kDarkPressed = RGB(80, 80, 80);
constexpr COLORREF kDarkHighlight = RGB(0, 95, 184);   // a selected item in a field
constexpr COLORREF kDarkText = RGB(240, 240, 240);
constexpr COLORREF kDarkTextDisabled = RGB(130, 130, 130);
constexpr COLORREF kDarkDivider = RGB(72, 72, 72);
constexpr COLORREF kDarkGrip = RGB(120, 120, 120);

void fill(HDC dc, const RECT& r, COLORREF c);

// Whether this Windows is build `build` of Windows 10 or later.
bool windows10_build_at_least(DWORD build);
// Whether em34xxw follows the app mode on this Windows: Windows 10 1903
// and later, where the pop-up menus can be made dark as well.
bool dark_mode_supported();
// Whether Windows runs apps dark (Settings > Personalization > Colors);
// never in high contrast.
bool dark_mode_enabled();
// Both: what em34xxw follows.
inline bool dark_now() { return dark_mode_supported() && dark_mode_enabled(); }
// Whether high contrast is on with a dark face colour (COLOR_BTNFACE, the
// toolbar's and status bar's background): Aquatic, Dusk and Night sky, not
// Desert. Any Windows; the glyphs drawn for dark bars then apply.
bool high_contrast_dark();

// The title bar dark or light (DWMWA_USE_IMMERSIVE_DARK_MODE: 20 from
// Windows 10 20H1, 19 on 1903 to 1909).
void dark_title_bar(HWND h, bool dark);
// The pop-up menus of the process dark or light (Windows 10 1903 and later).
void dark_menus(bool dark);

// --- dialog boxes ------------------------------------------------------------
// guarded_dialog (win32_util.hpp) passes every dialog message here first:
// at WM_INITDIALOG (after the dialog's own handling, so its controls are
// filled) the dialog and its controls are made dark or light, again when
// the app mode changes while it is open, and the WM_CTLCOLOR* messages are
// answered while dark. Returns true, with `result`, for a message answered
// here; the dialog's own procedure is then not called.
bool dark_dialog_before(HWND dlg, UINT msg, WPARAM wp, LPARAM lp, INT_PTR& result);
void dark_dialog_after(HWND dlg, UINT msg, WPARAM wp, LPARAM lp);
// Whether a dialog (or a dialog inside one) is drawn dark now: for owner
// drawing in it.
bool dialog_is_dark(HWND dlg);

} // namespace win32
} // namespace em34xx
