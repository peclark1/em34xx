// SPDX-License-Identifier: GPL-3.0-or-later
// em34xx-qt driven end to end on Qt's offscreen platform: the real launch
// (qt_prepare), Application and window, with a script of steps played from a
// timer (which also runs inside modal dialogs). Each step waits for a window
// or dialog, checks it, optionally saves a screenshot, and acts on it as a
// user would (clicks a button by its text, fills a field).
//
//   em34xx_qt_gui_test SCENARIO ROM_DIR [SHOT_DIR]
//
// Scenarios: first-start, profiles, keymap, foreign, trust, placement, burn-in,
// output-tray (trust needs
// the openssl command; without it the test is skipped, exit code 77). ROM_DIR holds the ROM
// images (roms/, never committed); the test makes its own user folder
// (EM34XX_USER_DIR) in a temporary directory. SHOT_DIR, when given, gets a
// PNG of every screen a step names. See docs/frontend-qt.md, "Testing".
#include "app/application.hpp"
#include "frontend/qt/qt_frontend.hpp"
#include "input/host_keymap.hpp"
#include "tray/output_tray.hpp"

#include <QAbstractButton>
#include <QApplication>
#include <QClipboard>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QLabel>
#include <QLineEdit>
#include <QTabBar>
#include <QListWidget>
#include <QMainWindow>
#include <QMenu>
#include <QMenuBar>
#include <QPalette>
#include <QKeyEvent>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScreen>
#include <QStatusBar>
#include <QTextDocument>
#include <QTimer>
#include <QToolBar>
#include <QTreeWidget>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#include <mutex>
#include <thread>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

std::string g_shots;
std::vector<pid_t> g_children;   // helper servers, ended at the end
int g_failures = 0;

void fail(const std::string& what) {
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++g_failures;
}

QString plain(QString s) { return s.remove(QLatin1Char('&')); }

// The visible top-level window titled `title` (a dialog, a message box or
// the main window); "" = the active modal widget.
QWidget* window_titled(const std::string& title) {
    if (title.empty()) return QApplication::activeModalWidget();
    for (QWidget* w : QApplication::topLevelWidgets())
        if (w->isVisible() && w->windowTitle() == QString::fromStdString(title)) return w;
    return nullptr;
}

QMainWindow* main_window() {
    for (QWidget* w : QApplication::topLevelWidgets())
        if (auto* m = qobject_cast<QMainWindow*>(w); m && m->isVisible()) return m;
    return nullptr;
}

// A message box whose text contains `part`.
QMessageBox* message_box(const std::string& part) {
    for (QWidget* w : QApplication::topLevelWidgets())
        if (auto* b = qobject_cast<QMessageBox*>(w); b && b->isVisible() && b->text().contains(QString::fromStdString(part)))
            return b;
    return nullptr;
}

bool click(QWidget* in, const std::string& text) {
    for (QAbstractButton* b : in->findChildren<QAbstractButton*>())
        if (plain(b->text()) == QString::fromStdString(text) && b->isVisible()) {
            if (!b->isEnabled()) {
                fail("button \"" + text + "\" is disabled");
                return false;
            }
            // Queued: a click that opens a modal dialog must not run inside
            // the script's tick (the dialog's own loop runs the next ticks).
            QMetaObject::invokeMethod(b, [b] { b->click(); }, Qt::QueuedConnection);
            return true;
        }
    fail("no button \"" + text + "\" in \"" + in->windowTitle().toStdString() + "\"");
    return false;
}

// A menu command of the main window by its menu and item text.
bool trigger(const std::string& menu, const std::string& item) {
    QMainWindow* w = main_window();
    if (!w) return false;
    for (QAction* m : w->menuBar()->actions()) {
        if (plain(m->text()) != QString::fromStdString(menu)) continue;
        std::vector<QMenu*> menus{m->menu()};
        while (!menus.empty()) {
            QMenu* cur = menus.back();
            menus.pop_back();
            Q_EMIT cur->aboutToShow();
            for (QAction* a : cur->actions()) {
                if (a->menu()) menus.push_back(a->menu());
                else if (plain(a->text()) == QString::fromStdString(item)) {
                    QMetaObject::invokeMethod(a, [a] { a->trigger(); }, Qt::QueuedConnection);
                    return true;
                }
            }
        }
    }
    fail("no menu item " + menu + " > " + item);
    return false;
}

// A toolbar command of the main window by its text.
bool toolbar(const std::string& text) {
    QMainWindow* w = main_window();
    QToolBar* bar = w ? w->findChild<QToolBar*>() : nullptr;
    if (!bar) return false;
    for (QAction* a : bar->actions())
        if (plain(a->text()) == QString::fromStdString(text)) {
            QMetaObject::invokeMethod(a, [a] { a->trigger(); }, Qt::QueuedConnection);
            return true;
        }
    fail("no toolbar command " + text);
    return false;
}

// Whether the toolbar's Save glyph and the first session's lock in the status
// bar (open: no TLS) are the light or the dark drawings (qt_util.cpp glyph()).
QPalette g_light_palette;

QImage argb(const QPixmap& p) { return p.toImage().convertToFormat(QImage::Format_ARGB32_Premultiplied); }

// The light or dark drawings of a glyph, as a plain icon of the PNGs.
QIcon glyph_pngs(const std::string& name, bool dark) {
    QIcon icon;
    for (int n : {16, 24, 32, 48})
        icon.addFile(QStringLiteral(":/glyphs/%1%2-%3.png")
                         .arg(QString::fromStdString(name), dark ? QStringLiteral("-dark") : QString())
                         .arg(n),
                     QSize(n, n));
    return icon;
}

bool glyphs_are(bool dark) {
    QMainWindow* w = main_window();
    QToolBar* bar = w ? w->findChild<QToolBar*>() : nullptr;
    if (!bar) return false;
    // The toolbar glyph at each ratio its drawings are made for: the PNG
    // of that many device pixels, unscaled, whatever the screens' ratio
    // (run under QT_SCALE_FACTOR=2 as well as at 1).
    bool tool_ok = false;
    for (QAction* a : bar->actions())
        if (plain(a->text()) == QStringLiteral("Save")) {
            tool_ok = true;
            for (qreal scale : {1.0, 1.5, 2.0, 3.0}) {
                const int px = qRound(16 * scale);
                const QPixmap pm = a->icon().pixmap(QSize(16, 16), scale);
                const QImage want(QStringLiteral(":/glyphs/save%1-%2.png")
                                      .arg(dark ? QStringLiteral("-dark") : QString())
                                      .arg(px));
                if (pm.size() != QSize(px, px) || pm.devicePixelRatio() != scale ||
                    argb(pm) != want.convertToFormat(QImage::Format_ARGB32_Premultiplied))
                    tool_ok = false;
            }
        }
    // The status glyphs are pixmaps at the text height, 16 to 32 px; the
    // lock is the second of a session's two.
    std::vector<QLabel*> icons;
    for (QLabel* l : w->statusBar()->findChildren<QLabel*>())
        if (!l->pixmap().isNull()) icons.push_back(l);
    if (icons.size() < 2) return false;
    const QPixmap shown = icons[1]->pixmap();
    const QSize size = shown.deviceIndependentSize().toSize();
    const bool lock_ok = argb(shown) == argb(glyph_pngs("lock-open", dark).pixmap(size, shown.devicePixelRatio()));
    return tool_ok && lock_ok;
}

// The status bar's session indicators: the tooltips of the visible orbs.
std::vector<std::string> session_tips() {
    std::vector<std::string> out;
    QMainWindow* w = main_window();
    if (!w) return out;
    for (QLabel* l : w->statusBar()->findChildren<QLabel*>()) {
        // The tip is rich text (plain_tip): back to its plain lines.
        QTextDocument doc;
        doc.setHtml(l->toolTip());
        const QString tip = doc.toPlainText();
        if (l->isVisibleTo(w) && tip.startsWith(QStringLiteral("Session"))) out.push_back(tip.toStdString());
    }
    return out;   // an orb and a lock per session, the same tip
}

