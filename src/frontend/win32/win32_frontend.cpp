// SPDX-License-Identifier: GPL-3.0-or-later
#include "frontend/win32/win32_frontend.hpp"

#include "app/application.hpp"
#include "app/host_link.hpp"
#include "config/profile.hpp"
#include "frontend/win32/resource.h"
#include "frontend/win32/win32_dark.hpp"
#include "frontend/win32/win32_dialogs.hpp"
#include "frontend/win32/win32_output_tray.hpp"
#include "frontend/win32/win32_util.hpp"
#include "machine/clipboard_paste.hpp"
#include "frontend/screen_copy.hpp"
#include <cstring>
#include "input/host_keymap.hpp"
#include "machine/emulator.hpp"
#include "models/model.hpp"
#include "present/display_profile.hpp"
#include "tray/output_tray.hpp"
#include "tray/tray_view.hpp"
#include "util/log.hpp"
#include "util/strings.hpp"

#include <commctrl.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <vssym32.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <initializer_list>
#include <iterator>
#include <mutex>
#include <optional>
#include <set>

namespace em34xx {

namespace {

using namespace win32;
using steady = std::chrono::steady_clock;

constexpr UINT WM_APP_DISPLAY = WM_APP + 10;   // a new picture may be ready
constexpr UINT WM_APP_TITLE = WM_APP + 11;     // set_title / set_status
constexpr UINT WM_APP_QUIT = WM_APP + 12;      // request_quit
constexpr UINT WM_APP_TRUST = WM_APP + 13;     // a TLS trust decision is wanted
constexpr UINT WM_APP_HOLD = WM_APP + 14;      // close one station's session (wParam)
constexpr UINT WM_APP_STARTUP = WM_APP + 15;   // the window is up: offer the profiles
#ifndef WM_DPICHANGED
constexpr UINT WM_DPICHANGED = 0x02E0;
#endif

constexpr UINT_PTR kTimerRaster = 1;
constexpr UINT_PTR kTimerStatus = 2;
constexpr UINT_PTR kTimerPaste = 3;
constexpr auto kMinRasterInterval = std::chrono::milliseconds(15);

const wchar_t kWindowClass[] = L"em34xxw.Terminal";

// --- TLS trust requests: I/O threads wait, the UI thread answers ------------

class TrustQueue {
public:
    struct Pending {
        telnet::TlsTrustRequest req;
        bool done = false;
        telnet::TlsTrustDecision decision = telnet::TlsTrustDecision::Reject;
    };

    void attach(HWND hwnd) {
        std::lock_guard<std::mutex> g(mu_);
        hwnd_ = hwnd;
    }

    // On a session's I/O thread.
    telnet::TlsTrustDecision ask(const telnet::TlsTrustRequest& req) {
        std::unique_lock<std::mutex> lock(mu_);
        if (closed_ || draining_ || !hwnd_) return telnet::TlsTrustDecision::Reject;
        auto p = std::make_shared<Pending>();
        p->req = req;
        queue_.push_back(p);
        PostMessageW(hwnd_, WM_APP_TRUST, 0, 0);
        // The server may drop an idle handshake; ten minutes is plenty.
        cv_.wait_for(lock, std::chrono::minutes(10), [&] { return p->done || closed_; });
        if (!p->done) {
            queue_.erase(std::remove(queue_.begin(), queue_.end(), p), queue_.end());
            return telnet::TlsTrustDecision::Reject;
        }
        return p->decision;
    }

    bool empty() {
        std::lock_guard<std::mutex> g(mu_);
        return queue_.empty();
    }

    std::shared_ptr<Pending> take() {
        std::lock_guard<std::mutex> g(mu_);
        if (queue_.empty()) return nullptr;
        auto p = queue_.front();
        queue_.pop_front();
        return p;
    }

    void answer(const std::shared_ptr<Pending>& p, telnet::TlsTrustDecision d) {
        std::lock_guard<std::mutex> g(mu_);
        p->decision = d;
        p->done = true;
        cv_.notify_all();
    }

    // While sessions are torn down (TrustDrain): the UI thread joins their
    // threads, so everything still waiting is rejected and ask() rejects at
    // once; a session that reaches its certificate check meanwhile must not
    // wait for a prompt the UI thread cannot show. Nests.
    void begin_drain() {
        std::lock_guard<std::mutex> g(mu_);
        ++draining_;
        for (auto& p : queue_) p->done = true;
        queue_.clear();
        cv_.notify_all();
    }
    void end_drain() {
        std::lock_guard<std::mutex> g(mu_);
        if (draining_ > 0) --draining_;
    }

    void close() {
        std::lock_guard<std::mutex> g(mu_);
        closed_ = true;
        hwnd_ = nullptr;
        for (auto& p : queue_) p->done = true;
        queue_.clear();
        cv_.notify_all();
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::shared_ptr<Pending>> queue_;
    HWND hwnd_ = nullptr;
    bool closed_ = false;
    int draining_ = 0;
};

// Around a teardown of sessions (disconnect, machine rebuild).
class TrustDrain {
public:
    explicit TrustDrain(TrustQueue& q) : q_(q) { q_.begin_drain(); }
    ~TrustDrain() { q_.end_drain(); }
    TrustDrain(const TrustDrain&) = delete;
    TrustDrain& operator=(const TrustDrain&) = delete;

private:
    TrustQueue& q_;
};

// The profile the window is connected with (or last was).
struct CurrentProfile {
    bool active = false;
    Profile p;
    std::string name;      // file stem; "" when untitled
    std::string path;
    bool untitled = false;
    bool modified = false;
    bool accepted_once = false;   // a certificate was accepted for this connection only
    // Per session: it runs on a certificate that is not valid (expired, not
    // yet valid, revoked), let through by the user for that connection.
    bool overridden[Profile::kMaxSessions] = {};
};

// Toolbar glyphs in the IDB_TOOLBAR* strips (tools/gen_win32_assets.py).
enum ToolImage {
    kImgProfiles = 0,
    kImgNew = 1,
    kImgSave = 2,
    kImgDisconnect = 3,
    kImgSettings = 4,
    kImgKeymap = 5,
    kImgReconnect = 6,
    kImgReboot = 7,
    kToolImages = 8,
};
// Toolbar: glyph, command, string.
struct ToolButton {
    int image;   // -1: separator; -2: text only
    int command;
    UINT text;
};
const ToolButton kToolbar[] = {
    {kImgNew, ID_FILE_NEW, IDS_TB_CONNECT},
    {kImgProfiles, ID_FILE_PROFILES, IDS_TB_PROFILES},
    {kImgSave, ID_FILE_SAVE, IDS_TB_SAVE},
    {-1, 0, 0},
    {kImgDisconnect, ID_FILE_DISCONNECT, IDS_TB_DISCONNECT},   // a toggle: Reconnect when off line
    {kImgReboot, ID_TERM_POWER_CYCLE, IDS_TB_REBOOT},
    {-1, 0, 0},
    {kImgSettings, ID_EDIT_SETTINGS, IDS_TB_SETTINGS},
    {kImgKeymap, ID_EDIT_KEYMAP, IDS_TB_KEYMAP},
    {-1, 0, 0},
    {-2, ID_TERM_ATTN, IDS_TB_ATTN},
    {-2, ID_TERM_SYSRQ, IDS_TB_SYSRQ},
    {-2, ID_TERM_RESET, IDS_TB_RESET},
    {-2, ID_TERM_SETUP, IDS_TB_SETUP},
};

// Status bar glyphs in the IDB_STATUS* strips: an orb per session and its
// TLS lock.
enum StatusImage {
    kOrbGreen = 0,     // connected
    kOrbGrey = 1,      // not configured
    kOrbRed = 2,       // disconnected or failed
    kOrbOrange = 3,    // connecting (or waiting on the certificate prompt)
    kLockClosed = 4,   // TLS
    kLockOpen = 5,     // plain telnet
    kLockClosedDim = 6,   // TLS without certificate verification
    kLockOpenDim = 7,
    kStatusImages = 8,
};

struct SessionIndicator {
    int orb = kOrbGrey;
    int lock = kLockOpenDim;
    std::string tip;
    bool operator==(const SessionIndicator& o) const { return orb == o.orb && lock == o.lock && tip == o.tip; }
    bool operator!=(const SessionIndicator& o) const { return !(*this == o); }
};

class Win32Frontend : public Frontend {
public:
    explicit Win32Frontend(Win32Launch& launch) : launch_(launch), trust_(std::make_shared<TrustQueue>()) {}

    const char* name() const override { return "win32"; }
    bool run(Application& app, const FrontendOptions& opts, std::string& error) override;
    void request_quit() override {
        quit_.store(true);
        HWND h = hwnd_.load();
        if (h) PostMessageW(h, WM_APP_QUIT, 0, 0);
    }
    void set_title(const std::string& title) override {
        {
            std::lock_guard<std::mutex> g(text_mu_);
            title_ = title;
        }
        HWND h = hwnd_.load();
        if (h) PostMessageW(h, WM_APP_TITLE, 0, 0);
    }
    void set_status(const std::string& status) override {
        {
            std::lock_guard<std::mutex> g(text_mu_);
            status_note_ = status;
        }
        HWND h = hwnd_.load();
        if (h) PostMessageW(h, WM_APP_TITLE, 0, 0);
    }

private:
    static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handle(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    bool create_window(std::string& error);
    void create_bars();
    void build_toolbar_images();
    // Follow Windows' app colour (light or dark): the title bar, the bars and
    // their glyphs. At start (`always`), then only when it has changed.
    void apply_theme(bool always);
    // The status bar while dark: painted here, whole (status_proc).
    void paint_status_dark();
    static LRESULT CALLBACK status_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref);
    void layout();
    RECT display_rect() const;
    void size_for_zoom(bool keep_position);
    void restore_placement();
    void save_placement();

    void schedule_render();
    void render_now();
    void paint();

    void key(UINT msg, WPARAM wp, LPARAM lp);
    void release_keys();
    // The mouse selects text, unless the profile plugs a mouse into the
    // terminal (Profile::pointing_device; docs/frontend-win32.md, "Mouse").
    // Then the host's mouse is that mouse, Shift+drag selects text and
    // Shift+right click opens the menu. The terminal's pointer follows the host's while that is over the picture
    // (PointerSink::pointer_at; the mouse still sends relative movement),
    // and is parked when the host's leaves it. A press outside the picture
    // is not passed on; a release always is. Double clicks arrive as two
    // presses (no CS_DBLCLKS): the terminal times its own.
    void mouse_move(LPARAM lp);
    void mouse_button(unsigned bit, bool down, LPARAM lp);
    void mouse_left();
    bool raster_point(int x, int y, double& fx, double& fy) const;
    bool terminal_mouse();
    void paste_clipboard(PasteMode mode = PasteMode::Auto);
    void copy_screen(bool entire);
    // The picture as drawn (status row and cursor included, no selection) as a bitmap.
    void copy_image();
    void select_all_text();
    ScreenArea selection_area() const;
    void clear_selection();
    void cancel_paste();
    void paste_next();
    void terminal_key(const char* function);

    void command(int id);
    void update_title();
    void update_status();
    // Point the printer's output tray at the open profile's (or the unsaved
    // session's) tray (docs/output-tray.md).
    void follow_tray();
    void update_ui_state();
    void draw_status_icons(HDC dc);
    RECT session_icon_rect(unsigned session) const;
    // How many sessions the status bar shows: the profile's terminal's (or
    // the running terminal's when no profile is open).
    unsigned session_count() const;
    SessionIndicator session_indicator(unsigned session, const std::vector<TwinaxSessionStatus>& all) const;
    std::string tls_state_text(unsigned i, const TwinaxSessionStatus* s) const;

    // Apply the profile's terminal settings (display subtype, scan lines).
    // `rebuilt`: the change was visible to the firmware or the host, so the
    // machine was rebuilt and is powering on (its sessions closed).
    bool apply_terminal_settings(const Profile& p, bool& rebuilt);
    // The model a profile names, when it can run now: a model of this
    // build with its ROM images (the user is told which are missing and may
    // import them). Null, after a message, otherwise.
    const Model* profile_model(const Profile& p, const std::string& what);
    enum class ModelSwitch { Same, Switched, Failed };
    // Restart the emulator as the profile's model when it is another one.
    ModelSwitch switch_model(const Profile& p);
    // The running terminal's pointing device as a profile names it ("" = none).
    std::string pointing_device();
    // Apply the profile's terminal settings, then connect: after a power
    // cycle (as switching the terminal on) or, with power_cycle false, by
    // plugging the controller in with the terminal running.
    void connect_profile(const Profile& p, bool power_cycle = true);
    bool connected() const;
    void new_connection();
    void edit_connection();
    // `confirm_foreign`: the path came from outside (the command line, a
    // file association): ask before connecting when the file is not in the
    // user's profiles folder.
    void open_profile_file(const std::string& path, bool confirm_foreign = false);
    bool save_current(bool save_as);
    bool confirm_discard();
    void edit_keymap();
    void edit_settings();
    void handle_trust_requests();
    void disconnect();
    void toggle_connection();
    void reboot();
    std::string profile_display_name() const;

    Win32Launch& launch_;
    AppSettings& settings() { return launch_.settings; }
    const UserDirs& dirs() const { return *launch_.dirs; }

    Application* app_ = nullptr;
    Emulator* emu_ = nullptr;
    std::string model_name_;
    std::atomic<HWND> hwnd_{nullptr};
    HWND toolbar_ = nullptr;
    HWND status_ = nullptr;
    HWND tips_ = nullptr;            // the status bar's session tooltips
    HACCEL accel_ = nullptr;
    HIMAGELIST images_ = nullptr;
    HIMAGELIST status_images_ = nullptr;
    int status_icon_ = 16;           // status glyph size (px)
    HFONT font_ = nullptr;
    bool dark_ = false;              // Windows runs apps dark: dark bars and glyph strips
    bool light_glyphs_ = false;      // the glyph strips drawn for dark bars: dark_, or a dark high contrast
    UINT dpi_ = 96;