// A key on the terminal screen, pressed or released, by its XKB keycode as
// a desktop keyboard reports it (the screen reads nativeScanCode()).
void key_event(bool down, quint32 xkb, Qt::Key key, const QString& text = QString()) {
    QMainWindow* w = main_window();
    QWidget* screen = w ? w->centralWidget() : nullptr;
    if (!screen) return;
    QKeyEvent e(down ? QEvent::KeyPress : QEvent::KeyRelease, key, Qt::NoModifier, xkb, 0, 0, text);
    QApplication::sendEvent(screen, &e);
}

// A TN3270 host on 127.0.0.1 for the tn3270 scenario: it negotiates
// TERMINAL-TYPE, BINARY and EOR [RFC 1576], writes a screen with one
// unprotected field, and records what each connection sends. close()
// ends the current connection; the next one is accepted as the first was.
class FakeTn3270Host {
public:
    static constexpr uint8_t IAC = 255, DONT = 254, DO = 253, WONT = 252, WILL = 251, SB = 250, SE = 240,
                             EOR = 239, TTYPE = 24, BINARY = 0, OPT_EOR = 25;

    bool start() {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0) return false;
        int one = 1;
        ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        if (::bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ::listen(fd_, 4) != 0) return false;
        socklen_t len = sizeof a;
        ::getsockname(fd_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
        thread_ = std::thread([this] { run(); });
        return true;
    }
    ~FakeTn3270Host() { stop(); }
    void stop() {
        if (!thread_.joinable()) return;
        stop_ = true;
        ::shutdown(fd_, SHUT_RDWR);
        close();
        if (thread_.joinable()) thread_.join();
        ::close(fd_);
    }
    int port() const { return port_; }
    // Connections accepted so far, and whether connection `n` (from 1)
    // has sent `bytes`.
    int connections() {
        std::lock_guard<std::mutex> g(mu_);
        return int(received_.size());
    }
    bool received(int n, const std::vector<uint8_t>& bytes) {
        std::lock_guard<std::mutex> g(mu_);
        if (n < 1 || size_t(n) > received_.size()) return false;
        const std::vector<uint8_t>& r = received_[size_t(n - 1)];
        return std::search(r.begin(), r.end(), bytes.begin(), bytes.end()) != r.end();
    }
    void close() {
        std::lock_guard<std::mutex> g(mu_);
        if (conn_ >= 0) ::shutdown(conn_, SHUT_RDWR);
    }

private:
    void send(int c, const std::vector<uint8_t>& b) { (void)::send(c, b.data(), b.size(), MSG_NOSIGNAL); }
    void run() {
        while (!stop_) {
            const int c = ::accept(fd_, nullptr, nullptr);
            if (c < 0) return;
            {
                std::lock_guard<std::mutex> g(mu_);
                conn_ = c;
                received_.emplace_back();
            }
            send(c, {IAC, DO, TTYPE, IAC, SB, TTYPE, 1, IAC, SE, IAC, DO, BINARY, IAC, WILL, BINARY, IAC, DO,
                     OPT_EOR, IAC, WILL, OPT_EOR});
            bool wrote = false;
            uint8_t buf[512];
            for (;;) {
                const ssize_t n = ::recv(c, buf, sizeof buf, 0);
                if (n <= 0) break;
                bool named = false;
                {
                    std::lock_guard<std::mutex> g(mu_);
                    std::vector<uint8_t>& r = received_.back();
                    r.insert(r.end(), buf, buf + n);
                    const std::vector<uint8_t> is{IAC, SB, TTYPE, 0};
                    named = std::search(r.begin(), r.end(), is.begin(), is.end()) != r.end();
                }
                if (named && !wrote) {
                    // Erase/Write, WCC (restore the keyboard), a title at 0,
                    // then an unprotected field with the cursor in it.
                    // "TN3270" in EBCDIC.
                    send(c, {0xF5, 0x02, 0x1D, 0x60, 0xE3, 0xD5, 0xF3, 0xF2, 0xF7, 0xF0, 0x1D, 0x40, 0x13, IAC, EOR});
                    wrote = true;
                }
            }
            std::lock_guard<std::mutex> g(mu_);
            ::close(c);
            conn_ = -1;
        }
    }

    int fd_ = -1;
    int port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread thread_;
    std::mutex mu_;
    int conn_ = -1;
    std::vector<std::vector<uint8_t>> received_;
};

// A message box's button, queued like click().
void press(QMessageBox* b, QMessageBox::StandardButton which) {
    QAbstractButton* button = b->button(which);
    QMetaObject::invokeMethod(button, [button] { button->click(); }, Qt::QueuedConnection);
}

void shot(QWidget* w, const std::string& name) {
    if (g_shots.empty() || !w) return;
    const std::string path = g_shots + "/" + name + ".png";
    if (!w->grab().save(QString::fromStdString(path))) fail("cannot save " + path);
}

QLineEdit* edit_after_label(QWidget* in, int index) {
    const QList<QLineEdit*> edits = in->findChildren<QLineEdit*>();
    return index < edits.size() ? edits[index] : nullptr;
}

// --- the script ---------------------------------------------------------------

struct Step {
    std::string what;
    std::function<bool()> run;   // true: done, go to the next step
    int timeout_ms = 20000;
};

class Script {
public:
    explicit Script(std::vector<Step> steps) : steps_(std::move(steps)) {}

    void start() {
        started_ = std::chrono::steady_clock::now();
        QObject::connect(&timer_, &QTimer::timeout, [this] { tick(); });
        timer_.start(100);
    }
    bool finished() const { return next_ >= steps_.size(); }

private:
    void tick() {
        if (busy_ || finished()) return;
        Step& s = steps_[next_];
        busy_ = true;   // a step's click may open a modal dialog: ticks run inside it
        const bool done = s.run();
        busy_ = false;
        const auto now = std::chrono::steady_clock::now();
        if (done) {
            std::fprintf(stderr, "ok: %s\n", s.what.c_str());
            ++next_;
            started_ = now;
            return;
        }
        if (now - started_ > std::chrono::milliseconds(s.timeout_ms)) {
            fail("timed out: " + s.what);
            // Leave without questions.
            next_ = steps_.size();
            std::raise(SIGTERM);
        }
    }

    std::vector<Step> steps_;
    size_t next_ = 0;
    bool busy_ = false;
    QTimer timer_;
    std::chrono::steady_clock::time_point started_;
};

// Waits `ms` (counted from the first call).
std::function<bool()> wait_ms(int ms) {
    auto t0 = std::make_shared<std::chrono::steady_clock::time_point>();
    return [t0, ms] {
        const auto now = std::chrono::steady_clock::now();
        if (*t0 == std::chrono::steady_clock::time_point()) *t0 = now;
        return now - *t0 >= std::chrono::milliseconds(ms);
    };
}

// Steps that press a key, hold it long enough for the terminal to scan it,
// and let it go.
std::vector<Step> key_steps(const std::string& what, quint32 xkb, Qt::Key key, const QString& text = QString()) {
    return {{"press " + what,
             [=] {
                 key_event(true, xkb, key, text);
                 return true;
             }},
            {"hold " + what, wait_ms(300)},
            {"release " + what,
             [=] {
                 key_event(false, xkb, key, text);
                 return true;
             }},
            {"after " + what, wait_ms(300)}};
}

void copy_roms(const std::string& from, const fs::path& to, const std::vector<std::string>& files) {
    fs::create_directories(to);
    for (const std::string& f : files) fs::copy_file(fs::path(from) / f, to / f, fs::copy_options::overwrite_existing);
}

std::string read_file(const fs::path& p) {
    std::ifstream in(p);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

std::string status_text() {
    QMainWindow* w = main_window();
    if (!w) return {};
    for (QLabel* l : w->statusBar()->findChildren<QLabel*>())
        if (l->text().startsWith(QStringLiteral("Profile:")) || l->text() == QStringLiteral("No profile"))
            return l->text().toStdString();
    return {};
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s SCENARIO ROM_DIR [SHOT_DIR]\n", argv[0]);
        return 2;
    }
    const std::string scenario = argv[1], roms = argv[2];
    if (argc > 3) {
        g_shots = argv[3];
        fs::create_directories(g_shots);
    }
    const fs::path user = fs::temp_directory_path() / ("em34xx-qt-test-" + std::to_string(::getpid()));
    fs::remove_all(user);
    fs::create_directories(user);
    ::setenv("EM34XX_USER_DIR", user.c_str(), 1);
    // The file association writes below XDG_DATA_HOME and XDG_CONFIG_HOME:
    // never the user's own.
    ::setenv("XDG_DATA_HOME", (user / "xdg-data").c_str(), 1);
    ::setenv("XDG_CONFIG_HOME", (user / "xdg-config").c_str(), 1);
    ::setenv("QT_QPA_PLATFORM", "offscreen", 1);
    const std::vector<std::string> rom3477 = {"95f4171.bin", "95f4172.bin"};

    std::vector<Step> steps;
    std::vector<std::string> args = {"em34xx-qt"};
    int want_exit = 0;
    std::function<void()> after;   // checks once the program has ended

    if (scenario == "first-start") {
        // No ROM images: the ROM manager opens before any window and says
        // none were found; closing it with none ends the program.
        want_exit = 1;
        steps = {
            {"ROM dialog at first start",
             [] {
                 QWidget* d = window_titled("ROM Images");
                 if (!d) return false;
                 bool says = false;
                 for (QLabel* l : d->findChildren<QLabel*>())
                     says = says || l->text().contains(QStringLiteral("No ROM images found"));
                 if (!says) fail("the first-start ROM dialog does not say that no ROM images were found");
                 shot(d, "first-start-roms");
                 return click(d, "Close");
             }},
            {"error box: ROM images needed",
             [] {
                 QMessageBox* b = message_box("needs the ROM images");
                 if (!b) return false;
                 shot(b, "first-start-error");
                 b->accept();
                 return true;
             }},
        };
    } else if (scenario == "profiles") {
        copy_roms(roms, user / "roms", rom3477);
        steps = {
            {"profile manager at start",
             [] {
                 QWidget* d = window_titled("Connect to Profile");
                 if (!d || !main_window()) return false;
                 shot(main_window(), "main-idle");
                 shot(d, "profile-manager-empty");
                 return click(d, "New...");
             }},
            {"name prompt",
             [] {
                 QWidget* d = window_titled("New Profile");
                 if (!d) return false;
                 edit_after_label(d, 0)->setText(QStringLiteral("Local test"));
                 shot(d, "name-prompt");
                 return click(d, "OK");
             }},
            {"profile editor",
             [] {
                 QWidget* d = window_titled("New Profile: Local test");
                 if (!d) return false;
                 // Host, port, device of the session tab shown (session 1).
                 const QList<QLineEdit*> e = d->findChildren<QLineEdit*>();
                 auto* tabs = d->findChild<QTabBar*>();
                 // The 3477: a display and a display or printer.
                 if (!tabs || tabs->count() != 2) fail("the 3477's profile editor does not have two session tabs");
                 if (e.size() < 3) {
                     fail("the profile editor has too few fields");
                     return true;
                 }
                 e[0]->setText(QStringLiteral("127.0.0.1"));
                 e[1]->setText(QStringLiteral("9"));   // discard: nothing listens, the session retries
                 // Use TLS on session 1 swaps 23 and 992 only; 9 stays.
                 shot(d, "profile-editor");
                 // TLS Settings follows Use TLS, session by session, host or not.
                 QCheckBox* tls = nullptr;
                 QPushButton* tls_settings = nullptr;
                 for (QCheckBox* b : d->findChildren<QCheckBox*>())
                     if (b->text().contains(QStringLiteral("TLS"))) tls = b;
                 for (QPushButton* b : d->findChildren<QPushButton*>())
                     if (b->text().contains(QStringLiteral("TLS "))) tls_settings = b;
                 if (!tls || !tls_settings) {
                     fail("the profile editor has no TLS controls");
                     return true;
                 }
                 if (tls_settings->isEnabled()) fail("TLS Settings is enabled without TLS");
                 e[0]->clear();
                 tls->setChecked(true);
                 if (!tls_settings->isEnabled()) fail("Use TLS does not enable TLS Settings");
                 e[0]->setText(QStringLiteral("127.0.0.1"));
                 tabs->setCurrentIndex(1);
                 if (tls_settings->isEnabled()) fail("session 1's TLS enables session 2's TLS Settings");
                 tabs->setCurrentIndex(0);
                 if (!tls_settings->isEnabled()) fail("session 1 lost its TLS Settings");
                 tls->setChecked(false);
                 // TWX1 carries the whole cable: one host and port, no tabs.
                 QComboBox* protocol = nullptr;
                 for (QComboBox* c : d->findChildren<QComboBox*>())
                     if (c->findText(QStringLiteral("TWX1")) >= 0) protocol = c;
                 if (!protocol || protocol->currentText() != QStringLiteral("TN5250")) {
                     fail("the 3477 does not start on TN5250 with TWX1 on offer");
                     return true;
                 }
                 QPushButton* printer = nullptr;
                 for (QPushButton* b : d->findChildren<QPushButton*>())
                     if (b->text().contains(QStringLiteral("rinter Settings"))) printer = b;
                 e[1]->setText(QStringLiteral("23"));
                 tabs->setCurrentIndex(1);
                 protocol->setCurrentText(QStringLiteral("TWX1"));
                 if (tabs->isVisible()) fail("TWX1 shows session tabs");
                 if (e[0]->text() != QStringLiteral("127.0.0.1") || e[1]->text() != QStringLiteral("5251"))
                     fail("TWX1 shows " + e[0]->text().toStdString() + ":" + e[1]->text().toStdString());
                 if (e[2]->isVisible()) fail("TWX1 shows a device name");
                 if (!printer || !printer->isEnabled()) fail("TWX1 has no printer settings");
                 if (tls_settings->isVisible()) fail("TWX1 shows TLS Settings");
                 return true;
             }},
            {"TWX1 in the profile editor",
             [] {
                 QWidget* d = window_titled("New Profile: Local test");
                 if (!d) return false;
                 shot(d, "profile-editor-twx1");   // a step later: laid out without the tabs
                 const QList<QLineEdit*> e = d->findChildren<QLineEdit*>();
                 auto* tabs = d->findChild<QTabBar*>();
                 for (QComboBox* c : d->findChildren<QComboBox*>())
                     if (c->findText(QStringLiteral("TWX1")) >= 0) c->setCurrentText(QStringLiteral("TN5250"));
                 if (!tabs->isVisible() || tabs->count() != 2 || tabs->currentIndex() != 0)
                     fail("TN5250 does not bring the session tabs back");
                 if (e[1]->text() != QStringLiteral("23")) fail("TN5250's port is " + e[1]->text().toStdString());
                 e[1]->setText(QStringLiteral("9"));
                 return click(d, "Save");
             }},
            {"profile listed, edit TLS settings",
             [] {
                 QWidget* d = window_titled("Connect to Profile");
                 if (!d) return false;
                 auto* list = d->findChild<QListWidget*>();
                 if (!list || list->count() != 1 || list->item(0)->text() != QStringLiteral("Local test"))
                     fail("the new profile is not listed");
                 shot(d, "profile-manager");
                 return click(d, "Copy");
             }},
            {"copy listed",
             [] {
                 QWidget* d = window_titled("Connect to Profile");
                 auto* list = d ? d->findChild<QListWidget*>() : nullptr;
                 if (!list || list->count() != 2) return false;
                 if (list->item(1)->text() != QStringLiteral("Local test (copy)")) fail("copy has the wrong name");
                 return click(d, "Delete");
             }},
            {"delete asks",
             [] {
                 QMessageBox* b = message_box("Delete the profile");
                 if (!b) return false;
                 press(b, QMessageBox::Yes);
                 return true;
             }},
            {"connect",
             [] {
                 QWidget* d = window_titled("Connect to Profile");
                 auto* list = d ? d->findChild<QListWidget*>() : nullptr;
                 if (!list || list->count() != 1) return false;
                 list->setCurrentRow(0);
                 return click(d, "Connect");
             }},
            {"connected: title and status bar",
             [] {
                 QMainWindow* w = main_window();
                 if (!w || QApplication::activeModalWidget()) return false;
                 if (!w->windowTitle().startsWith(QStringLiteral("Local test - IBM 3477"))) return false;
                 if (status_text() != "Profile: Local test") fail("status bar: " + status_text());
                 return true;
             }},
            {"light glyphs", [] { return glyphs_are(false); }},
            {"dark palette",
             [] {
                 g_light_palette = QApplication::palette();
                 QPalette dark(QColor(53, 53, 53));   // Window, and the rest derived from it
                 dark.setColor(QPalette::WindowText, Qt::white);
                 QApplication::setPalette(dark);
                 return true;
             }},
            {"dark glyphs",
             [] {
                 if (!glyphs_are(true)) fail("the dark palette did not bring the dark glyphs");
                 shot(main_window(), "main-dark");
                 QApplication::setPalette(g_light_palette);
                 return true;
             }},
            {"light glyphs again",
             [] {
                 if (!glyphs_are(false)) fail("the light palette did not bring the light glyphs back");
                 return true;
             }},
            {"POST runs", wait_ms(4000)},
            {"main window shot",
             [] {
                 shot(main_window(), "main-connected");
                 return trigger("Edit", "Connection Settings...");
             }},
            {"connection settings",
             [] {
                 QWidget* d = window_titled("Connection Settings: Local test");
                 if (!d) return false;
                 const QList<QLineEdit*> e = d->findChildren<QLineEdit*>();
                 auto* tabs = d->findChild<QTabBar*>();
                 if (!tabs || tabs->count() < 2) {
                     fail("no session 2 tab");
                     return true;
                 }
                 // The 3477 has no pointing-device port: no mouse to plug in.
                 QCheckBox* mouse = nullptr;
                 for (QCheckBox* b : d->findChildren<QCheckBox*>())
                     if (b->text().contains(QStringLiteral("mouse support"))) mouse = b;
                 if (!mouse) fail("no mouse box");
                 else if (mouse->isEnabled() || mouse->isChecked()) fail("the 3477 offers a mouse");
                 tabs->setCurrentIndex(1);
                 e[0]->setText(QStringLiteral("127.0.0.2"));   // session 2 host
                 tabs->setCurrentIndex(0);                       // stored on leaving the tab
                 shot(d, "connection-settings");
                 return click(d, "OK");
             }},
            {"modified: asterisk",
             [] {
                 if (QApplication::activeModalWidget()) return false;
                 // Shown once the sessions have reconnected, which may take a moment.
                 if (status_text() != "Profile: Local test*") return false;
                 return trigger("File", "Save");
             }},
            {"saved",
             [] {
                 if (status_text() != "Profile: Local test") return false;
                 return trigger("Edit", "Settings...");
             }},
            {"settings",
             [] {
                 QWidget* d = window_titled("Settings");
                 if (!d) return false;
                 shot(d, "settings");
                 // The sound is on by default; turn it off.
                 QCheckBox* sound = nullptr;
                 for (QCheckBox* c : d->findChildren<QCheckBox*>())
                     if (c->text().contains(QStringLiteral("sound"))) sound = c;
                 if (!sound) fail("Settings has no sound check box");
                 else if (!sound->isChecked()) fail("the sound is not on by default");
                 else sound->setChecked(false);
                 return click(d, "OK");
             }},
            {"keymap", [] { return trigger("Edit", "Keymap..."); }},
            {"keymap dialog",
             [] {
                 QWidget* d = window_titled("Keymap");
                 if (!d) return false;
                 // A new keymap is the default layout with no changes of its own.
                 auto* layout = d->findChild<QComboBox*>();
                 if (!layout || layout->count() < 5) fail("the layout choice lists too few keymaps");
                 else if (layout->currentText() != QStringLiteral("IBM Personal Communications"))
                     fail("the layout is not PCOMM: " + layout->currentText().toStdString());
                 auto* list = d->findChild<QTreeWidget*>();
                 if (!list) fail("no list of changes");
                 else if (list->topLevelItemCount() != 0) fail("a new keymap lists changes of its own");
                 shot(d, "keymap");
                 return click(d, "Add...");
             }},
            {"key mapping: capture Ctrl+F5",
             [] {
                 QWidget* d = window_titled("Key Mapping");
                 if (!d) return false;
                 // The capture box: the first focusable frame. F5 is evdev
                 // code 63, XKB keycode 71.
                 QWidget* capture = d->findChild<QWidget*>(QStringLiteral("capture"));
                 if (!capture) {
                     fail("no key capture box");
                     return true;
                 }
                 QKeyEvent press(QEvent::KeyPress, Qt::Key_F5, Qt::ControlModifier, 71, 0, 0);
                 QApplication::sendEvent(capture, &press);
                 auto* host = d->findChildren<QComboBox*>().value(0);
                 if (!host || host->currentText() != QStringLiteral("F5"))
                     fail("captured key: " + (host ? host->currentText().toStdString() : std::string("?")));
                 bool ctrl = false;
                 for (QCheckBox* c : d->findChildren<QCheckBox*>())
                     if (plain(c->text()) == QStringLiteral("Ctrl")) ctrl = c->isChecked();
                 if (!ctrl) fail("Ctrl was not captured");
                 shot(d, "key-mapping");
                 return click(d, "Cancel");
             }},
            {"keymap OK writes keymap.toml",
             [] {
                 QWidget* d = window_titled("Keymap");
                 return d && click(d, "OK");
             }},
            {"about", [] { return trigger("Help", "About..."); }},
            {"about dialog",
             [] {
                 QWidget* d = window_titled("About em34xx");
                 if (!d) return false;
                 bool notices = false;
                 for (QPlainTextEdit* t : d->findChildren<QPlainTextEdit*>())
                     notices = notices || t->toPlainText().contains(QStringLiteral("toml++"));
                 if (!notices) fail("About shows no third-party notices");
                 shot(d, "about");
                 return click(d, "OK");
             }},
            {"roms", [] { return trigger("Edit", "Settings..."); }},
            {"settings > ROM images",
             [] {
                 QWidget* d = window_titled("Settings");
                 return d && click(d, "ROM Images...");
             }},
            {"ROM dialog",
             [] {
                 QWidget* d = window_titled("ROM Images");
                 if (!d) return false;
                 shot(d, "roms");
                 click(d, "Close");
                 return true;
             }},
            {"settings > file association",
             [] {
                 QWidget* d = window_titled("Settings");
                 return d && !QApplication::activeModalWidget()->inherits("QMessageBox") &&
                        QApplication::activeModalWidget() == d && click(d, "Open .em34xx files with em34xx-qt...");
             }},
            {"file association asks",
             [] {
                 QMessageBox* b = message_box("Open .em34xx profile files");
                 if (!b) return false;
                 press(b, QMessageBox::Yes);
                 return true;
             }},
            {"file association done",
             [] {
                 QMessageBox* b = message_box(".em34xx files now open");
                 if (!b) return false;
                 press(b, QMessageBox::Ok);
                 return true;
             }},
            {"settings closed",
             [] {
                 QWidget* d = window_titled("Settings");
                 return d && QApplication::activeModalWidget() == d && click(d, "Cancel");
             }},
            {"zoom 2x", [] { return trigger("View", "2x"); }},
            {"zoom shot",
             [] {
                 shot(main_window(), "main-zoom2");
                 return trigger("View", "1x");
             }},
            {"disconnect", [] { return trigger("File", "Disconnect"); }},
            {"reconnect offered",
             [] {
                 QMainWindow* w = main_window();
                 for (QAction* a : w->findChild<QToolBar*>()->actions())
                     if (a->toolTip() == QStringLiteral("Reconnect")) return true;
                 return false;
             }},
            {"exit", [] { return trigger("File", "Exit"); }},
        };
        after = [user] {
            if (!fs::exists(user / "profiles" / "Local test.em34xx")) fail("the profile was not saved");
            else if (read_file(user / "profiles" / "Local test.em34xx").find("127.0.0.2") == std::string::npos)
                fail("the saved profile lacks the edited session 2");
            if (fs::exists(user / "profiles" / "Local test (copy).em34xx")) fail("the deleted copy is still there");
            if (!fs::exists(user / "3477.nvram")) fail("no 3477.nvram written");
            const std::string desktop = read_file(user / "xdg-data" / "applications" / "em34xx.desktop");
            if (desktop.find("MimeType=application/x-em34xx-profile;") == std::string::npos ||
                desktop.find("em34xx_qt_gui_test\" %f") == std::string::npos)
                fail("the desktop entry does not open profiles with this executable:\n" + desktop);
            if (!fs::exists(user / "xdg-data" / "mime" / "packages" / "em34xx.xml")) fail("no file type written");
            if (!fs::exists(user / "keymap.toml")) fail("no keymap.toml written");
            else if (read_file(user / "keymap.toml").find("base = \"pcomm\"") == std::string::npos)
                fail("keymap.toml is not based on pcomm:\n" + read_file(user / "keymap.toml"));
            if (read_file(user / "settings.toml").find("[window]") == std::string::npos)
                fail("settings.toml has no window placement");
            if (read_file(user / "settings.toml").find("enabled = false") == std::string::npos)
                fail("settings.toml does not keep the sound switched off");
        };
    } else if (scenario == "keymap") {
        // The keymap editor's Layout choice: keymaps saved in full by the
        // editors before layouts (base "positional" plus every rule of a
        // built-in map) open as that layout plus the rules they changed; a
        // change of layout keeps the user's changes; Restore Defaults leaves
        // PCOMM with none; OK writes base plus changes, Cancel writes nothing.
        copy_roms(roms, user / "roms", rom3477);
        const fs::path keymap = user / "keymap.toml";
        const auto write_keymap = [keymap](const em34xx::KeymapFile& f) {
            std::ofstream(keymap, std::ios::trunc) << em34xx::keymap_file_to_toml(f, "written in full, as before layouts");
        };
        em34xx::KeymapFile copy;   // an unchanged PCOMM copy
        if (!em34xx::keymap_template_file("pcomm", copy) || copy.base != "positional" || copy.entries.size() < 8) {
            std::fprintf(stderr, "the pcomm template does not give a full copy\n");
            return 1;
        }
        write_keymap(copy);
        em34xx::KeymapFile edited = copy;   // one rule edited, one removed, one added
        edited.entries[1].to = "attn";
        edited.entries.erase(edited.entries.begin() + 5);
        em34xx::KeymapEntry mine;
        mine.host = "F1";
        mine.mods = "ctrl";
        mine.to = "help";
        edited.entries.push_back(mine);

        // The open editor shows layout `id` and `changes` rules of its own.
        const auto editor_shows = [](QWidget* d, const char* id, int changes, const std::string& what) {
            const em34xx::KeymapTemplate* t = em34xx::find_keymap_template(id);
            auto* layout = d->findChild<QComboBox*>();
            auto* list = d->findChild<QTreeWidget*>();
            if (!layout || !list || !t) {
                fail(what + ": no layout choice or list");
                return;
            }
            if (layout->currentText() != QString::fromUtf8(t->name))
                fail(what + ": layout " + layout->currentText().toStdString() + ", expected " + t->name);
            if (list->topLevelItemCount() != changes)
                fail(what + ": " + std::to_string(list->topLevelItemCount()) + " changes listed, expected " +
                     std::to_string(changes));
            bool described = false;
            for (QLabel* l : d->findChildren<QLabel*>())
                described = described || l->text() == QString::fromStdString(em34xx::keymap_base_text(id));
            if (!described) fail(what + ": the text under the layout does not describe " + id);
        };
        steps = {
            {"profile manager",
             [] {
                 QWidget* d = window_titled("Connect to Profile");
                 return d && click(d, "Close");
             }},
            {"open an unchanged old copy", [] { return trigger("Edit", "Keymap..."); }},
            {"unchanged copy is PCOMM with no changes",
             [editor_shows] {
                 QWidget* d = window_titled("Keymap");
                 if (!d) return false;
                 editor_shows(d, "pcomm", 0, "unchanged copy");
                 shot(d, "keymap-old-copy");
                 return click(d, "Cancel");
             }},
            {"Cancel leaves the file; open an edited old copy",
             [keymap, write_keymap, edited] {
                 if (QApplication::activeModalWidget()) return false;
                 if (read_file(keymap).find("base = \"positional\"") == std::string::npos)
                     fail("Cancel rewrote keymap.toml");
                 write_keymap(edited);
                 return trigger("Edit", "Keymap...");
             }},
            {"edited copy is PCOMM with three changes",
             [editor_shows] {
                 QWidget* d = window_titled("Keymap");
                 if (!d) return false;
                 editor_shows(d, "pcomm", 3, "edited copy");
                 auto* list = d->findChild<QTreeWidget*>();
                 bool removed = false, added = false;
                 for (int i = 0; list && i < list->topLevelItemCount(); ++i) {
                     removed = removed || list->topLevelItem(i)->text(2) == QStringLiteral("positional");
                     added = added || (list->topLevelItem(i)->text(0) == QStringLiteral("F1") &&
                                       list->topLevelItem(i)->text(2) == QStringLiteral("help"));
                 }
                 if (!removed) fail("the removed rule is not listed as positional");
                 if (!added) fail("the added Ctrl+F1 rule is not listed");
                 shot(d, "keymap-old-edited");
                 // Choose Unicomp: the changes stay.
                 auto* layout = d->findChild<QComboBox*>();
                 const int i = layout->findText(QString::fromUtf8(em34xx::find_keymap_template("unicomp")->name));
                 if (i < 0) {
                     fail("no Unicomp layout offered");
                     return click(d, "Cancel");
                 }
                 layout->setCurrentIndex(i);
                 editor_shows(d, "unicomp", 3, "after choosing Unicomp");
                 shot(d, "keymap-unicomp");
                 return click(d, "OK");
             }},
            {"OK writes Unicomp plus the changes; reopen",
             [keymap] {
                 if (QApplication::activeModalWidget()) return false;
                 const std::string text = read_file(keymap);
                 if (text.find("base = \"unicomp\"") == std::string::npos) fail("keymap.toml is not Unicomp:\n" + text);
                 size_t maps = 0;
                 for (size_t at = text.find("[[map]]"); at != std::string::npos; at = text.find("[[map]]", at + 1))
                     ++maps;
                 if (maps != 3) fail("keymap.toml has " + std::to_string(maps) + " rules, expected 3:\n" + text);
                 return trigger("Edit", "Keymap...");
             }},
            {"reopened as saved; Restore Defaults",
             [editor_shows] {
                 QWidget* d = window_titled("Keymap");
                 if (!d) return false;
                 editor_shows(d, "unicomp", 3, "reopened");
                 return click(d, "Restore Defaults");
             }},
            {"Restore Defaults asks",
             [] {
                 QMessageBox* b = message_box("Restore the default keymap");
                 if (!b) return false;
                 shot(b, "keymap-restore-asks");
                 press(b, QMessageBox::Yes);
                 return true;
             }},
            {"defaults: PCOMM with no changes",
             [editor_shows] {
                 QWidget* d = window_titled("Keymap");
                 if (!d || QApplication::activeModalWidget() != d) return false;
                 editor_shows(d, "pcomm", 0, "after Restore Defaults");
                 shot(d, "keymap-defaults");
                 return click(d, "OK");
             }},
            {"exit",
             [] {
                 if (QApplication::activeModalWidget()) return false;
                 return trigger("File", "Exit");
             }},
        };
        after = [keymap] {
            const std::string text = read_file(keymap);
            if (text.find("base = \"pcomm\"") == std::string::npos || text.find("[[map]]") != std::string::npos)
                fail("after Restore Defaults keymap.toml is not PCOMM with no rules:\n" + text);
        };
    } else if (scenario == "foreign") {
        // A profile from outside the profiles folder is asked about first;
        // No leaves the terminal idle.
        copy_roms(roms, user / "roms", rom3477);
        const fs::path outside = user / "elsewhere.em34xx";
        std::ofstream(outside) << "format = 3\nmodel = \"3477\"\n[tls]\nverify = \"none\"\n[[session]]\n"
                                  "host = \"evil.example\"\nport = 992\ntls = true\n";
        args.push_back(outside.string());
        steps = {
            {"question about the foreign profile",
             [] {
                 QMessageBox* b = message_box("not in your profiles folder");
                 if (!b) return false;
                 if (!b->text().contains(QStringLiteral("evil.example:992 - TLS, certificate NOT VERIFIED")))
                     fail("the question does not say how the certificate is checked");
                 if (b->defaultButton() != b->button(QMessageBox::No)) fail("No is not the default");
                 shot(b, "foreign-profile");
                 press(b, QMessageBox::No);
                 return true;
             }},
            {"idle, no profile",
             [] {
                 if (QApplication::activeModalWidget()) return false;
                 if (status_text() != "No profile") fail("status bar: " + status_text());
                 return trigger("File", "Exit");
             }},
        };
    } else if (scenario == "trust") {
        // Two local TLS servers: a self-signed certificate (the trust
        // prompt: Trust Permanently pins it in the profile) and an expired
        // one (the invalid-certificate prompt: Cancel holds the session).
        copy_roms(roms, user / "roms", rom3477);
        const fs::path pki = user / "pki";
        fs::create_directories(pki);
        const std::string q = "'" + pki.string() + "/";
        const std::string subj = " -subj /CN=em34xx-test -addext subjectAltName=IP:127.0.0.1 2>/dev/null";
        if (std::system(("openssl req -x509 -newkey rsa:2048 -nodes -days 30 -keyout " + q + "self.key' -out " + q +
                         "self.pem'" + subj)
                            .c_str()) != 0 ||
            std::system(("openssl req -x509 -newkey rsa:2048 -nodes -not_before 20200101000000Z -not_after "
                         "20210101000000Z -keyout " +
                         q + "old.key' -out " + q + "old.pem'" + subj)
                            .c_str()) != 0) {
            std::fprintf(stderr, "SKIP: openssl cannot make the test certificates\n");
            return 77;
        }
        const int port_self = 20000 + int(::getpid() % 20000), port_old = port_self + 1;
        for (auto [port, name] : {std::pair<int, const char*>{port_self, "self"}, {port_old, "old"}}) {
            const pid_t pid = ::fork();
            if (pid == 0) {
                const std::string accept = "127.0.0.1:" + std::to_string(port);
                const std::string cert = (pki / (std::string(name) + ".pem")).string();
                const std::string key = (pki / (std::string(name) + ".key")).string();
                ::execlp("openssl", "openssl", "s_server", "-quiet", "-accept", accept.c_str(), "-cert", cert.c_str(),
                         "-key", key.c_str(), static_cast<char*>(nullptr));
                ::_exit(127);
            }
            g_children.push_back(pid);
        }
        ::usleep(500000);   // the servers listen
        fs::create_directories(user / "profiles");
        auto profile = [&](const char* name, int port) {
            std::ofstream(user / "profiles" / (std::string(name) + ".em34xx"))
                << "format = 3\nmodel = \"3477\"\n[[session]]\nhost = \"127.0.0.1\"\nport = " << port
                << "\ntls = true\n";
        };
        profile("Self-signed", port_self);
        profile("Expired", port_old);
        args.push_back((user / "profiles" / "Self-signed.em34xx").string());
        steps = {
            {"Untrusted Certificate",
             [] {
                 QWidget* d = window_titled("Untrusted Certificate");
                 if (!d || QApplication::activeModalWidget() != d) return false;
                 bool says = false;
                 for (QLabel* l : d->findChildren<QLabel*>()) says = says || l->text().contains(QStringLiteral("is not trusted"));
                 if (!says) fail("the trust prompt does not say the certificate is not trusted");
                 // Host names come from profiles: never shown as markup.
                 for (QLabel* l : d->findChildren<QLabel*>())
                     if (l->text().contains(QStringLiteral("127.0.0.1")) && l->textFormat() != Qt::PlainText)
                         fail("the trust prompt shows the host as rich text");
                 shot(d, "trust-prompt");
                 shot(main_window(), "main-trust-waiting");
                 return click(d, "Trust Permanently");
             }},
            {"pinned in the profile",
             [user] {
                 const std::string p = read_file(user / "profiles" / "Self-signed.em34xx");
                 return p.find("fingerprint") != std::string::npos && p.find("cert_sha256") != std::string::npos;
             }},
            {"connect the expired one", [] { return trigger("File", "Connect to Profile..."); }},
            {"choose Expired",
             [] {
                 QWidget* d = window_titled("Connect to Profile");
                 auto* list = d ? d->findChild<QListWidget*>() : nullptr;
                 if (!list) return false;
                 for (int i = 0; i < list->count(); ++i)
                     if (list->item(i)->text() == QStringLiteral("Expired")) list->setCurrentRow(i);
                 return click(d, "Connect");
             }},
            {"Certificate Not Valid",
             [] {
                 QWidget* d = window_titled("Certificate Not Valid");
                 if (!d || QApplication::activeModalWidget() != d) return false;
                 for (QAbstractButton* b : d->findChildren<QAbstractButton*>())
                     if (plain(b->text()) == QStringLiteral("Connect Anyway") && b->isEnabled())
                         fail("Connect Anyway is enabled before the risk is acknowledged");
                 shot(d, "certificate-invalid");
                 return click(d, "Cancel");
             }},
            {"held, no second prompt", wait_ms(3000)},
            {"exit",
             [] {
                 if (window_titled("Certificate Not Valid")) fail("the cancelled session asked again");
                 return trigger("File", "Exit");
             }},
        };
    } else if (scenario == "tn3270") {
        // The 3483 (3270, coax) on a local TN3270 host: one session orb,
        // typing into a field and Enter, Attn and SysRq from the toolbar, a
        // reconnect after the host closes the session, and the profile
        // editor's terminal list and session tabs.
        if (!fs::exists(fs::path(roms) / "06g5525.bin")) {
            std::fprintf(stderr, "SKIP: no 3483 ROM image (06g5525.bin)\n");
            return 77;
        }
        copy_roms(roms, user / "roms", {"06g5525.bin"});
        static FakeTn3270Host host;
        if (!host.start()) {
            std::fprintf(stderr, "SKIP: cannot listen on 127.0.0.1\n");
            return 77;
        }
        fs::create_directories(user / "profiles");
        std::ofstream(user / "profiles" / "Mainframe.em34xx")
            << "format = 3\nmodel = \"3483-V\"\n[[session]]\nhost = \"127.0.0.1\"\nport = " << host.port()
            << "\ntls = false\n";
        auto connected = [] {
            const std::vector<std::string> tips = session_tips();
            return !tips.empty() && tips[0].find("\nconnected\n") != std::string::npos;
        };
        steps = {
            {"choose Mainframe",
             [] {
                 QWidget* d = window_titled("Connect to Profile");
                 auto* list = d ? d->findChild<QListWidget*>() : nullptr;
                 if (!list || list->count() == 0) return false;
                 for (int i = 0; i < list->count(); ++i)
                     if (list->item(i)->text() == QStringLiteral("Mainframe")) list->setCurrentRow(i);
                 return click(d, "Connect");
             }},
            // A first boot with an empty battery-backed RAM: POST stops at its
            // setup check (test 10) until Reset (docs/bringup-3483.md).
            {"POST reaches its setup check", wait_ms(15000), 30000},
            {"Reset continues",
             [] {
                 shot(main_window(), "tn3270-post");
                 return toolbar("Reset");
             }},
            {"one session, connected, plain telnet",
             [connected] {
                 if (!connected()) return false;
                 const std::vector<std::string> tips = session_tips();
                 if (tips.size() != 2) fail("the 3483 shows " + std::to_string(tips.size() / 2) + " session indicators");
                 if (tips[0].find("TLS off (plain telnet)") == std::string::npos) fail("session 1 tip: " + tips[0]);
                 return true;
             },
             90000},
            {"the host's screen is written", [] { return host.connections() == 1 && host.received(1, {0xFF, 0xFA, 24, 0}); }},
            {"the controller writes the host's screen", wait_ms(20000), 40000},
            {"the screen before typing",
             [] {
                 shot(main_window(), "tn3270-screen");
                 return true;
             }},
            {"the host has the field and the Enter AID",
             [] {
                 if (!host.received(1, {0x7D})) return false;
                 if (!host.received(1, {0x81}) && !host.received(1, {0xC1})) fail("the typed letter did not arrive");
                 return true;
             }},
            {"Attn from the toolbar", [] { return toolbar("Attn"); }},
            {"the host has Attn (IAC IP)", [] { return host.received(1, {0xFF, 244}); }},
            {"SysRq from the toolbar", [] { return toolbar("SysRq"); }},
            {"the host has SysRq (IAC AO)", [] { return host.received(1, {0xFF, 245}); }},
            {"the host closes the session",
             [] {
                 host.close();
                 return true;
             }},
            {"reconnected",
             [connected] { return host.connections() >= 2 && host.received(2, {0xFF, 0xFA, 24, 0}) && connected(); },
             60000},
            {"connection settings", [] { return trigger("Edit", "Connection Settings..."); }},
            {"one session tab; 3270 first, monochrome first, protocols named",
             [] {
                 QWidget* d = window_titled("Connection Settings: Mainframe");
                 if (!d) return false;
                 auto* tabs = d->findChild<QTabBar*>();
                 if (!tabs || tabs->count() != 1) fail("the 3483 does not have exactly one session tab");
                 auto* types = d->findChildren<QComboBox*>().value(0);
                 if (!types || !types->currentText().startsWith(QStringLiteral("IBM 3483-V (3270, colour")))
                     fail("terminal type: " + (types ? types->currentText().toStdString() : std::string("none")));
                 int last_rank = -1;
                 for (int i = 0; types && i < types->count(); ++i) {
                     const QString t = types->itemText(i);
                     const bool is3270 = t.contains(QStringLiteral("(3270, "));
                     if (!is3270 && !t.contains(QStringLiteral("(5250, "))) fail("no protocol: " + t.toStdString());
                     const int rank = (is3270 ? 0 : 2) + (t.contains(QStringLiteral(", colour")) ? 1 : 0);
                     if (rank < last_rank) fail("out of order: " + t.toStdString());
                     last_rank = rank;
                 }
                 shot(d, "tn3270-connection-settings");
                 return click(d, "Cancel");
             }},
            {"exit",
             [] {
                 if (QApplication::activeModalWidget()) return false;
                 return trigger("File", "Exit");
             }},
        };
        // a (evdev KEY_A + 8), then Right Ctrl (evdev 97 + 8): Enter under
        // pcomm3270, where Return is New Line (docs/keyboard.md).
        {
            auto at = std::find_if(steps.begin(), steps.end(),
                                   [](const Step& st) { return st.what == "the host has the field and the Enter AID"; });
            std::vector<Step> keys = key_steps("a", 38, Qt::Key_A, QStringLiteral("a"));
            const std::vector<Step> enter = key_steps("Right Ctrl", 105, Qt::Key_Control);
            keys.insert(keys.end(), enter.begin(), enter.end());
            steps.insert(at, keys.begin(), keys.end());
        }
        after = [] { host.stop(); };
    } else if (scenario == "placement") {
        // A saved window exactly as wide as the screen's available area
        // (the offscreen screen: 800 x 800) is restored at its left edge.
        copy_roms(roms, user / "roms", rom3477);
        std::ofstream(user / "settings.toml")
            << "[window]\nzoom = 1.0\nx = 0\ny = 0\nwidth = 800\nheight = 600\nmaximized = false\n";
        steps = {
            {"restored",
             [] {
                 QWidget* d = window_titled("Connect to Profile");
                 QMainWindow* w = main_window();
                 if (!d || !w) return false;
                 const QRect avail = w->screen()->availableGeometry();
                 if (avail.width() != 800)
                     fail("the offscreen screen is " + std::to_string(avail.width()) + " wide, the test expects 800");
                 if (w->width() != 800 || w->height() != 600)
                     fail("restored size " + std::to_string(w->width()) + "x" + std::to_string(w->height()));
                 if (w->x() != avail.x() || w->y() != avail.y())
                     fail("restored at " + std::to_string(w->x()) + "," + std::to_string(w->y()));
                 return click(d, "Close");
             }},
            {"exit", [] { return trigger("File", "Exit"); }},
        };
    } else if (scenario == "burn-in") {
        copy_roms(roms, user / "roms", rom3477);
        std::ofstream(user / "settings.toml") << "[display]\nburn_in = \"hyper\"\n";
        steps = {
            {"profile manager", [] {
                 QWidget* d = window_titled("Connect to Profile");
                 return d && click(d, "Close");
             }},
            {"tube wears", wait_ms(6000)},
            {"replace CRT", [] { return trigger("View", "Replace CRT..."); }},
            {"replace asks",
             [] {
                 QMessageBox* b = message_box("Replace the CRT");
                 if (!b) return false;
                 press(b, QMessageBox::Yes);
                 return true;
             }},
            {"burn-in off", [] { return trigger("View", "Off"); }},
            {"exit", [] { return trigger("File", "Exit"); }},
        };
        after = [user] {
            if (!fs::exists(user / "tube.burn")) fail("no tube.burn written");
            const std::string settings = read_file(user / "settings.toml");
            if (settings.find("burn_in = \"off\"") == std::string::npos &&
                settings.find("burn_in = 'off'") == std::string::npos)
                fail("View > Burn-in > Off was not saved:\n" + settings);
        };
    } else if (scenario == "qcmd-clipboard") {
        copy_roms(roms, user / "roms", rom3477);
        steps = {
            {"profile manager", [] {
                 QWidget* d = window_titled("Connect to Profile");
                 return d && click(d, "Close");
             }},
            {"clipboard and menu", [] {
                 auto* w = main_window();
                 if (!w || QApplication::activeModalWidget()) return false;
                 auto* run = w->findChild<QAction*>(QStringLiteral("qcmdRunAction"));
                 auto* strip = w->findChild<QWidget*>(QStringLiteral("qcmdStatusStrip"));
                 if (!run || !strip) { fail("QCMD controls missing"); return true; }
                 if (strip->isVisible()) fail("idle queue takes status bar space");
                 if (run->shortcutContext() != Qt::WidgetShortcut ||
                     !w->centralWidget()->actions().contains(run))
                     fail("queue shortcut not scoped to terminal screen");
                 for (auto* a : w->findChildren<QAction*>())
                     if (plain(a->text()) == QStringLiteral("Paste") &&
                         (a->shortcutContext() != Qt::WidgetShortcut ||
                          !w->centralWidget()->actions().contains(a)))
                         fail("normal terminal paste not scoped to terminal");
                 QApplication::clipboard()->setText(QStringLiteral("DLYJOB DLY(5)\nCHKOBJ OBJ(QSYS/QCMD) OBJTYPE(*PGM)"));
                 return trigger("Terminal", "Run Commands from Clipboard...");
             }},
            {"confirmation is read-only and snapshot stable", [] {
                 auto* d = QApplication::activeModalWidget();
                 if (!d || d->objectName() != QStringLiteral("qcmdConfirm")) return false;
                 auto* preview = d->findChild<QPlainTextEdit*>(QStringLiteral("qcmdPreview"));
                 if (!preview || !preview->isReadOnly()) { fail("confirmation preview not read-only"); return click(d, "Cancel"); }
                 const auto expected = QStringLiteral("DLYJOB DLY(5)\nCHKOBJ OBJ(QSYS/QCMD) OBJTYPE(*PGM)");
                 if (preview->toPlainText() != expected) fail("confirmation changed command text");
                 QApplication::clipboard()->setText(QStringLiteral("different clipboard"));
                 if (preview->toPlainText() != expected) fail("preview reread clipboard");
                 auto* run = d->findChild<QPushButton*>(QStringLiteral("qcmdConfirmRun"));
                 if (!run || run->text() != QStringLiteral("Run 2 Commands") || run->isDefault())
                     fail("confirmation lacks explicit non-default Run button");
                 return click(d, "Cancel");
             }},
            {"cancel confirmation leaves no queue", [] {
                 auto* w = main_window();
                 if (!w || QApplication::activeModalWidget()) return false;
                 auto* strip = w->findChild<QWidget*>(QStringLiteral("qcmdStatusStrip"));
                 if (!strip || strip->isVisible()) fail("cancelled preview left an active queue");
                 auto* run = w->findChild<QAction*>(QStringLiteral("qcmdRunAction"));
                 if (!run || !run->isEnabled()) fail("queue action unavailable after cancel");
                 QApplication::clipboard()->setText(QStringLiteral("DLYJOB DLY(5)"));
                 return trigger("Terminal", "Run Commands from Clipboard...");
             }},
            {"confirmed run without host is rejected", [] {
                 auto* d = QApplication::activeModalWidget();
                 if (!d || d->objectName() != QStringLiteral("qcmdConfirm")) return false;
                 return click(d, "Run 1 Command");
             }},
            {"no host queue remains idle", [] {
                 auto* w = main_window();
                 if (!w || QApplication::activeModalWidget()) return false;
                 auto* strip = w->findChild<QWidget*>(QStringLiteral("qcmdStatusStrip"));
                 if (!strip || strip->isVisible()) fail("queue started without host QCMD");
                 return true;
             }},
            {"exit", [] { return trigger("File", "Exit"); }},
        };
    } else if (scenario == "output-tray") {
        // Two printouts in the unsaved session's tray: the status bar says so,
        // View > Output Tray lists them, a selected one is previewed and
        // turns read, Delete removes both after asking.
        copy_roms(roms, user / "roms", rom3477);
        {
            em34xx::OutputTray tray(em34xx::output_tray_dir(user.string(), ""));
            std::string error, id;
            if (!tray.open(error)) fail(error);
            for (int i = 0; i < 2; ++i) {
                em34xx::TrayJobData job;
                const std::string text = i ? "SECOND LISTING\r\nline two\f" : "FIRST LISTING\f";
                job.data.assign(text.begin(), text.end());
                job.created = 1764580000 + i;
                job.title = i ? "SECOND LISTING" : "FIRST LISTING";
                job.pages = 1;
                job.source = "Session 2";
                if (!tray.add(job, id, error)) fail(error);
            }
        }
        auto tray_window = [] () -> QWidget* {
            for (QWidget* w : QApplication::topLevelWidgets())
                if (w->isVisible() && w->windowTitle().startsWith(QStringLiteral("Output Tray"))) return w;
            return nullptr;
        };
        auto tray_note = [] {
            QMainWindow* w = main_window();
            if (!w) return std::string();
            for (QPushButton* b : w->statusBar()->findChildren<QPushButton*>())
                if (b->isVisibleTo(w)) return b->text().toStdString();
            return std::string();
        };
        steps = {
            {"profile manager", [] {
                 QWidget* d = window_titled("Connect to Profile");
                 return d && click(d, "Close");
             }},
            {"status bar note", [tray_note] { return tray_note() == "2 new printouts"; }},
            {"open the tray", [] { return trigger("View", "Output Tray..."); }},
            {"two jobs listed",
             [tray_window] {
                 QWidget* t = tray_window();
                 QTreeWidget* list = t ? t->findChild<QTreeWidget*>() : nullptr;
                 if (!list || list->topLevelItemCount() != 2) return false;
                 if (list->topLevelItem(0)->text(1) != QStringLiteral("SECOND LISTING"))
                     fail("newest job not first: " + list->topLevelItem(0)->text(1).toStdString());
                 if (!list->topLevelItem(0)->font(1).bold()) fail("an unread job is not bold");
                 list->setCurrentItem(list->topLevelItem(0));
                 return true;
             }},
            {"preview",
             [tray_window] {
                 QWidget* t = tray_window();
                 if (!t) return false;
                 bool page = false;
                 for (QLabel* l : t->findChildren<QLabel*>()) page = page || l->text() == QStringLiteral("Page 1 of 1");
                 if (!page) return false;
                 shot(t, "output-tray");
                 return true;
             }},
            {"read once shown", [tray_note] { return tray_note() == "1 new printout"; }},
            {"select both and delete",
             [tray_window] {
                 QWidget* t = tray_window();
                 QTreeWidget* list = t ? t->findChild<QTreeWidget*>() : nullptr;
                 if (!list) return false;
                 list->selectAll();
                 return click(t, "Delete");
             }},
            {"delete asks",
             [] {
                 QMessageBox* b = message_box("Delete the 2 selected printouts");
                 if (!b) return false;
                 press(b, QMessageBox::Yes);
                 return true;
             }},
            {"tray empty",
             [tray_window, tray_note] {
                 QWidget* t = tray_window();
                 QTreeWidget* list = t ? t->findChild<QTreeWidget*>() : nullptr;
                 if (!list || list->topLevelItemCount() != 0 || !tray_note().empty()) return false;
                 for (QLabel* l : t->findChildren<QLabel*>())
                     if (l->text().startsWith(QStringLiteral("Page")) || (l->pixmap().isNull() == false))
                         fail("the preview still shows a deleted job");
                 return click(t, "Close");
             }},
            {"exit", [] { return trigger("File", "Exit"); }},
        };
        after = [user] {
            const fs::path dir = em34xx::output_tray_dir(user.string(), "");
            if (fs::exists(dir) && !fs::is_empty(dir)) fail("the deleted jobs' folders are still there");
        };
    } else {
        std::fprintf(stderr, "unknown scenario %s\n", scenario.c_str());
        return 2;
    }

    std::vector<char*> argv2;
    for (std::string& a : args) argv2.push_back(&a[0]);
    argv2.push_back(nullptr);
    int code = 0;
    bool finished = false;
    {
        em34xx::QtLaunch launch;
        Script script(steps);   // goes before the QApplication
        // The script runs during qt_prepare too (the first-start ROM dialog):
        // it starts as soon as the QApplication exists.
        launch.on_qapp = [&] { script.start(); };
        if (!em34xx::qt_prepare(int(args.size()), argv2.data(), launch)) {
            code = launch.exit_code;
        } else {
            em34xx::Application app(em34xx::make_qt_frontend(launch), nullptr);
            code = em34xx::qt_run(app, launch);
        }
        finished = script.finished();
    }
    if (!finished) fail("the program ended before the script did");
    if (code != want_exit) fail("exit code " + std::to_string(code) + ", expected " + std::to_string(want_exit));
    for (pid_t pid : g_children) {
        ::kill(pid, SIGTERM);
        ::waitpid(pid, nullptr, 0);
    }
    if (after) after();
    fs::remove_all(user);
    std::fprintf(stderr, "%s: %s\n", scenario.c_str(), g_failures ? "FAILED" : "passed");
    return g_failures ? 1 : 0;
}