    Framebuffer fb_;
    ScreenSelection selection_;
    CrtRenderer crt_;
    // Screen burn-in: the one tube of the application (present/burn_in.hpp).
    TubeWear tube_;
    steady::time_point tube_exposed_ = steady::now();
    steady::time_point tube_saved_ = steady::now();
    void burn_tick();
    void set_burn_speed(BurnSpeed speed);
    void replace_tube();
    void save_tube_file();
    CrtParams crt_params_;
    std::vector<uint32_t> image_;
    int img_w_ = 0, img_h_ = 0;
    RECT img_rect_{};     // where the image is in the client area
    unsigned mouse_buttons_ = 0;     // 1 left, 2 right, 4 middle, as sent
    bool over_picture_ = false;      // the host's pointer, as last seen
    bool tracking_leave_ = false;    // TrackMouseEvent(TME_LEAVE) armed
    int base_w_ = 640, base_h_ = 480;   // presented frame size (aspect-corrected)
    bool dirty_ = true;
    bool raster_timer_ = false;
    steady::time_point last_raster_{};
    std::atomic<bool> display_pending_{false};
    std::atomic<bool> quit_{false};

    std::set<uint32_t> held_;   // HID usages held, sent to the terminal
    bool paste_active_ = false;

    std::mutex text_mu_;
    std::string title_, status_note_;

    std::shared_ptr<TrustQueue> trust_;
    bool showing_trust_ = false;
    unsigned trust_station_ = 0;     // the session the open prompt is for
    bool trust_invalid_ = false;     // the open prompt is the invalid-certificate one
    CurrentProfile cur_;
    std::string last_status_text_;
    std::string tray_note_;          // "3 new printouts" in the status bar, or ""
    SessionIndicator indicators_[Profile::kMaxSessions];
    unsigned shown_sessions_ = 0;    // orbs laid out in the status bar
    bool toolbar_connected_ = true;  // the Disconnect/Reconnect toggle as shown
};

// ---------------------------------------------------------------------------
// Window

LRESULT CALLBACK Win32Frontend::wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    Win32Frontend* self = reinterpret_cast<Win32Frontend*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const CREATESTRUCTW* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        self = static_cast<Win32Frontend*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        // Per-monitor v1 (Windows 8.1 / early 10): scale the non-client area.
        using Fn = BOOL(WINAPI*)(HWND);
        if (auto fn = reinterpret_cast<Fn>(reinterpret_cast<void*>(
                GetProcAddress(GetModuleHandleW(L"user32.dll"), "EnableNonClientDpiScaling"))))
            fn(hwnd);
    }
    if (!self) return DefWindowProcW(hwnd, msg, wp, lp);
    return guarded(hwnd, LRESULT(0), [&] { return self->handle(hwnd, msg, wp, lp); });
}

bool Win32Frontend::create_window(std::string& error) {
    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = launch_.instance;
    wc.hIcon = LoadIconW(launch_.instance, MAKEINTRESOURCEW(IDI_APP));
    wc.hIconSm = static_cast<HICON>(LoadImageW(launch_.instance, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;   // the picture area is painted, black borders included
    wc.lpszMenuName = MAKEINTRESOURCEW(IDR_MAINMENU);
    wc.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        error = "cannot register the window class";
        return false;
    }
    HWND h = CreateWindowExW(0, kWindowClass, load_string(IDS_APP_TITLE).c_str(),
                             WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT, 800, 600, nullptr,
                             nullptr, launch_.instance, this);
    if (!h) {
        error = format("cannot create the main window (error %lu)", static_cast<unsigned long>(GetLastError()));
        return false;
    }
    hwnd_.store(h);
    dpi_ = window_dpi(h);
    accel_ = LoadAcceleratorsW(launch_.instance, MAKEINTRESOURCEW(IDR_ACCEL));
    create_bars();
    return true;
}

namespace {
HIMAGELIST load_strip(HINSTANCE inst, int id, int size, int count) {
    HBITMAP bmp =
        static_cast<HBITMAP>(LoadImageW(inst, MAKEINTRESOURCEW(id), IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION));
    HIMAGELIST il = ImageList_Create(size, size, ILC_COLOR32, count, 0);
    if (bmp && il) ImageList_Add(il, bmp, nullptr);
    if (bmp) DeleteObject(bmp);
    return il;
}

// The menu bar while dark. Windows draws it light whatever the app mode; a
// window may draw it itself through two undocumented messages that
// DefWindowProc sends before it draws: WM_UAHDRAWMENU (the bar's
// background) and WM_UAHDRAWMENUITEM (one item). Their layouts below are
// those Win32 programs that draw a dark menu bar use.
constexpr UINT WM_UAHDRAWMENU = 0x0091;
constexpr UINT WM_UAHDRAWMENUITEM = 0x0092;

struct UahMenu {
    HMENU hmenu;
    HDC hdc;
    DWORD flags;
};

struct UahMenuItem {
    int position;
    DWORD metrics[8];        // UAHMENUITEMMETRICS: the bar's or a pop-up's sizes
    DWORD popup_metrics[5];  // UAHMENUPOPUPMETRICS
};

struct UahDrawMenuItem {
    DRAWITEMSTRUCT dis;
    UahMenu um;
    UahMenuItem umi;
};

// The menu bar's rectangle in window coordinates.
bool menu_bar_rect(HWND h, RECT& bar) {
    MENUBARINFO mbi;
    ZeroMemory(&mbi, sizeof mbi);
    mbi.cbSize = sizeof mbi;
    if (!GetMenuBarInfo(h, OBJID_MENU, 0, &mbi)) return false;
    RECT w;
    GetWindowRect(h, &w);
    bar = mbi.rcBar;
    OffsetRect(&bar, -w.left, -w.top);
    return true;
}

void paint_dark_menu_bar(HWND h, const UahMenu& um) {
    RECT bar;
    if (menu_bar_rect(h, bar)) fill(um.hdc, bar, kDarkBar);
}

void paint_dark_menu_item(HWND h, const UahDrawMenuItem& item) {
    wchar_t text[256] = {};
    MENUITEMINFOW mii;
    ZeroMemory(&mii, sizeof mii);
    mii.cbSize = sizeof mii;
    mii.fMask = MIIM_STRING;
    mii.dwTypeData = text;
    mii.cch = UINT(std::size(text) - 1);
    GetMenuItemInfoW(item.um.hmenu, UINT(item.umi.position), TRUE, &mii);

    const UINT state = item.dis.itemState;
    const bool disabled = (state & (ODS_INACTIVE | ODS_GRAYED | ODS_DISABLED)) != 0;
    COLORREF back = kDarkBar;
    if (state & ODS_SELECTED) back = kDarkPressed;
    else if (state & ODS_HOTLIGHT) back = kDarkHot;
    fill(item.um.hdc, item.dis.rcItem, back);

    DWORD flags = DT_CENTER | DT_SINGLELINE | DT_VCENTER;
    if (state & ODS_NOACCEL) flags |= DT_HIDEPREFIX;
    RECT r = item.dis.rcItem;
    // Drawn with the theme's menu font, as the light bar is.
    if (HTHEME theme = OpenThemeData(h, L"Menu")) {
        DTTOPTS opts;
        ZeroMemory(&opts, sizeof opts);
        opts.dwSize = sizeof opts;
        opts.dwFlags = DTT_TEXTCOLOR;
        opts.crText = disabled ? kDarkTextDisabled : kDarkText;
        DrawThemeTextEx(theme, item.um.hdc, MENU_BARITEM, MBI_NORMAL, text, -1, flags, &r, &opts);
        CloseThemeData(theme);
    } else {
        const int mode = SetBkMode(item.um.hdc, TRANSPARENT);
        const COLORREF old = SetTextColor(item.um.hdc, disabled ? kDarkTextDisabled : kDarkText);
        DrawTextW(item.um.hdc, text, -1, &r, flags);
        SetTextColor(item.um.hdc, old);
        SetBkMode(item.um.hdc, mode);
    }
}

// Under the bar Windows draws a light line, in the frame, outside both the
// bar and the client area: painted over after the frame is drawn.
void paint_dark_menu_line(HWND h) {
    RECT c, w;
    GetClientRect(h, &c);
    MapWindowPoints(h, nullptr, reinterpret_cast<POINT*>(&c), 2);
    GetWindowRect(h, &w);
    OffsetRect(&c, -w.left, -w.top);
    RECT line = c;
    line.bottom = c.top;
    line.top = c.top - 1;
    if (HDC dc = GetWindowDC(h)) {
        fill(dc, line, kDarkBar);
        ReleaseDC(h, dc);
    }
}
} // namespace

void Win32Frontend::build_toolbar_images() {
    const int size = dpi_ >= 168 ? 32 : dpi_ >= 120 ? 24 : 16;
    HIMAGELIST il = load_strip(launch_.instance,
                               size == 32   ? (light_glyphs_ ? IDB_TOOLBAR32_DARK : IDB_TOOLBAR32)
                               : size == 24 ? (light_glyphs_ ? IDB_TOOLBAR24_DARK : IDB_TOOLBAR24)
                                            : (light_glyphs_ ? IDB_TOOLBAR16_DARK : IDB_TOOLBAR16),
                               size, kToolImages);
    SendMessageW(toolbar_, TB_SETIMAGELIST, 0, reinterpret_cast<LPARAM>(il));
    if (images_) ImageList_Destroy(images_);
    images_ = il;
    // The status glyphs follow the text height: 16 px up to 144 dpi.
    status_icon_ = dpi_ >= 192 ? 32 : dpi_ >= 144 ? 24 : 16;
    HIMAGELIST sl = load_strip(launch_.instance,
                               status_icon_ == 32   ? (light_glyphs_ ? IDB_STATUS32_DARK : IDB_STATUS32)
                               : status_icon_ == 24 ? (light_glyphs_ ? IDB_STATUS24_DARK : IDB_STATUS24)
                                                    : (light_glyphs_ ? IDB_STATUS16_DARK : IDB_STATUS16),
                               status_icon_, kStatusImages);
    if (status_images_) ImageList_Destroy(status_images_);
    status_images_ = sl;
    HFONT f = create_ui_font(dpi_);
    SendMessageW(toolbar_, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
    SendMessageW(status_, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
    if (font_) DeleteObject(font_);
    font_ = f;
    SendMessageW(toolbar_, TB_AUTOSIZE, 0, 0);
}

void Win32Frontend::create_bars() {
    HWND h = hwnd_.load();
    toolbar_ = CreateWindowExW(0, TOOLBARCLASSNAMEW, nullptr,
                               WS_CHILD | WS_VISIBLE | TBSTYLE_FLAT | TBSTYLE_TOOLTIPS | TBSTYLE_LIST | CCS_TOP, 0, 0,
                               0, 0, h, nullptr, launch_.instance, nullptr);
    SendMessageW(toolbar_, TB_BUTTONSTRUCTSIZE, sizeof(TBBUTTON), 0);
    SendMessageW(toolbar_, TB_SETEXTENDEDSTYLE, 0, TBSTYLE_EX_DOUBLEBUFFER);
    status_ = CreateWindowExW(0, STATUSCLASSNAMEW, nullptr, WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP, 0, 0, 0, 0, h,
                              nullptr, launch_.instance, nullptr);
    SetWindowSubclass(status_, &Win32Frontend::status_proc, 1, reinterpret_cast<DWORD_PTR>(this));
    // One tooltip per session indicator (state, host, TLS).
    tips_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                            CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, h, nullptr, launch_.instance,
                            nullptr);
    for (unsigned i = 0; i < Profile::kMaxSessions; ++i) {
        TOOLINFOW ti;
        ZeroMemory(&ti, sizeof ti);
        ti.cbSize = sizeof ti;
        ti.uFlags = TTF_SUBCLASS;
        ti.hwnd = status_;
        ti.uId = i;
        ti.lpszText = const_cast<wchar_t*>(L"");
        SendMessageW(tips_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
    }
    {
        TOOLINFOW ti;
        ZeroMemory(&ti, sizeof ti);
        ti.cbSize = sizeof ti;
        ti.uFlags = TTF_SUBCLASS;
        ti.hwnd = status_;
        ti.uId = Profile::kMaxSessions;   // the output tray's note
        ti.lpszText = const_cast<wchar_t*>(L"Open the output tray");
        SendMessageW(tips_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
    }
    SendMessageW(tips_, TTM_SETMAXTIPWIDTH, 0, 600);
    build_toolbar_images();
    static std::vector<std::wstring> texts;   // TB_ADDBUTTONS copies the strings
    texts.clear();
    for (const ToolButton& b : kToolbar) texts.push_back(b.text ? load_string(b.text) : std::wstring());
    std::vector<TBBUTTON> buttons;
    for (size_t i = 0; i < sizeof kToolbar / sizeof kToolbar[0]; ++i) {
        const ToolButton& b = kToolbar[i];
        TBBUTTON t;
        ZeroMemory(&t, sizeof t);
        if (b.image == -1) {
            t.fsStyle = BTNS_SEP;
        } else {
            t.iBitmap = b.image >= 0 ? b.image : I_IMAGENONE;
            t.idCommand = b.command;
            t.fsState = TBSTATE_ENABLED;
            t.fsStyle = BTNS_BUTTON | BTNS_AUTOSIZE;
            // Attn, SysRq, Reset and Setup show their names; the others are
            // pictures with tooltips (TTN_GETDISPINFO).
            t.iString = b.image == -2 ? reinterpret_cast<INT_PTR>(texts[i].c_str()) : INT_PTR(-1);
        }
        buttons.push_back(t);
    }
    SendMessageW(toolbar_, TB_ADDBUTTONS, WPARAM(buttons.size()), reinterpret_cast<LPARAM>(buttons.data()));
    SendMessageW(toolbar_, TB_AUTOSIZE, 0, 0);
    apply_theme(true);
}

void Win32Frontend::apply_theme(bool always) {
    const bool dark = dark_mode_supported() && dark_mode_enabled();
    // Changing the theme of the title bar and the status bar may itself
    // bring theme messages: nothing to do unless the choice has changed.
    const bool light_glyphs = dark || high_contrast_dark();
    if (!always && dark == dark_ && light_glyphs == light_glyphs_) return;
    const bool changed = dark != dark_;
    dark_ = dark;
    light_glyphs_ = light_glyphs;
    HWND h = hwnd_.load();
    dark_title_bar(h, dark_);
    dark_menus(dark_);
    if (changed) DrawMenuBar(h);
    // A shown window's caption is drawn again only with its frame.
    if (changed && IsWindowVisible(h))
        SetWindowPos(h, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    // The toolbar's etched top line is drawn light: none while dark.
    const LONG_PTR style = GetWindowLongPtrW(toolbar_, GWL_STYLE);
    SetWindowLongPtrW(toolbar_, GWL_STYLE, dark_ ? style | CCS_NODIVIDER : style & ~LONG_PTR(CCS_NODIVIDER));
    SetWindowPos(toolbar_, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    // Tooltips (the toolbar's and the status bar's): Windows' own dark
    // tooltips are the DarkMode_Explorer theme; nullptr, the class's default.
    for (HWND tip : {reinterpret_cast<HWND>(SendMessageW(toolbar_, TB_GETTOOLTIPS, 0, 0)), tips_})
        if (tip) SetWindowTheme(tip, dark_ ? L"DarkMode_Explorer" : nullptr, nullptr);
    // The toolbar is custom-drawn (WM_NOTIFY) and the status bar painted
    // whole (status_proc) while dark; both stay themed controls.
    build_toolbar_images();
    layout();
    RedrawWindow(h, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
}

// The status bar while dark. The control, themed or not, has no dark
// drawing of its own (a themed one ignores SB_SETBKCOLOR; an unthemed one
// draws its size grip on a light square), so its whole client area is
// painted here from what the control holds: the parts' rectangles and the
// texts sent to it. The control keeps its texts and its size grip's hit
// test.
void Win32Frontend::paint_status_dark() {
    PAINTSTRUCT ps;
    HDC wdc = BeginPaint(status_, &ps);
    RECT c;
    GetClientRect(status_, &c);
    HDC dc = wdc ? CreateCompatibleDC(wdc) : nullptr;
    HBITMAP bmp = dc && c.right > 0 && c.bottom > 0 ? CreateCompatibleBitmap(wdc, c.right, c.bottom) : nullptr;
    if (bmp) {
        const HGDIOBJ old_bmp = SelectObject(dc, bmp);
        fill(dc, c, kDarkBar);
        RECT part[3] = {};
        for (int i = 0; i < 3; ++i) SendMessageW(status_, SB_GETRECT, WPARAM(i), reinterpret_cast<LPARAM>(&part[i]));
        const HGDIOBJ old_font =
            SelectObject(dc, font_ ? static_cast<HGDIOBJ>(font_) : GetStockObject(DEFAULT_GUI_FONT));
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, kDarkText);
        for (int i = 0; i < 2; ++i) {
            // The control's own text for the part.
            std::wstring text(LOWORD(SendMessageW(status_, SB_GETTEXTLENGTHW, WPARAM(i), 0)), L'\0');
            if (!text.empty()) {
                std::vector<wchar_t> buf(text.size() + 1);
                SendMessageW(status_, SB_GETTEXTW, WPARAM(i), reinterpret_cast<LPARAM>(buf.data()));
                text.assign(buf.data());
            }
            RECT r = part[i];
            r.left += scale_px(4, dpi_);
            r.right -= scale_px(4, dpi_);
            if (text.empty() || r.right <= r.left) continue;
            DrawTextW(dc, text.c_str(), int(text.size()), &r,
                      DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
        }
        SelectObject(dc, old_font);
        // The dividers the light bar shows after the profile name and, when
        // there is one, after the printout note.
        const int inset = scale_px(3, dpi_);
        const int line = std::max(1, scale_px(1, dpi_));
        for (int i = 0; i < 2; ++i) {
            if (i == 1 && tray_note_.empty()) continue;
            fill(dc, RECT{part[i].right - line, c.top + inset, part[i].right, c.bottom - inset}, kDarkDivider);
        }
        draw_status_icons(dc);
        // The size grip: three rows of dots in the corner; none on a
        // maximised window, as on the light bar.
        if (!IsZoomed(hwnd_.load())) {
            const int dot = std::max(1, scale_px(2, dpi_));
            const int step = 2 * dot;
            for (int row = 0; row < 3; ++row)
                for (int col = 0; col <= row; ++col) {
                    const int x = c.right - (col + 1) * step;
                    const int y = c.bottom - (row - col + 1) * step;
                    fill(dc, RECT{x, y, x + dot, y + dot}, kDarkGrip);
                }
        }
        BitBlt(wdc, 0, 0, c.right, c.bottom, dc, 0, 0, SRCCOPY);
        SelectObject(dc, old_bmp);
        DeleteObject(bmp);
    }
    if (dc) DeleteDC(dc);
    EndPaint(status_, &ps);
}

LRESULT CALLBACK Win32Frontend::status_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref) {
    Win32Frontend* self = reinterpret_cast<Win32Frontend*>(ref);
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, &Win32Frontend::status_proc, id);
    } else if (self && self->dark_ && hwnd == self->status_) {
        if (msg == WM_ERASEBKGND) return 1;
        if (msg == WM_PAINT && !wp) {
            self->paint_status_dark();
            return 0;
        }
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

// Status bar: the profile name on the left; on the right, per session an
// orb (its state) and a lock (TLS), then room for the size grip.
namespace {
int status_gap(UINT dpi) { return scale_px(2, dpi); }
int status_session_gap(UINT dpi) { return scale_px(8, dpi); }
} // namespace

void Win32Frontend::layout() {
    SendMessageW(toolbar_, TB_AUTOSIZE, 0, 0);
    SendMessageW(status_, WM_SIZE, 0, 0);
    RECT sr;
    GetClientRect(status_, &sr);
    const int w = sr.right;
    shown_sessions_ = session_count();
    const int n = int(shown_sessions_);
    const int icons = n * (2 * status_icon_ + status_gap(dpi_)) + (n - 1) * status_session_gap(dpi_) +
                      scale_px(8, dpi_) + GetSystemMetrics(SM_CXVSCROLL);
    // Between them, "3 new printouts" when the output tray has unread
    // jobs (a click opens it); no width otherwise.
    int note = 0;
    if (!tray_note_.empty()) {
        const std::wstring wn = widen(tray_note_);
        if (HDC dc = GetDC(status_)) {
            const HGDIOBJ old = SelectObject(dc, font_ ? static_cast<HGDIOBJ>(font_) : GetStockObject(DEFAULT_GUI_FONT));
            SIZE size{0, 0};
            GetTextExtentPoint32W(dc, wn.c_str(), int(wn.size()), &size);
            SelectObject(dc, old);
            ReleaseDC(status_, dc);
            note = size.cx + scale_px(16, dpi_);
        }
    }
    const int right = std::max(1, w - icons);
    const int parts[3] = {std::max(1, right - note), right, -1};
    SendMessageW(status_, SB_SETPARTS, 3, reinterpret_cast<LPARAM>(parts));
    SendMessageW(status_, SB_SETTEXTW, 1 | (tray_note_.empty() ? SBT_NOBORDERS : 0),
                 reinterpret_cast<LPARAM>(widen(tray_note_).c_str()));
    SendMessageW(status_, SB_SETTEXTW, 2 | SBT_OWNERDRAW | SBT_NOBORDERS, 0);
    {
        TOOLINFOW ti;
        ZeroMemory(&ti, sizeof ti);
        ti.cbSize = sizeof ti;
        ti.hwnd = status_;
        ti.uId = Profile::kMaxSessions;
        if (!tray_note_.empty()) SendMessageW(status_, SB_GETRECT, 1, reinterpret_cast<LPARAM>(&ti.rect));
        SendMessageW(tips_, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&ti));
    }
    for (unsigned i = 0; i < Profile::kMaxSessions; ++i) {
        TOOLINFOW ti;
        ZeroMemory(&ti, sizeof ti);
        ti.cbSize = sizeof ti;
        ti.hwnd = status_;
        ti.uId = i;
        ti.rect = i < shown_sessions_ ? session_icon_rect(i) : RECT{0, 0, 0, 0};
        SendMessageW(tips_, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&ti));
    }
    last_status_text_.clear();
    // Dark, the bar is painted whole here: all of it again, so the dividers
    // and the size grip move with its edges.
    if (dark_) InvalidateRect(status_, nullptr, FALSE);
    dirty_ = true;
    schedule_render();
}

// Where session `session`'s orb and lock are, in status bar coordinates.
unsigned Win32Frontend::session_count() const {
    const size_t n = cur_.active ? cur_.p.session_slots() : app_ ? app_->model().info().sessions.size() : 1;
    return unsigned(std::min<size_t>(std::max<size_t>(n, 1), Profile::kMaxSessions));
}

RECT Win32Frontend::session_icon_rect(unsigned session) const {
    RECT part{};
    SendMessageW(status_, SB_GETRECT, 2, reinterpret_cast<LPARAM>(&part));
    const int pair = 2 * status_icon_ + status_gap(dpi_);
    const int x0 = part.left + scale_px(4, dpi_) + int(session) * (pair + status_session_gap(dpi_));
    const int y0 = part.top + std::max(0, int(part.bottom - part.top - status_icon_) / 2);
    return RECT{x0, y0, x0 + pair, y0 + status_icon_};
}

void Win32Frontend::draw_status_icons(HDC dc) {
    if (!status_images_) return;
    for (unsigned i = 0; i < shown_sessions_; ++i) {
        const RECT r = session_icon_rect(i);
        ImageList_Draw(status_images_, indicators_[i].orb, dc, r.left, r.top, ILD_TRANSPARENT);
        ImageList_Draw(status_images_, indicators_[i].lock, dc, r.left + status_icon_ + status_gap(dpi_), r.top,
                       ILD_TRANSPARENT);
    }
}

RECT Win32Frontend::display_rect() const {
    RECT c;
    GetClientRect(hwnd_.load(), &c);
    RECT tr, sr;
    GetWindowRect(toolbar_, &tr);
    GetWindowRect(status_, &sr);
    c.top += tr.bottom - tr.top;
    c.bottom -= sr.bottom - sr.top;
    if (c.bottom < c.top) c.bottom = c.top;
    return c;
}

// Client size: the presented frame times the zoom times the DPI scale, plus
// the bars.
void Win32Frontend::size_for_zoom(bool keep_position) {
    HWND h = hwnd_.load();
    if (IsZoomed(h)) ShowWindow(h, SW_RESTORE);
    MONITORINFO mi;
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
    const DWORD style = DWORD(GetWindowLongW(h, GWL_STYLE)), ex_style = DWORD(GetWindowLongW(h, GWL_EXSTYLE));
    RECT tr, sr;
    GetWindowRect(toolbar_, &tr);
    GetWindowRect(status_, &sr);
    const int bars = (tr.bottom - tr.top) + (sr.bottom - sr.top);
    double scale = settings().zoom * double(dpi_) / 96.0;
    RECT r{};
    for (int attempt = 0; attempt < 2; ++attempt) {
        const int dw = int(base_w_ * scale + 0.5), dh = int(base_h_ * scale + 0.5);
        r = RECT{0, 0, dw, dh + bars};
        adjust_window_rect(r, style, TRUE, ex_style, dpi_);
        // Larger than the work area: the largest size that fits, same aspect.
        const double fit = std::min(double(mi.rcWork.right - mi.rcWork.left) / double(r.right - r.left),
                                    double(mi.rcWork.bottom - mi.rcWork.top) / double(r.bottom - r.top));
        if (fit >= 1.0) break;
        scale *= fit * 0.98;
    }
    const int ww = r.right - r.left, wh = r.bottom - r.top;
    RECT wr;
    GetWindowRect(h, &wr);
    int x = wr.left, y = wr.top;
    if (!keep_position || x + ww > mi.rcWork.right) x = std::max(int(mi.rcWork.left), int(mi.rcWork.right) - ww);
    if (!keep_position || y + wh > mi.rcWork.bottom) y = std::max(int(mi.rcWork.top), int(mi.rcWork.bottom) - wh);
    if (keep_position) {
        x = std::max(x, int(mi.rcWork.left));
        y = std::max(y, int(mi.rcWork.top));
    }
    SetWindowPos(h, nullptr, x, y, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
}

void Win32Frontend::restore_placement() {
    HWND h = hwnd_.load();
    const WindowPlacement& wp = settings().window;
    if (wp.valid) {
        RECT r{wp.x, wp.y, wp.x + wp.width, wp.y + wp.height};
        if (HMONITOR mon = MonitorFromRect(&r, MONITOR_DEFAULTTONULL)) {
            MONITORINFO mi;
            mi.cbSize = sizeof mi;
            GetMonitorInfoW(mon, &mi);
            const RECT& w = mi.rcWork;
            // Keep it on that monitor's work area (resolution or DPI may
            // have changed since).
            if (wp.width <= w.right - w.left && wp.height <= w.bottom - w.top) {
                const int x = std::max(int(w.left), std::min(int(r.left), int(w.right) - wp.width));
                const int y = std::max(int(w.top), std::min(int(r.top), int(w.bottom) - wp.height));
                SetWindowPos(h, nullptr, x, y, wp.width, wp.height, SWP_NOZORDER | SWP_NOACTIVATE);
                dpi_ = window_dpi(h);
                return;
            }
        }
    }
    size_for_zoom(true);
}

void Win32Frontend::save_placement() {
    WINDOWPLACEMENT wp;
    wp.length = sizeof wp;
    if (!GetWindowPlacement(hwnd_.load(), &wp)) return;
    WindowPlacement& s = settings().window;
    s.valid = true;
    s.x = wp.rcNormalPosition.left;
    s.y = wp.rcNormalPosition.top;
    s.width = wp.rcNormalPosition.right - wp.rcNormalPosition.left;
    s.height = wp.rcNormalPosition.bottom - wp.rcNormalPosition.top;
    s.maximized = wp.showCmd == SW_SHOWMAXIMIZED;
}

// ---------------------------------------------------------------------------
// Picture

void Win32Frontend::schedule_render() {
    if (!dirty_) return;
    const auto now = steady::now();
    const auto due = last_raster_ + kMinRasterInterval;
    if (now >= due) {
        render_now();
        return;
    }
    if (!raster_timer_) {
        raster_timer_ = true;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(due - now).count() + 1;
        SetTimer(hwnd_.load(), kTimerRaster, UINT(ms), nullptr);
    }
}

void Win32Frontend::render_now() {
    HWND h = hwnd_.load();
    dirty_ = false;
    last_raster_ = steady::now();
    emu_->with_machine([&](Machine& m) {
        render_presented(m, fb_);
        if (selection_.active() && !selection_.matches(m.screen_text())) clear_selection();
    });
    const RECT d = display_rect();
    const int dw = std::max(1, int(d.right - d.left)), dh = std::max(1, int(d.bottom - d.top));
    int out_w = 1, out_h = 1;
    crt_fit(fb_, dw, dh, out_w, out_h);
    const bool resized = out_w != img_w_ || out_h != img_h_;
    if (resized) {
        img_w_ = out_w;
        img_h_ = out_h;
        crt_.invalidate();
    }
    const RECT where{d.left + (dw - out_w) / 2, d.top + (dh - out_h) / 2, d.left + (dw - out_w) / 2 + out_w,
                     d.top + (dh - out_h) / 2 + out_h};
    const bool moved = !EqualRect(&where, &img_rect_);
    img_rect_ = where;
    const CrtRenderer::Rows rows =
        crt_.render(fb_, out_w, out_h, crt_params_, image_, settings().burn_in == BurnSpeed::Off ? nullptr : &tube_);
    if (resized || moved) {
        InvalidateRect(h, &d, FALSE);
    } else if (!rows.empty()) {
        RECT r{where.left, where.top + rows.row0, where.right, where.top + rows.row1};
        InvalidateRect(h, &r, FALSE);
    }
}

void Win32Frontend::paint() {
    HWND h = hwnd_.load();
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    const RECT d = display_rect();
    // Black around the picture.
    HBRUSH black = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    RECT parts[4] = {{d.left, d.top, d.right, img_rect_.top},
                     {d.left, img_rect_.bottom, d.right, d.bottom},
                     {d.left, img_rect_.top, img_rect_.left, img_rect_.bottom},
                     {img_rect_.right, img_rect_.top, d.right, img_rect_.bottom}};
    for (RECT& r : parts)
        if (r.right > r.left && r.bottom > r.top) FillRect(dc, &r, black);
    if (img_w_ > 0 && img_h_ > 0 && image_.size() >= size_t(img_w_) * size_t(img_h_)) {
        // The selection is a translucent blue over the text, as in the Qt
        // and Cocoa front ends: inverting it made a one-cell selection look
        // like the terminal's cursor.
        const std::vector<uint32_t>* pixels = &image_;
        std::vector<uint32_t> shaded;
        if (selection_.active()) {
            const auto a = selection_.highlight(selection_area());
            const int x0 = std::max(0, int(a.x) - int(img_rect_.left));
            const int y0 = std::max(0, int(a.y) - int(img_rect_.top));
            const int x1 = std::min(img_w_, int(a.x + a.w + 0.5) - int(img_rect_.left));
            const int y1 = std::min(img_h_, int(a.y + a.h + 0.5) - int(img_rect_.top));
            shaded = image_;
            static constexpr unsigned kAlpha = 95, kR = 100, kG = 170, kB = 255;   // of 255
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x) {
                    uint32_t& p = shaded[size_t(y) * size_t(img_w_) + size_t(x)];
                    const auto mix = [](unsigned under, unsigned over) {
                        return (under * (255 - kAlpha) + over * kAlpha + 127) / 255;
                    };
                    p = (mix((p >> 16) & 0xFF, kR) << 16) | (mix((p >> 8) & 0xFF, kG) << 8) | mix(p & 0xFF, kB);
                }
            pixels = &shaded;
        }
        BITMAPINFO bi;
        ZeroMemory(&bi, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = img_w_;
        bi.bmiHeader.biHeight = -img_h_;   // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        SetDIBitsToDevice(dc, img_rect_.left, img_rect_.top, DWORD(img_w_), DWORD(img_h_), 0, 0, 0, UINT(img_h_),
                          pixels->data(), &bi, DIB_RGB_COLORS);
    } else {
        FillRect(dc, &d, black);
    }
    EndPaint(h, &ps);
}

// ---------------------------------------------------------------------------
// Mouse

bool Win32Frontend::terminal_mouse() {
    return emu_->with_machine([](Machine& m) { return m.pointer() != nullptr; });
}

// A client-area point as fractions of the display raster: the picture is
// drawn at img_rect_ (img_w_ x img_h_ pixels), the raster inside the tube's
// border (Framebuffer::border_x/y). False outside the raster.
bool Win32Frontend::raster_point(int x, int y, double& fx, double& fy) const {
    if (img_w_ <= 0 || img_h_ <= 0 || fb_.width <= 0 || fb_.height <= 0) return false;
    const double ox = double(x - img_rect_.left) / img_w_;
    const double oy = double(y - img_rect_.top) / img_h_;
    fx = (ox - fb_.border_x) / (1.0 - 2.0 * fb_.border_x);
    fy = (oy - fb_.border_y) / (1.0 - 2.0 * fb_.border_y);
    return fx >= 0.0 && fx < 1.0 && fy >= 0.0 && fy < 1.0;
}

void Win32Frontend::mouse_left() {
    if (!over_picture_) return;
    over_picture_ = false;
    emu_->with_machine([&](Machine& m) {
        if (PointerSink* p = m.pointer()) p->pointer_left();
    });
}

void Win32Frontend::mouse_move(LPARAM lp) {
    if (!tracking_leave_) {
        TRACKMOUSEEVENT t{};
        t.cbSize = sizeof t;
        t.dwFlags = TME_LEAVE;
        t.hwndTrack = hwnd_.load();
        tracking_leave_ = TrackMouseEvent(&t) != FALSE;
    }
    double fx = 0.0, fy = 0.0;
    if (!raster_point(GET_X_LPARAM(lp), GET_Y_LPARAM(lp), fx, fy)) {
        mouse_left();   // onto the border, the toolbar or the status bar
        return;
    }
    over_picture_ = true;
    const unsigned buttons = mouse_buttons_;
    emu_->with_machine([&](Machine& m) {
        if (PointerSink* p = m.pointer()) p->pointer_at(fx, fy, buttons);
    });
}

void Win32Frontend::mouse_button(unsigned bit, bool down, LPARAM lp) {
    double fx = 0.0, fy = 0.0;
    const bool inside = raster_point(GET_X_LPARAM(lp), GET_Y_LPARAM(lp), fx, fy);
    if (down && !inside) return;
    if (!down && !(mouse_buttons_ & bit)) return;
    if (down) mouse_buttons_ |= bit;
    else mouse_buttons_ &= ~bit;
    // Keep the release coming to this window if the pointer leaves it.
    if (down && GetCapture() != hwnd_.load()) SetCapture(hwnd_.load());
    if (!mouse_buttons_ && GetCapture() == hwnd_.load()) ReleaseCapture();
    const unsigned buttons = mouse_buttons_;
    emu_->with_machine([&](Machine& m) {
        PointerSink* p = m.pointer();
        if (!p) return;
        if (inside) p->pointer_at(fx, fy, buttons);
        else p->pointer_event(0, 0, buttons);
    });
}

// ---------------------------------------------------------------------------
// Keyboard

void Win32Frontend::key(UINT msg, WPARAM wp, LPARAM lp) {
    const bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
    if (down && (lp & (LPARAM(1) << 30))) return;   // host auto-repeat: the terminal does its own
    // Handle Paste here, not in the accelerator table: only the terminal
    // receives it, and the auto-repeat check above prevents restarting paste.
    if (down && (wp == 'C' || wp == 'A') && GetKeyState(VK_CONTROL) < 0 &&
        GetKeyState(VK_SHIFT) < 0 && GetKeyState(VK_MENU) >= 0) {
        if (wp == 'C') copy_screen(false);
        else select_all_text();
        return;
    }
    if (down && wp == 'V' && GetKeyState(VK_CONTROL) < 0 && GetKeyState(VK_SHIFT) < 0 &&
        GetKeyState(VK_MENU) >= 0) {
        paste_clipboard();
        return;
    }
    // AltGr arrives as a fake Left Ctrl followed by Right Alt with the same
    // time stamp: drop the fake Ctrl.
    if (down && wp == VK_CONTROL && !(lp & (LPARAM(1) << 24))) {
        MSG next;
        if (PeekMessageW(&next, hwnd_.load(), WM_KEYDOWN, WM_SYSKEYDOWN, PM_NOREMOVE) && next.wParam == VK_MENU &&
            (next.lParam & (LPARAM(1) << 24)) && next.time == DWORD(GetMessageTime()))
            return;
    }
    const uint32_t hid = hid_from_key_message(wp, lp);
    if (!hid) return;
    if (down) {
        cancel_paste();
        if (!host_modifier_bit(hid)) clear_selection();
        if (!held_.insert(hid).second) return;
    } else if (!held_.erase(hid)) {
        return;   // never sent down (AltGr's fake Ctrl, a key pressed before focus)
    }
    HostKeyEvent ev;
    ev.hid_usage = hid;
    ev.pressed = down;
    ev.name = host_key_name(hid);
    emu_->with_machine([&](Machine& m) { m.key_event(ev); });
}

void Win32Frontend::release_keys() {
    cancel_paste();
    if (held_.empty()) return;
    const std::set<uint32_t> held = held_;
    held_.clear();
    emu_->with_machine([&](Machine& m) {
        for (uint32_t hid : held) {
            HostKeyEvent ev;
            ev.hid_usage = hid;
            ev.pressed = false;
            ev.cancel_tap = true;
            ev.name = host_key_name(hid);
            m.key_event(ev);
        }
    });
}

// Copy bounded UTF-16 data while the clipboard is open. Release both
// handles before starting the timer or presenting an error.
static std::optional<std::wstring> clipboard_text(HWND owner) {
    if (!OpenClipboard(owner)) return std::nullopt;
    struct ClipboardAccess {
        HANDLE locked = nullptr;
        ~ClipboardAccess() {
            if (locked) GlobalUnlock(locked);
            CloseClipboard();
        }
    } access;
    HANDLE data = GetClipboardData(CF_UNICODETEXT);
    if (!data) return std::nullopt;
    const auto* chars = static_cast<const wchar_t*>(GlobalLock(data));
    if (!chars) return std::nullopt;
    access.locked = data;
    const auto count = GlobalSize(data) / sizeof(wchar_t);
    const auto* end = std::find(chars, chars + count, L'\0');
    if (end == chars + count) return std::nullopt;
    return std::wstring(chars, end);
}

ScreenArea Win32Frontend::selection_area() const {
    return text_area(fb_, {double(img_rect_.left), double(img_rect_.top),
                           double(img_rect_.right - img_rect_.left), double(img_rect_.bottom - img_rect_.top)});
}

void Win32Frontend::clear_selection() {
    if (!selection_.active()) return;
    selection_.clear();
    RECT d = display_rect();
    InvalidateRect(hwnd_.load(), &d, FALSE);
}

void Win32Frontend::select_all_text() {
    release_keys();
    const auto snapshot = emu_->with_machine([](Machine& m) { return m.screen_text(); });
    const bool ok = selection_.select_all(snapshot);
    RECT d = display_rect();
    InvalidateRect(hwnd_.load(), &d, FALSE);
    if (!ok) error_box(hwnd_.load(), "Screen text is unavailable.");
}

void Win32Frontend::copy_image() {
    release_keys();
    HWND h = hwnd_.load();
    if (img_w_ <= 0 || img_h_ <= 0 || image_.size() < size_t(img_w_) * size_t(img_h_)) {
        error_box(h, "There is no screen picture to copy.");
        return;
    }
    // CF_DIB: a BITMAPINFOHEADER, then 32-bit rows bottom-up, as most
    // programs expect.
    const size_t row = size_t(img_w_) * 4;
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + row * size_t(img_h_));
    if (!data) { error_box(h, "Cannot allocate the clipboard image."); return; }
    auto* dest = static_cast<unsigned char*>(GlobalLock(data));
    if (!dest) { GlobalFree(data); error_box(h, "Cannot lock the clipboard image."); return; }
    BITMAPINFOHEADER bh{};
    bh.biSize = sizeof bh;
    bh.biWidth = img_w_;
    bh.biHeight = img_h_;
    bh.biPlanes = 1;
    bh.biBitCount = 32;
    bh.biCompression = BI_RGB;
    bh.biSizeImage = DWORD(row * size_t(img_h_));
    std::memcpy(dest, &bh, sizeof bh);
    for (int y = 0; y < img_h_; ++y)
        std::memcpy(dest + sizeof bh + row * size_t(img_h_ - 1 - y), image_.data() + size_t(y) * size_t(img_w_), row);
    GlobalUnlock(data);
    if (!OpenClipboard(h)) { GlobalFree(data); error_box(h, "Cannot open clipboard."); return; }
    const bool ok = EmptyClipboard() && SetClipboardData(CF_DIB, data);
    CloseClipboard();
    if (!ok) {
        GlobalFree(data);
        error_box(h, "Cannot copy the screen picture.");
    }
}

void Win32Frontend::copy_screen(bool entire) {
    release_keys();
    const auto snapshot = emu_->with_machine([](Machine& m) { return m.screen_text(); });
    const auto text = screen_copy_text(snapshot, entire ? nullptr : &selection_);
    HWND h = hwnd_.load();
    if (!text) { error_box(h, "Screen text is unavailable."); return; }
    // CF_UNICODETEXT uses CRLF and a NUL terminator.
    std::string lines;
    for (char c : *text) {
        if (c == '\n') lines += '\r';
        lines += c;
    }
    const auto wide = widen(lines);
    const size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!data) { error_box(h, "Cannot allocate clipboard text."); return; }
    void* dest = GlobalLock(data);
    if (!dest) { GlobalFree(data); error_box(h, "Cannot lock clipboard text."); return; }
    std::memcpy(dest, wide.c_str(), bytes);
    GlobalUnlock(data);
    if (!OpenClipboard(h)) { GlobalFree(data); error_box(h, "Cannot open clipboard."); return; }
    const bool ok = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, data);
    CloseClipboard();
    if (!ok) { GlobalFree(data); error_box(h, "Cannot copy screen text."); }
}

void Win32Frontend::paste_clipboard(PasteMode mode) {
    clear_selection();
    release_keys();
    HWND h = hwnd_.load();
    const auto text = clipboard_text(h);
    if (!text) return;
    ClipboardPaste queue;
    if (!queue.start(std::wstring_view(*text), mode)) {
        error_box(h, kClipboardPasteError);
        return;
    }
    SetFocus(h);
    if (queue.empty()) return;
    if (!emu_->with_machine([&](Machine& m) { return m.start_paste(std::move(queue)); })) {
        error_box(h, kClipboardPasteStopped);
        return;
    }
    paste_active_ = true;
    if (!SetTimer(h, kTimerPaste, kClipboardPasteIntervalMs, nullptr)) {
        cancel_paste();
        error_box(h, "Cannot start the clipboard paste status timer.");
    }
}

void Win32Frontend::cancel_paste() {
    if (HWND h = hwnd_.load()) KillTimer(h, kTimerPaste);
    if (paste_active_ && emu_) emu_->with_machine([](Machine& m) { m.cancel_paste(); });
    paste_active_ = false;
}

void Win32Frontend::paste_next() {
    if (GetFocus() != hwnd_.load() || GetForegroundWindow() != hwnd_.load()) {
        cancel_paste();
        return;
    }
    const auto status = emu_->with_machine([](Machine& m) { return m.paste_status(); });
    if (status == PasteStatus::Running) return;
    if (HWND h = hwnd_.load()) KillTimer(h, kTimerPaste);
    paste_active_ = false;
    if (status == PasteStatus::Failed) error_box(hwnd_.load(), kClipboardPasteStopped);
}

void Win32Frontend::terminal_key(const char* function) {
    const bool ok = emu_->with_machine([&](Machine& m) {
        if (!m.terminal_key(function, true)) return false;
        m.terminal_key(function, false);
        return true;
    });
    if (!ok) LOG_WARN("input", "this keyboard has no %s key", function);
    SetFocus(hwnd_.load());
}

// ---------------------------------------------------------------------------
// Title and status

std::string Win32Frontend::profile_display_name() const {
    if (!cur_.active) return std::string();
    return (cur_.untitled ? narrow(load_string(IDS_UNTITLED)) : cur_.name) + (cur_.modified ? "*" : "");
}

void Win32Frontend::update_title() {
    std::string t;
    const std::string prof = profile_display_name();
    if (!prof.empty()) t = prof + " - ";
    {
        std::lock_guard<std::mutex> g(text_mu_);
        t += title_.empty() ? "IBM " + app_->variant().id + " - em34xx" : title_;
        if (!status_note_.empty()) t += " - " + status_note_;
    }
    SetWindowTextW(hwnd_.load(), widen(t).c_str());
}

bool Win32Frontend::connected() const { return app_->host_link().bridging(); }

std::string Win32Frontend::tls_state_text(unsigned i, const TwinaxSessionStatus* s) const {
    const ProfileTlsMode mode = cur_.p.session(i).tls_mode;
    if (mode == ProfileTlsMode::AcceptAll) return "TLS, certificate not verified";
    if (!s || !s->connected) return "TLS";
    if (s->address < Profile::kMaxSessions && cur_.overridden[s->address])
        return "TLS, certificate NOT VALID (accepted for this connection)";
    switch (mode) {
    case ProfileTlsMode::System: return cur_.accepted_once ? "TLS, certificate accepted once" : "TLS, verified";
    case ProfileTlsMode::AcceptAll: break;
    case ProfileTlsMode::Fingerprint:
        return cur_.accepted_once ? "TLS, certificate accepted once" : "TLS, trusted certificate";
    }
    return "TLS";
}

SessionIndicator Win32Frontend::session_indicator(unsigned i, const std::vector<TwinaxSessionStatus>& all) const {
    SessionIndicator ind;
    const std::string label = format("Session %u", i + 1);
    if (!cur_.active || !cur_.p.session(i).used()) {
        ind.orb = kOrbGrey;
        ind.lock = kLockOpenDim;
        ind.tip = label + ": not configured";
        return ind;
    }
    const ProfileSession& ps = cur_.p.session(i);
    const TwinaxSessionStatus* s = nullptr;
    for (const TwinaxSessionStatus& x : all) {
        if (x.address != i) continue;
        s = &x;
    }
    const bool tls = s ? s->tls : ps.tls;
    // Encrypted but with any certificate accepted: not the plain closed lock.
    ind.lock = !tls ? kLockOpen : ps.tls_mode == ProfileTlsMode::AcceptAll ? kLockClosedDim : kLockClosed;
    std::string state;
    if (showing_trust_ && trust_station_ == i) {
        ind.orb = kOrbOrange;
        state = trust_invalid_ ? "connecting, the certificate is not valid: waiting for your answer"
                               : "connecting, the certificate is not trusted: waiting for your answer";
    } else if (!s) {
        ind.orb = kOrbRed;
        state = "disconnected";
    } else if (s->connected && s->state == "ready") {
        ind.orb = kOrbGreen;
        state = "connected";
    } else if (s->held || s->state == "closed" || s->state == "failed" || s->state == "disconnected") {
        ind.orb = kOrbRed;
        state = s->held ? "disconnected" : s->state == "failed" ? "failed" : "closed";
        if (!s->error.empty()) state += " (" + s->error + ")";
        if (!s->held) state += ", retrying";
    } else {
        ind.orb = kOrbOrange;
        state = s->state.empty() ? "connecting" : s->state;
    }
    const std::string peer = s && !s->peer.empty() ? s->peer : format("%s:%u", ps.host.c_str(), ps.port);
    ind.tip = label + (s && s->printer ? " (printer)" : "") + ": " + peer + "\n" + state + "\n" + (tls ? tls_state_text(i, s) : "TLS off (plain telnet)");
    return ind;
}

void Win32Frontend::update_status() {
    const std::vector<TwinaxSessionStatus> sessions = app_->host_link().sessions();
    const std::string text = cur_.active ? "Profile: " + profile_display_name() : narrow(load_string(IDS_NO_PROFILE));
    if (text != last_status_text_) {
        last_status_text_ = text;
        SendMessageW(status_, SB_SETTEXTW, 0, reinterpret_cast<LPARAM>(widen(text).c_str()));
    }
    {
        const std::shared_ptr<OutputTray> tray = app_->output_tray();
        const std::string note = tray ? tray_status_text(tray->unread_count()) : std::string();
        if (note != tray_note_) {
            tray_note_ = note;
            layout();   // the note's part takes its text's width
        }
    }
    if (session_count() != shown_sessions_) layout();   // another terminal: another number of orbs
    bool repaint = false;
    for (unsigned i = 0; i < shown_sessions_; ++i) {
        const SessionIndicator ind = session_indicator(i, sessions);
        if (ind == indicators_[i]) continue;
        if (ind.tip != indicators_[i].tip) {
            const std::wstring tip = widen(ind.tip);
            TOOLINFOW ti;
            ZeroMemory(&ti, sizeof ti);
            ti.cbSize = sizeof ti;
            ti.hwnd = status_;
            ti.uId = i;
            ti.lpszText = const_cast<wchar_t*>(tip.c_str());
            SendMessageW(tips_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
        }
        indicators_[i] = ind;
        repaint = true;
    }
    if (repaint) {
        RECT part{};
        SendMessageW(status_, SB_GETRECT, 2, reinterpret_cast<LPARAM>(&part));
        InvalidateRect(status_, &part, TRUE);
    }
    // Disconnect / Reconnect toggle.
    const bool on_line = connected();
    if (on_line != toolbar_connected_) {
        toolbar_connected_ = on_line;
        SendMessageW(toolbar_, TB_CHANGEBITMAP, ID_FILE_DISCONNECT,
                     MAKELPARAM(on_line ? kImgDisconnect : kImgReconnect, 0));
    }
    SendMessageW(toolbar_, TB_ENABLEBUTTON, ID_FILE_DISCONNECT,
                 MAKELPARAM(on_line || cur_.active ? TRUE : FALSE, 0));
    SendMessageW(toolbar_, TB_ENABLEBUTTON, ID_FILE_SAVE, MAKELPARAM(cur_.active ? TRUE : FALSE, 0));
}

void Win32Frontend::follow_tray() {
    const std::string name = cur_.active && !cur_.untitled ? cur_.name : std::string();
    std::string error;
    if (!app_->set_output_tray(output_tray_dir(dirs().root(), name), error))
        LOG_WARN("ui", "output tray: %s", error.c_str());
}

void Win32Frontend::update_ui_state() {
    update_title();
    last_status_text_.clear();
    update_status();
}

// ---------------------------------------------------------------------------
// Profiles and connections

const Model* Win32Frontend::profile_model(const Profile& p, const std::string& what) {
    HWND h = hwnd_.load();
    const Model* model = nullptr;
    for (const Model* m : runnable_models())
        if (m->info().name == p.model) model = m;
    if (!model) {
        error_box(h, what + " is for the IBM " + p.model + ", which this version of em34xx cannot emulate.");
        return nullptr;
    }
    return ensure_model_roms(h, dirs(), *model, what, &model->variant_named(p.variant)) ? model : nullptr;
}

std::string Win32Frontend::pointing_device() {
    const std::string d = emu_->with_machine([](Machine& m) { return m.options().pointing_device; });
    return d == "none" ? std::string() : d;
}

Win32Frontend::ModelSwitch Win32Frontend::switch_model(const Profile& p) {
    // The same unit: the model and its variant (a profile that names none
    // means the model's first).
    // A mouse is plugged in or out with the terminal off: that is a
    // restart too.
    Profile want = p;
    want.normalize();
    if (want.model == model_name_ && want.variant == app_->variant().id && want.pointing_device == pointing_device())
        return ModelSwitch::Same;
    HWND h = hwnd_.load();
    const Model* model = profile_model(p, "This connection");
    if (!model) return ModelSwitch::Failed;
    // The new terminal as the profile describes it, with its own
    // battery-backed RAM file (its setup); the keyboard stays.
    TerminalOptions options = emu_->with_machine([](Machine& m) { return m.options(); });
    options.variant = want.variant;
    options.phosphor = want.phosphor;
    options.pointing_device = want.pointing_device.empty() ? "none" : want.pointing_device;
    // A variant with its own firmware keeps its own (Model::storage_name).
    const std::string stored_as = model->storage_name(model->variant_named(want.variant));
    options.nvram_path = runtime_path(dirs().nvram_file(stored_as));
    options.eeprom_path = runtime_path(dirs().eeprom_file(stored_as));
    std::string error;
    bool ok = false;
    {
        TrustDrain drain(*trust_);   // the rebuild closes the sessions
        release_keys();
        ok = app_->set_model(*model, options, error);
    }
    if (!ok) {
        error_box(h, "Cannot start the IBM " + want.variant + ": " + error);
        return ModelSwitch::Failed;
    }
    model_name_ = model->info().name;
    crt_.invalidate();
    dirty_ = true;
    schedule_render();
    InvalidateRect(h, nullptr, FALSE);
    update_ui_state();
    return ModelSwitch::Switched;
}

bool Win32Frontend::apply_terminal_settings(const Profile& p, bool& rebuilt) {
    HWND h = hwnd_.load();
    rebuilt = false;
    if (crt_params_.enabled != p.crt) {
        crt_params_.enabled = p.crt;
        app_->set_crt(crt_params_);
        crt_.invalidate();
    }
    // The tube of a monochrome unit: the picture only, the terminal keeps
    // running. (Another variant is another unit: switch_model.)
    Profile want = p;
    want.normalize();
    if (!want.phosphor.empty() && want.variant == app_->variant().id) {
        std::string error;
        if (!app_->set_phosphor(want.phosphor, error)) {
            error_box(h, std::string("Cannot change the CRT type: ") + error);
            return false;
        }
    }
    dirty_ = true;
    schedule_render();
    InvalidateRect(h, nullptr, FALSE);
    return true;
}

void Win32Frontend::connect_profile(const Profile& p, bool power_cycle) {
    HWND h = hwnd_.load();
    // Another terminal model: the emulator restarts as it. Without its ROM
    // images nothing connects (the sessions would announce the wrong type).
    const ModelSwitch switched = switch_model(p);
    if (switched == ModelSwitch::Failed) {
        update_ui_state();
        return;
    }
    AppConfig cfg;
    std::string error, message;
    if (!profile_connect_config(p, app_->host_link().base(), settings().tls_min_version, cfg, error)) {
        error_box(h, "Cannot connect: " + error);
        return;
    }
    bool rebuilt = false;
    {
        // The running sessions close here, with the trust queue draining:
        // their threads are joined, and one that reaches its certificate
        // check meanwhile is refused instead of waiting for a prompt. The
        // new sessions start after it and may ask again.
        TrustDrain drain(*trust_);
        apply_terminal_settings(p, rebuilt);
        rebuilt = rebuilt || switched == ModelSwitch::Switched;
        release_keys();
        std::string ignored;
        app_->host_link().disconnect(ignored);   // "not connected" is fine
    }
    cur_.accepted_once = false;
    for (bool& o : cur_.overridden) o = false;
    // Like switching the terminal on: the running sessions close, the
    // terminal runs its power-on self test, and the controller brings the
    // sessions up once it answers the polls. A rebuilt machine is already
    // powering on.
    const bool ok = power_cycle && !rebuilt ? app_->connect_after_power_cycle(cfg, message, error)
                                            : app_->host_link().connect(cfg, message, error);
    if (!ok) {
        error_box(h, error);
        update_ui_state();
        return;
    }
    LOG_INFO("tn5250", "%s", trim(message).c_str());
    update_ui_state();
}

void Win32Frontend::new_connection() {
    release_keys();
    Profile p;
    p.model = model_name_;
    p.variant = app_->variant().id;
    p.phosphor = app_->config().terminal.phosphor;
    if (!profile_editor_dialog(hwnd_.load(), p, ProfileEditMode::Connect, settings(), dirs(), "New Connection"))
        return;
    if (!profile_model(p, "This connection")) return;
    if (!confirm_discard()) return;
    cur_ = CurrentProfile();
    cur_.active = true;
    cur_.p = p;
    cur_.untitled = true;
    cur_.modified = true;   // never saved
    follow_tray();
    connect_profile(cur_.p);
}

// Edit > Connection Settings: the running profile in the editor. Changes
// mark it modified (saved with File > Save, or asked about on exit or when
// another profile is opened) and apply now: the CRT type at once (or after
// a confirmation when the terminal must restart), connection changes by
// reconnecting the sessions with the terminal running.
void Win32Frontend::edit_connection() {
    HWND h = hwnd_.load();
    if (!cur_.active) {
        new_connection();
        return;
    }
    release_keys();
    Profile p = cur_.p;
    const std::string title =
        "Connection Settings: " + (cur_.untitled ? narrow(load_string(IDS_UNTITLED)) : cur_.name);
    if (!profile_editor_dialog(h, p, ProfileEditMode::Apply, settings(), dirs(), title)) return;
    if (p == cur_.p) return;
    Profile old = cur_.p;
    old.normalize();
    p.normalize();
    // Another terminal type (model or variant): it needs its ROM images and
    // a restart; refused or not possible, the terminal stays and the other
    // changes apply. The CRT type of a monochrome unit changes at once. A
    // mouse plugged in or out restarts the terminal too.
    const bool new_type = p.model != model_name_ || p.variant != app_->variant().id;
    const bool new_pointer = p.pointing_device != pointing_device();
    const std::string ask = new_type               ? string_with(IDS_MODEL_RESET_CONFIRM, p.variant)
                            : p.pointing_device.empty() ? narrow(load_string(IDS_MOUSE_UNPLUG_CONFIRM))
                                                        : narrow(load_string(IDS_MOUSE_PLUG_CONFIRM));
    if ((new_type || new_pointer) &&
        (!profile_model(p, "This connection") || message_box(h, ask, MB_YESNO | MB_ICONQUESTION) != IDYES)) {
        p.model = old.model;
        p.variant = old.variant;
        p.phosphor = old.phosphor;
        p.pointing_device = old.pointing_device;
        p.normalize();
    }
    Profile same_terminal = old;
    same_terminal.model = p.model;
    same_terminal.variant = p.variant;
    same_terminal.phosphor = p.phosphor;
    same_terminal.crt = p.crt;
    same_terminal.pointing_device = p.pointing_device;
    // Printer settings only change how the output tray shows printouts.
    bool printer_changed = false;
    for (size_t i = 0; i < std::min(same_terminal.sessions.size(), p.sessions.size()); ++i) {
        printer_changed = printer_changed || same_terminal.sessions[i].printer != p.sessions[i].printer;
        same_terminal.sessions[i].printer = p.sessions[i].printer;
    }
    const bool connection_changed = same_terminal != p;
    const bool was_connected = connected();
    const ModelSwitch switched = switch_model(p);
    if (switched == ModelSwitch::Failed) {
        p.model = old.model;
        p.variant = old.variant;
        p.phosphor = old.phosphor;
        p.pointing_device = old.pointing_device;
    }
    bool rebuilt = false;
    if (!apply_terminal_settings(p, rebuilt)) p.phosphor = app_->config().terminal.phosphor;
    rebuilt = rebuilt || switched == ModelSwitch::Switched;
    if (p != old) {
        cur_.p = p;
        cur_.modified = true;
    }
    if (printer_changed) refresh_output_tray();
    // A rebuilt terminal lost its sessions; changed sessions reconnect.
    if (was_connected && (rebuilt || connection_changed)) connect_profile(cur_.p, false);
    update_ui_state();
}

void Win32Frontend::disconnect() {
    {
        TrustDrain drain(*trust_);
        std::string error;
        app_->host_link().disconnect(error);   // "not connected" is fine
    }
    update_ui_state();
}

// The Disconnect toolbar button and menu item: off line -> reconnect the
// current profile (the terminal keeps running, as when plugging the cable
// back in).
void Win32Frontend::toggle_connection() {
    if (connected()) disconnect();
    else if (cur_.active) connect_profile(cur_.p, false);
}

// Terminal > Reboot: switch the terminal off and on. Its sessions end, as
// on a real host; the terminal runs its self test and comes back on line
// to new ones (a new sign-on). After a Disconnect, it also dials the host
// again (Application::power_on()).
void Win32Frontend::reboot() {
    release_keys();
    app_->power_on();
}

namespace {

// Text from a profile file, for a message box: no control characters (a
// host name with line breaks could dress the question up).
std::string printable(const std::string& text) {
    std::string out = text;
    for (char& c : out)
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) c = '?';
    return out;
}

// What opening a profile from outside the profiles folder would do: each
// session's host and port and how its certificate is checked (as
// profile_connect_config() applies the profile's TLS settings).
std::string foreign_profile_question(const std::string& path, const Profile& p) {
    std::string text = "This profile is not in your profiles folder:\n\n" + printable(path) +
                       "\n\nOpening it connects to:\n\n";
    for (size_t i = 0; i < p.sessions.size(); ++i) {
        const ProfileSession& ps = p.sessions[i];
        if (!ps.used()) continue;
        text += format("Session %u: %s:%u - ", unsigned(i + 1), printable(ps.host).c_str(), unsigned(ps.port));
        if (!ps.tls) text += "TLS off (plain telnet, not encrypted)";
        else if (ps.tls_mode == ProfileTlsMode::AcceptAll) text += "TLS, certificate NOT VERIFIED";
        else if (ps.tls_mode == ProfileTlsMode::Fingerprint)
            text += "TLS, only the certificate with SHA-256 " + printable(ps.cert_sha256);
        else text += "TLS, verified";
        text += "\n";
    }
    text += "\nA profile from someone else can connect you to a system that imitates your sign-on screen, and "
            "it carries its own certificate settings. Connect only when you know where this file comes from "
            "and recognise these systems.\n\nConnect?";
    return text;
}

} // namespace

void Win32Frontend::open_profile_file(const std::string& path, bool confirm_foreign) {
    Profile p;
    std::string error;
    if (!load_profile(path, p, error)) {
        error_box(hwnd_.load(), error);
        return;
    }
    if (confirm_foreign && !file_in_folder(path, dirs().profiles()) &&
        message_box(hwnd_.load(), foreign_profile_question(path, p), MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) !=
            IDYES)
        return;
    // A profile for a terminal whose ROM images are missing: the user is
    // told which files and may import them; otherwise nothing changes.
    if (!profile_model(p, "This profile")) return;
    if (!confirm_discard()) return;
    cur_ = CurrentProfile();
    cur_.active = true;
    cur_.p = p;
    const std::filesystem::path fp = std::filesystem::u8path(path);
#if defined(__cpp_char8_t)
    const auto stem = fp.stem().u8string();
    cur_.name = std::string(stem.begin(), stem.end());
#else
    cur_.name = fp.stem().u8string();
#endif
    cur_.path = path;
    follow_tray();
    connect_profile(cur_.p);
}

// Save (or Save As) the current profile. False when cancelled or failed.
bool Win32Frontend::save_current(bool save_as) {
    HWND h = hwnd_.load();
    if (!cur_.active) return false;
    if (cur_.untitled || save_as) {
        std::string name = cur_.untitled ? dirs().unique_profile_name(cur_.p.sessions[0].host) : cur_.name;
        if (!name_dialog(h, L"Save Profile As", L"&Profile name:", name)) return false;
        if (dirs().profile_exists(name) && (cur_.untitled || name != cur_.name) &&
            message_box(h, "A profile named \"" + name + "\" exists. Replace it?", MB_YESNO | MB_ICONQUESTION) !=
                IDYES)
            return false;
        std::string error;
        if (!save_profile(dirs().profile_path(name), cur_.p, error)) {
            error_box(h, error);
            return false;
        }
        const bool was_untitled = cur_.untitled;
        const std::shared_ptr<OutputTray> before = app_->output_tray();
        cur_.name = name;
        cur_.path = dirs().profile_path(name);
        cur_.untitled = false;
        follow_tray();
        // A session saved for the first time takes its printouts along.
        const std::shared_ptr<OutputTray> after = app_->output_tray();
        if (was_untitled && before && after && before != after && !before->move_all_to(*after, error))
            error_box(h, error);
    } else {
        std::string error;
        if (!save_profile(cur_.path, cur_.p, error)) {
            error_box(h, error);
            return false;
        }
    }
    cur_.modified = false;
    update_ui_state();
    return true;
}

// Before the current profile is replaced or the program ends: offer to
// save unsaved changes. False: the user cancelled.
bool Win32Frontend::confirm_discard() {
    if (!cur_.active || !cur_.modified) return true;
    const std::string name = cur_.untitled ? narrow(load_string(IDS_UNTITLED)) : cur_.name;
    const int r = message_box(hwnd_.load(), string_with(IDS_SAVE_CHANGES, name), MB_YESNOCANCEL | MB_ICONQUESTION);
    if (r == IDCANCEL) return false;
    if (r == IDYES) return save_current(false);
    return true;
}

void Win32Frontend::handle_trust_requests() {
    if (showing_trust_) return;   // the loop below picks up later requests
    // Another dialog or message box is up (the main window is disabled):
    // the prompt waits until it has closed, so it never opens over a modal
    // dialog and never changes the profile under an open editor. The status
    // timer comes back here.
    if (trust_->empty() || !IsWindowEnabled(hwnd_.load())) return;
    showing_trust_ = true;
    release_keys();
    while (auto p = trust_->take()) {
        const std::string name = cur_.active ? (cur_.untitled ? narrow(load_string(IDS_UNTITLED)) : cur_.name)
                                             : std::string("(none)");
        trust_station_ = p->req.station;
        trust_invalid_ = p->req.problem == telnet::TlsTrustProblem::Invalid;
        update_status();   // that session's orb: waiting for the answer
        // A certificate that is not valid has its own prompt, with no way
        // to remember the answer: nothing below touches the profile for it,
        // and every connection attempt comes back here.
        telnet::TlsTrustDecision d;
        if (trust_invalid_) {
            d = certificate_invalid_dialog(hwnd_.load(), p->req) ? telnet::TlsTrustDecision::AcceptOnce
                                                                 : telnet::TlsTrustDecision::Reject;
            if (p->req.station < Profile::kMaxSessions)
                cur_.overridden[p->req.station] = d == telnet::TlsTrustDecision::AcceptOnce;
        } else {
            d = trust_dialog(hwnd_.load(), p->req, name);
            // A later connection of this session that needed no override.
            if (p->req.station < Profile::kMaxSessions && d != telnet::TlsTrustDecision::Reject)
                cur_.overridden[p->req.station] = false;
        }
        if (trust_invalid_) {
            // Nothing to record.
        } else if (d == telnet::TlsTrustDecision::AcceptPermanently && cur_.active) {
            profile_trust_certificate(cur_.p, p->req.station, p->req.peer.sha256);
            std::string error;
            if (!cur_.untitled && save_profile(cur_.path, cur_.p, error)) {
                cur_.modified = false;
            } else {
                cur_.modified = true;
                if (!error.empty()) error_box(hwnd_.load(), error);
            }
        } else if (d == telnet::TlsTrustDecision::AcceptOnce) {
            cur_.accepted_once = true;
        }
        trust_->answer(p, d);
        // Rejected: keep the session closed instead of reconnecting into the
        // same question.
        if (d == telnet::TlsTrustDecision::Reject) PostMessageW(hwnd_.load(), WM_APP_HOLD, p->req.station, 0);
        update_ui_state();
    }
    showing_trust_ = false;
}

void Win32Frontend::edit_keymap() {
    HWND h = hwnd_.load();
    release_keys();
    KeymapFile file;   // base "pcomm", no changes: the default
    std::string text, error;
    std::error_code ec;
    if (std::filesystem::exists(std::filesystem::u8path(dirs().keymap_file()), ec)) {
        if (!read_text_file(dirs().keymap_file(), text, error) ||
            !parse_keymap_file(text, dirs().keymap_file(), file, error)) {
            error_box(h, error + "\n\nThe keymap editor starts from the default (PCOMM) keymap.");
            file = KeymapFile();
        }
        simplify_keymap_file(file);   // a full copy, as saved before layouts
    }
    if (!keymap_dialog(h, file)) return;
    if (!write_text_file(dirs().keymap_file(),
                         keymap_file_to_toml(file, "em34xx host keymap (written by em34xxw; docs/keyboard.md).\n"
                                                   "Applies to every profile."),
                         error)) {
        error_box(h, error);
        return;
    }
    launch_.keymap_path = dirs().keymap_file();
    const std::string spec = runtime_path(launch_.keymap_path);
    if (!emu_->with_machine([&](Machine& m) { return m.set_keymap(spec, error); }))
        error_box(h, "The keymap was saved but could not be applied: " + error);
}

void Win32Frontend::edit_settings() {
    HWND h = hwnd_.load();
    release_keys();
    AppSettings s = settings();
    if (!settings_dialog(h, dirs(), s)) return;
    s.window = settings().window;
    s.zoom = settings().zoom;
    settings() = s;
    dirty_ = true;   // the burn-in setting may have changed
    schedule_render();
    if (app_) app_->set_sound(settings().sound);
    std::string error;
    if (!save_settings(dirs().settings_file(), settings(), error)) error_box(h, error);
}

// The picture now on the tube has been there since the last tick. A gap
// longer than a few ticks (the machine slept) is not counted. The timer
// also runs while a dialog is up, so that time counts: the tube is lit.
void Win32Frontend::burn_tick() {
    const auto now = steady::now();
    const double seconds = std::min(2.0, std::chrono::duration<double>(now - tube_exposed_).count());
    tube_exposed_ = now;
    const uint64_t before = tube_.version();
    tube_.expose(fb_, seconds, settings().burn_in);
    if (tube_.version() != before) {
        dirty_ = true;
        schedule_render();
    }
    if (now - tube_saved_ >= std::chrono::minutes(5)) save_tube_file();
}

void Win32Frontend::save_tube_file() {
    tube_saved_ = steady::now();
    std::string error;
    if (!save_tube(dirs().tube_file(), tube_, error)) LOG_WARN("ui", "%s", error.c_str());
}

void Win32Frontend::set_burn_speed(BurnSpeed speed) {
    settings().burn_in = speed;
    std::string error;
    if (!save_settings(dirs().settings_file(), settings(), error)) error_box(hwnd_.load(), error);
    dirty_ = true;
    schedule_render();
}

// View > Burn-in > Replace CRT: a new tube.
void Win32Frontend::replace_tube() {
    HWND h = hwnd_.load();
    release_keys();
    if (MessageBoxW(h, L"Replace the CRT with a new one? The burn-in of this tube is lost.",
                    load_string(IDS_APP_TITLE).c_str(), MB_OKCANCEL | MB_ICONQUESTION) != IDOK)
        return;
    tube_.reset();
    save_tube_file();
    dirty_ = true;
    schedule_render();
}

void Win32Frontend::command(int id) {
    cancel_paste();
    HWND h = hwnd_.load();
    switch (id) {
    case ID_FILE_PROFILES: {
        release_keys();
        const std::string name = profile_manager_dialog(h, dirs(), settings());
        if (!name.empty()) open_profile_file(dirs().profile_path(name));
        break;
    }
    case ID_FILE_NEW: new_connection(); break;
    case ID_EDIT_CONNECTION: edit_connection(); break;
    case ID_FILE_SAVE: save_current(false); break;
    case ID_FILE_SAVE_AS: save_current(true); break;
    case ID_FILE_DISCONNECT: toggle_connection(); break;
    case ID_FILE_EXIT: PostMessageW(h, WM_CLOSE, 0, 0); break;
    case ID_EDIT_COPY: copy_screen(false); break;
    case ID_EDIT_COPY_SCREEN: copy_screen(true); break;
    case ID_EDIT_COPY_IMAGE: copy_image(); break;
    case ID_EDIT_SELECT_ALL: select_all_text(); break;
    case ID_EDIT_PASTE: paste_clipboard(); break;
    case ID_EDIT_PASTE_FIELDS: paste_clipboard(PasteMode::Field); break;
    case ID_EDIT_KEYMAP: edit_keymap(); break;
    case ID_EDIT_SETTINGS: edit_settings(); break;
    case ID_VIEW_ZOOM_100:
    case ID_VIEW_ZOOM_150:
    case ID_VIEW_ZOOM_200:
    case ID_VIEW_ZOOM_IN:
    case ID_VIEW_ZOOM_OUT: {
        double z = id == ID_VIEW_ZOOM_100 ? 1.0 : id == ID_VIEW_ZOOM_150 ? 1.5 : 2.0;
        if (id == ID_VIEW_ZOOM_IN || id == ID_VIEW_ZOOM_OUT) {
            // The next level up, or the one below.
            z = settings().zoom;
            for (double level : kZoomLevels) {
                if (id == ID_VIEW_ZOOM_IN && level > settings().zoom + 0.01) {
                    z = level;
                    break;
                }
                if (id == ID_VIEW_ZOOM_OUT && level < settings().zoom - 0.01) z = level;
            }
        }
        settings().zoom = z;
        size_for_zoom(true);
        std::string error;
        save_placement();
        save_settings(dirs().settings_file(), settings(), error);
        break;
    }
    case ID_VIEW_BURN_OFF:
    case ID_VIEW_BURN_SLOW:
    case ID_VIEW_BURN_FAST:
    case ID_VIEW_BURN_HYPER: set_burn_speed(BurnSpeed(id - ID_VIEW_BURN_OFF)); break;
    case ID_VIEW_BURN_REPLACE: replace_tube(); break;
    case ID_VIEW_OUTPUT_TRAY:
        release_keys();
        show_output_tray(launch_.instance, h, *app_,
                         [this](const std::string& source) { return cur_.p.printer_for(source); });
        return;   // the tray window keeps the focus
    case ID_TERM_ATTN: terminal_key("attn"); break;
    case ID_TERM_SYSRQ: terminal_key("sysrq"); break;
    case ID_TERM_RESET: terminal_key("reset"); break;
    case ID_TERM_SETUP: terminal_key("setup"); break;
    case ID_TERM_POWER_CYCLE: reboot(); break;
    case ID_HELP_ABOUT: release_keys(); about_dialog(h, dirs()); break;
    case ID_HELP_LOG:
    case ID_HELP_FOLDER: {
        // Explorer on the user folder, with the log selected for Show Log.
        release_keys();
        const std::wstring folder = widen(dirs().root());
        const std::wstring args = L"/select,\"" + folder + L"\\em34xxw.log\"";
        if (id == ID_HELP_LOG) ShellExecuteW(h, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
        else ShellExecuteW(h, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        break;
    }
    default: break;
    }
    SetFocus(h);
}

// ---------------------------------------------------------------------------
// Messages

LRESULT Win32Frontend::handle(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_SIZE:
        if (toolbar_) layout();
        return 0;
    case WM_ERASEBKGND: {
        // The bars' background (the flat toolbar is transparent and asks
        // its parent); the picture area paints itself.
        HDC dc = reinterpret_cast<HDC>(wp);
        RECT c, d = display_rect();
        GetClientRect(hwnd, &c);
        const int saved = SaveDC(dc);
        ExcludeClipRect(dc, d.left, d.top, d.right, d.bottom);
        if (dark_) fill(dc, c, kDarkBar);
        else FillRect(dc, &c, GetSysColorBrush(COLOR_BTNFACE));
        RestoreDC(dc, saved);
        return 1;
    }
    case WM_PAINT:
        paint();
        return 0;
    case WM_UAHDRAWMENU:
        if (!dark_) break;
        paint_dark_menu_bar(hwnd, *reinterpret_cast<const UahMenu*>(lp));
        return TRUE;
    case WM_UAHDRAWMENUITEM:
        if (!dark_) break;
        paint_dark_menu_item(hwnd, *reinterpret_cast<const UahDrawMenuItem*>(lp));
        return TRUE;
    case WM_NCPAINT:
    case WM_NCACTIVATE: {
        if (!dark_) break;
        const LRESULT r = DefWindowProcW(hwnd, msg, wp, lp);
        paint_dark_menu_line(hwnd);
        return r;
    }
    case WM_SETTINGCHANGE:
        // Settings > Personalization > Colors: the app mode, light or dark.
        if (toolbar_ && lp && lstrcmpW(reinterpret_cast<LPCWSTR>(lp), L"ImmersiveColorSet") == 0) apply_theme(false);
        break;
    case WM_THEMECHANGED:
    case WM_SYSCOLORCHANGE:   // high contrast on or off, among others
        if (toolbar_) apply_theme(false);
        break;
    case WM_DPICHANGED: {
        dpi_ = HIWORD(wp);
        const RECT* r = reinterpret_cast<const RECT*>(lp);
        build_toolbar_images();
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        layout();
        return 0;
    }
    case WM_APP_DISPLAY:
        display_pending_.store(false);
        dirty_ = true;
        schedule_render();
        return 0;
    case WM_TIMER:
        if (wp == kTimerPaste) {
            paste_next();
        } else if (wp == kTimerRaster) {
            KillTimer(hwnd, kTimerRaster);
            raster_timer_ = false;
            schedule_render();
        } else if (wp == kTimerStatus) {
            if (emu_->quit_requested() || quit_.load()) {
                PostMessageW(hwnd, WM_APP_QUIT, 0, 0);
                return 0;
            }
            handle_trust_requests();   // a prompt that waited for another dialog to close
            update_status();
            burn_tick();
        }
        return 0;
    case WM_APP_TITLE:
        update_title();
        return 0;
    case WM_APP_TRUST:
        handle_trust_requests();
        return 0;
    case WM_APP_HOLD: {
        std::string error;
        app_->host_link().disconnect_station(unsigned(wp), error);
        update_status();
        return 0;
    }
    case WM_APP_STARTUP:
        // No profile on the command line: the startup profile (Settings)
        // when one is set and still exists, else the profile manager,
        // modal over the main window. Cancel leaves the terminal idle.
        if (quit_.load()) return 0;
        // The name is a file name in profiles\ and nothing else (it comes
        // from settings.toml): never a path.
        if (std::string why; !launch_.skip_start_profile && settings().startup_open &&
                             !settings().startup_profile.empty() &&
                             UserDirs::valid_profile_name(settings().startup_profile, why) &&
                             dirs().profile_exists(settings().startup_profile)) {
            open_profile_file(dirs().profile_path(settings().startup_profile));
            SetFocus(hwnd);
        } else {
            command(ID_FILE_PROFILES);
        }
        return 0;
    case WM_APP_QUIT:
        cur_.modified = false;   // asked to end: no questions
        DestroyWindow(hwnd);
        return 0;
    case WM_LBUTTONDOWN: {
        SetFocus(hwnd);
        if (terminal_mouse() && !(wp & MK_SHIFT)) {
            mouse_button(1u, true, lp);
            return 0;
        }
        release_keys();
        const auto snapshot = emu_->with_machine([](Machine& m) { return m.screen_text(); });
        if (selection_.begin(snapshot, selection_area(), short(LOWORD(lp)), short(HIWORD(lp))))
            SetCapture(hwnd);
        RECT d = display_rect();
        InvalidateRect(hwnd, &d, FALSE);
        return 0;
    }
    case WM_MOUSEMOVE:
        if (selection_.dragging()) {
            selection_.drag(selection_area(), short(LOWORD(lp)), short(HIWORD(lp)));
            RECT d = display_rect();
            InvalidateRect(hwnd, &d, FALSE);
            return 0;
        }
        mouse_move(lp);
        return 0;
    case WM_LBUTTONUP:
        if (selection_.dragging()) {
            selection_.drag(selection_area(), short(LOWORD(lp)), short(HIWORD(lp)));
            selection_.finish();
            RECT d = display_rect();
            InvalidateRect(hwnd, &d, FALSE);
            if (GetCapture() == hwnd && !mouse_buttons_) ReleaseCapture();
            return 0;
        }
        mouse_button(1u, false, lp);
        return 0;
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP: {
        const bool down = msg == WM_RBUTTONDOWN;
        if (down ? terminal_mouse() && !(wp & MK_SHIFT) : (mouse_buttons_ & 2u) != 0) {
            mouse_button(2u, down, lp);
            return 0;
        }
        break;   // DefWindowProc: WM_CONTEXTMENU on the release
    }
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
        if (msg == WM_MBUTTONDOWN && !terminal_mouse()) return 0;
        mouse_button(4u, msg == WM_MBUTTONDOWN, lp);
        return 0;
    case WM_MOUSELEAVE:
        tracking_leave_ = false;
        mouse_left();
        return 0;
    case WM_CAPTURECHANGED:
        selection_.finish();
        // Capture taken away with buttons still down (a dialog, Alt+Tab):
        // the terminal must not keep them pressed.
        if (mouse_buttons_ && reinterpret_cast<HWND>(lp) != hwnd_.load()) {
            mouse_buttons_ = 0;
            emu_->with_machine([&](Machine& m) {
                if (PointerSink* p = m.pointer()) p->pointer_event(0, 0, 0);
            });
        }
        return 0;
    case WM_CONTEXTMENU: {
        // Only the terminal display, not its toolbar or status bar.
        // Keyboard context-menu keys belong to the emulated terminal.
        if (reinterpret_cast<HWND>(wp) != hwnd || lp == LPARAM(-1)) break;
        POINT at{short(LOWORD(lp)), short(HIWORD(lp))};
        POINT client = at;
        ScreenToClient(hwnd, &client);
        const RECT d = display_rect();
        if (!PtInRect(&d, client)) break;
        release_keys();
        HMENU popup = CreatePopupMenu();
        if (!popup) return 0;
        AppendMenuW(popup, MF_STRING, ID_EDIT_COPY, L"&Copy\tCtrl+Shift+C");
        AppendMenuW(popup, MF_STRING, ID_EDIT_PASTE, L"&Paste\tCtrl+Shift+V");
        AppendMenuW(popup, MF_STRING, ID_EDIT_PASTE_FIELDS, L"Paste Fields");
        AppendMenuW(popup, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(popup, MF_STRING, ID_EDIT_COPY_SCREEN, L"Copy &Screen");
        AppendMenuW(popup, MF_STRING, ID_EDIT_COPY_IMAGE, L"Copy Screen as &Image");
        AppendMenuW(popup, MF_STRING, ID_EDIT_SELECT_ALL, L"Select &All\tCtrl+Shift+A");
        const UINT chosen = TrackPopupMenu(popup, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                           at.x, at.y, 0, hwnd, nullptr);
        DestroyMenu(popup);
        if (chosen) command(int(chosen));
        return 0;
    }
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
        // Alt+F4 still closes the window; every other key (Alt and F10
        // included) goes to the terminal, so the menu opens by mouse only.
        if (msg == WM_SYSKEYDOWN && wp == VK_F4 && GetKeyState(VK_MENU) < 0) {
            release_keys();
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        key(msg, wp, lp);
        return 0;
    case WM_CHAR:
    case WM_SYSCHAR:
    case WM_DEADCHAR:
    case WM_SYSDEADCHAR:
        return 0;
    case WM_KILLFOCUS:
        release_keys();
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE) release_keys();
        else SetFocus(hwnd);
        return 0;
    case WM_COMMAND:
        command(LOWORD(wp));
        return 0;
    case WM_NOTIFY: {
        NMHDR* n = reinterpret_cast<NMHDR*>(lp);
        if (n->hwndFrom == toolbar_ && n->code == NM_CUSTOMDRAW) {
            // Dark: the bar's background, the buttons' hot and pressed
            // fills and their text in the bar's colours; the theme would
            // draw them light. The toolbar erases itself (this window
            // clips its children, so its own WM_ERASEBKGND never reaches
            // under the bar): the fill is made here, before the items.
            if (!dark_) return CDRF_DODEFAULT;
            NMTBCUSTOMDRAW* cd = reinterpret_cast<NMTBCUSTOMDRAW*>(lp);
            if (cd->nmcd.dwDrawStage == CDDS_PREERASE || cd->nmcd.dwDrawStage == CDDS_PREPAINT) {
                RECT tr;
                GetClientRect(toolbar_, &tr);
                fill(cd->nmcd.hdc, tr, kDarkBar);
                return cd->nmcd.dwDrawStage == CDDS_PREERASE ? CDRF_SKIPDEFAULT : CDRF_NOTIFYITEMDRAW;
            }
            if (cd->nmcd.dwDrawStage != CDDS_ITEMPREPAINT) return CDRF_DODEFAULT;
            const UINT state = cd->nmcd.uItemState;
            if (state & (CDIS_SELECTED | CDIS_CHECKED)) fill(cd->nmcd.hdc, cd->nmcd.rc, kDarkPressed);
            else if (state & CDIS_HOT) fill(cd->nmcd.hdc, cd->nmcd.rc, kDarkHot);
            cd->clrText = (state & CDIS_DISABLED) ? kDarkTextDisabled : kDarkText;
            cd->clrTextHighlight = cd->clrText;
            return TBCDRF_USECDCOLORS | TBCDRF_NOBACKGROUND | TBCDRF_NOEDGES;
        }
        if (n->hwndFrom == status_ && (n->code == NM_CLICK || n->code == NM_DBLCLK)) {
            // A click on "3 new printouts" opens the output tray.
            const NMMOUSE* m = reinterpret_cast<const NMMOUSE*>(lp);
            if (m->dwItemSpec == 1 && !tray_note_.empty()) command(ID_VIEW_OUTPUT_TRAY);
            return 0;
        }
        if (n->code == TTN_GETDISPINFOW && n->hwndFrom != tips_) {
            NMTTDISPINFOW* di = reinterpret_cast<NMTTDISPINFOW*>(lp);
            for (const ToolButton& b : kToolbar)
                if (b.command && UINT_PTR(b.command) == n->idFrom) {
                    di->hinst = launch_.instance;
                    di->lpszText = MAKEINTRESOURCEW(b.text);
                }
            if (n->idFrom == ID_FILE_DISCONNECT && !connected()) {
                di->hinst = launch_.instance;
                di->lpszText = MAKEINTRESOURCEW(IDS_TB_RECONNECT);
            }
            return 0;
        }
        break;
    }
    case WM_DRAWITEM: {
        const DRAWITEMSTRUCT* di = reinterpret_cast<const DRAWITEMSTRUCT*>(lp);
        if (di->hwndItem == status_) {
            if (di->itemID == 2) draw_status_icons(di->hDC);
            return TRUE;
        }
        break;
    }
    case WM_ENTERMENULOOP:
        cancel_paste();
        return 0;
    case WM_INITMENUPOPUP: {
        HMENU m = reinterpret_cast<HMENU>(wp);
        const UINT active = cur_.active ? MF_ENABLED : MF_GRAYED;
        EnableMenuItem(m, ID_FILE_SAVE, MF_BYCOMMAND | active);
        EnableMenuItem(m, ID_FILE_SAVE_AS, MF_BYCOMMAND | active);
        const bool on_line = connected();
        if (GetMenuState(m, ID_FILE_DISCONNECT, MF_BYCOMMAND) != UINT(-1)) {
            ModifyMenuW(m, ID_FILE_DISCONNECT, MF_BYCOMMAND | MF_STRING, ID_FILE_DISCONNECT,
                        on_line ? L"&Disconnect\tCtrl+Shift+D" : L"&Reconnect\tCtrl+Shift+D");
            EnableMenuItem(m, ID_FILE_DISCONNECT, MF_BYCOMMAND | (on_line || cur_.active ? MF_ENABLED : MF_GRAYED));
        }
        const double z = settings().zoom;
        CheckMenuRadioItem(m, ID_VIEW_ZOOM_100, ID_VIEW_ZOOM_200,
                           z >= 2.0 ? ID_VIEW_ZOOM_200 : z >= 1.5 ? ID_VIEW_ZOOM_150 : ID_VIEW_ZOOM_100, MF_BYCOMMAND);
        EnableMenuItem(m, ID_VIEW_ZOOM_IN, MF_BYCOMMAND | (z < 2.0 ? MF_ENABLED : MF_GRAYED));
        EnableMenuItem(m, ID_VIEW_ZOOM_OUT, MF_BYCOMMAND | (z > 1.0 ? MF_ENABLED : MF_GRAYED));
        CheckMenuRadioItem(m, ID_VIEW_BURN_OFF, ID_VIEW_BURN_HYPER, ID_VIEW_BURN_OFF + UINT(settings().burn_in),
                           MF_BYCOMMAND);
        return 0;
    }
    case WM_CLOSE:
        release_keys();
        if (!confirm_discard()) return 0;
        DestroyWindow(hwnd);
        return 0;
    case WM_QUERYENDSESSION:
        // Log-off or shutdown: an unsaved or changed profile is asked about
        // first, as on exit; Cancel stops the session from ending.
        release_keys();
        return confirm_discard() ? TRUE : FALSE;
    case WM_ENDSESSION:
        // Log-off or shutdown: the process may end as soon as this returns,
        // without WM_DESTROY or a clean exit. Write what a clean exit
        // writes: the terminal's battery-backed RAM and setup EEPROM, and
        // the window placement.
        if (wp) {
            std::string error;
            app_->flush_persistent_state(error);   // logs a failure itself
            save_tube_file();
            save_placement();
            save_settings(dirs().settings_file(), settings(), error);
        }
        return 0;
    case WM_DESTROY: {
        save_tube_file();
        save_placement();
        std::string error;
        save_settings(dirs().settings_file(), settings(), error);
        trust_->close();
        KillTimer(hwnd, kTimerStatus);
        KillTimer(hwnd, kTimerRaster);
        cancel_paste();
        hwnd_.store(nullptr);
        PostQuitMessage(0);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool Win32Frontend::run(Application& app, const FrontendOptions& opts, std::string& error) {
    app_ = &app;
    emu_ = &app.emulator();
    model_name_ = app.model().info().name;
    follow_tray();   // the unsaved session's tray until a profile opens
    crt_params_ = opts.crt;
    {
        std::string tube_error;
        if (!load_tube(dirs().tube_file(), tube_, tube_error))
            LOG_WARN("ui", "%s: %s; starting with a new tube", dirs().tube_file().c_str(), tube_error.c_str());
    }
    emu_->with_machine([&](Machine& m) { render_presented(m, fb_); });
    base_w_ = std::max(1, fb_.presented_width());
    base_h_ = std::max(1, fb_.presented_height());

    install_dialog_centring();
    struct Unhook {
        ~Unhook() { remove_dialog_centring(); }
    } unhook;
    if (!create_window(error)) {
        error_box(nullptr, error);
        return false;
    }
    HWND h = hwnd_.load();
    trust_->attach(h);
    {
        auto q = trust_;
        app.host_link().set_tls_trust_handler([q](const telnet::TlsTrustRequest& r) { return q->ask(r); });
    }
    emu_->set_display_callback([this](uint64_t) {
        if (display_pending_.exchange(true)) return;
        HWND w = hwnd_.load();
        if (w) PostMessageW(w, WM_APP_DISPLAY, 0, 0);
    });
    struct Cleanup {
        Application& app;
        Emulator& emu;
        ~Cleanup() {
            emu.set_display_callback(nullptr);
            app.host_link().set_tls_trust_handler(nullptr);
        }
    } cleanup{app, *emu_};

    restore_placement();
    layout();
    update_ui_state();
    ShowWindow(h, settings().window.valid && settings().window.maximized ? SW_SHOWMAXIMIZED : launch_.show);
    UpdateWindow(h);
    SetTimer(h, kTimerStatus, 500, nullptr);
    if (!launch_.profile_path.empty() && !launch_.skip_start_profile) open_profile_file(launch_.profile_path, true);
    else PostMessageW(h, WM_APP_STARTUP, 0, 0);   // once the window has painted

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        HWND main = hwnd_.load();
        if (main && accel_ && TranslateAcceleratorW(main, accel_, &msg)) continue;
        if (output_tray_message(msg)) continue;   // the Output Tray window's keyboard navigation
        // Keys for the main window go straight to it: no WM_CHAR, and no
        // menu activation by Alt / F10.
        if (msg.hwnd == main && msg.message >= WM_KEYFIRST && msg.message <= WM_KEYLAST) {
            DispatchMessageW(&msg);
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (images_) ImageList_Destroy(images_);
    if (status_images_) ImageList_Destroy(status_images_);
    if (font_) DeleteObject(font_);
    images_ = nullptr;
    status_images_ = nullptr;
    font_ = nullptr;
    return true;
}

} // namespace

std::unique_ptr<Frontend> make_win32_frontend(Win32Launch& launch) {
    return std::make_unique<Win32Frontend>(launch);
}

// ---------------------------------------------------------------------------
// Launch

namespace {

// The log levels: "info", or EM34XX_LOG (the same spec as --log, e.g.
// "info,wsc=debug,tn5250=debug") to diagnose input or a host session.
std::string log_spec() {
    wchar_t env[256];
    const DWORD n = GetEnvironmentVariableW(L"EM34XX_LOG", env, DWORD(sizeof env / sizeof env[0]));
    return n > 0 && n < sizeof env / sizeof env[0] ? narrow(env) : std::string("info");
}

} // namespace

bool win32_prepare(Win32Launch& launch) {
    INITCOMMONCONTROLSEX icc;
    icc.dwSize = sizeof icc;
    icc.dwICC = ICC_BAR_CLASSES | ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES | ICC_LINK_CLASS;
    InitCommonControlsEx(&icc);

    // The user folder: %APPDATA%\em34xx, or EM34XX_USER_DIR (portable use, tests).
    std::string root;
    wchar_t env[MAX_PATH * 2];
    const DWORD n = GetEnvironmentVariableW(L"EM34XX_USER_DIR", env, DWORD(sizeof env / sizeof env[0]));
    if (n > 0 && n < sizeof env / sizeof env[0]) {
        root = narrow(env);
    } else {
        const std::string appdata = appdata_folder();
        if (appdata.empty()) {
            error_box(nullptr, "Cannot find the Application Data folder (CSIDL_APPDATA).");
            launch.exit_code = 2;
            return false;
        }
        root = user_dirs_root(appdata);
    }
    launch.dirs = std::make_unique<UserDirs>(root);
    std::string error;
    if (!launch.dirs->ensure(error)) {
        error_box(nullptr, error);
        launch.exit_code = 2;
        return false;
    }
    if (!load_settings(launch.dirs->settings_file(), launch.settings, error)) {
        error_box(nullptr, error + "\n\nDefault settings are used.");
        launch.settings = AppSettings();
    }

    // Command line: an optional .em34xx profile to open and connect.
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; argv && i < argc; ++i) {
        const std::string a = narrow(argv[i]);
        if (launch.profile_path.empty() && !a.empty() && a[0] != '-') launch.profile_path = a;
        else {
            error_box(nullptr, "Unknown command-line argument: " + a +
                                   "\n\nUsage: em34xxw [PROFILE.em34xx]");
        }
    }
    if (argv) LocalFree(argv);

    // The terminal starts as the profile that will be opened describes it
    // (the command-line profile, else the startup profile: model, CRT type,
    // scan lines), else as a new profile would: the first model whose ROM
    // images are there, green, with scan lines. Connecting applies a
    // profile's settings in any case.
    if (runnable_models().empty()) {
        error_box(nullptr, "No terminal model of this build can run yet.");
        launch.exit_code = 2;
        return false;
    }
    Profile start;
    std::string start_name;   // "" = no profile asks for a model
    {
        std::string path = launch.profile_path, why, ignored;   // load errors: reported when it is opened
        if (path.empty() && launch.settings.startup_open && !launch.settings.startup_profile.empty() &&
            UserDirs::valid_profile_name(launch.settings.startup_profile, why) &&
            launch.dirs->profile_exists(launch.settings.startup_profile))
            path = launch.dirs->profile_path(launch.settings.startup_profile);
        if (!path.empty()) {
            if (load_profile(path, start, ignored)) start_name = narrow(std::filesystem::u8path(path).stem().wstring());
            else start = Profile();
        }
    }

    // One complete set of ROM images is enough to start; the other models
    // stay selectable (greyed) until theirs are imported. A profile for a
    // model without its images: say which files, offer to import them, and
    // otherwise start without the profile.
    const std::string roms = launch.dirs->roms();
    // What the profile asks for: its variant, else its model.
    const std::string wanted = start.variant.empty() ? start.model : start.variant;
    StartModel choice = choose_start_model(start_name.empty() ? std::string() : wanted, roms);
    bool declined = false;
    if (choice.wanted_unready) {
        declined = !win32::ensure_model_roms(nullptr, *launch.dirs, *choice.wanted_unready,
                                             "The profile \"" + start_name + "\"", choice.wanted_variant);
        choice = choose_start_model(wanted, roms);
        if (declined) {
            launch.skip_start_profile = true;
            start = Profile();
        }
    }
    // First start (or ROMs gone): the ROM manager, until one model can run.
    if (!choice.model && !declined && win32::rom_manager_dialog(nullptr, *launch.dirs, nullptr, true))
        choice = choose_start_model(start_name.empty() ? std::string() : wanted, roms);
    if (!choice.model) {
        error_box(nullptr, "em34xxw needs the ROM images of at least one terminal model to start. Import them "
                           "when you start em34xxw again.");
        launch.exit_code = 1;
        return false;
    }
    const Model* model = choice.model;
    const ModelVariant& variant = choice.variant ? *choice.variant : model->default_variant();
    const std::string stored_as = model->storage_name(variant);

    // The global keymap, when there is one and it loads.
    launch.keymap_path.clear();
    std::error_code ec;
    if (std::filesystem::exists(std::filesystem::u8path(launch.dirs->keymap_file()), ec)) {
        std::string text;
        KeymapFile file;
        if (read_text_file(launch.dirs->keymap_file(), text, error) &&
            parse_keymap_file(text, launch.dirs->keymap_file(), file, error))
            launch.keymap_path = launch.dirs->keymap_file();
        else
            error_box(nullptr, error + "\n\nThe default (PCOMM) keymap is used.");
    }

    launch.args = {"em34xxw",
                   "--model",
                   // The profile's variant when it can run, else the first
                   // variant that can.
                   variant.id,
                   "--rom-dir",
                   runtime_path(launch.dirs->roms()),
                   "--keymap",
                   launch.keymap_path.empty() ? std::string("pcomm") : runtime_path(launch.keymap_path),
                   "--nvram",
                   runtime_path(launch.dirs->nvram_file(stored_as)),
                   // The setup EEPROM (monitor alignment values) is kept too.
                   "--eeprom",
                   runtime_path(launch.dirs->eeprom_file(stored_as)),
                   // An end-user build keeps running on an access the model does
                   // not decode (the default, stop, is for the debugger).
                   "--unmapped",
                   "log",
                   "--log",
                   log_spec(),
                   "--log-file",
                   runtime_path(launch.dirs->root() + "\\em34xxw.log")};
    if (!start.crt) launch.args.push_back("--no-crt");
    if (!launch.settings.sound) launch.args.push_back("--no-sound");
    if (start.model == model->info().name && !start.phosphor.empty() && variant.phosphor(start.phosphor)) {
        launch.args.push_back("--phosphor");
        launch.args.push_back(start.phosphor);
    }
    return true;
}

int win32_run(Application& app, Win32Launch& launch) {
    std::vector<char*> argv;
    for (std::string& a : launch.args) argv.push_back(&a[0]);
    argv.push_back(nullptr);
    app.enable_output_tray();   // the printer on the port, its jobs in the profile's tray
    if (!app.start(int(launch.args.size()), argv.data())) {
        if (!app.last_error().empty()) error_box(nullptr, app.last_error());
        return app.exit_code();
    }
    return app.run();
}

} // namespace em34xx
