// SPDX-License-Identifier: GPL-3.0-or-later
#include "frontend/qt/qt_util.hpp"

#include <QDesktopServices>
#include <QFile>
#include <QGuiApplication>
#include <QIconEngine>
#include <QLabel>
#include <QLibraryInfo>
#include <QPainter>
#include <QPalette>
#include <QStandardPaths>
#include <QUrl>
#include <QVersionNumber>
#include <QWidget>

#include <cstdlib>
#include <filesystem>
#include <system_error>

namespace em34xx::qt {

namespace {

int show_box(QWidget* owner, QMessageBox::Icon icon, const std::string& text, QMessageBox::StandardButtons buttons,
             QMessageBox::StandardButton def) {
    QMessageBox box(icon, app_title(), qs(text), buttons, owner);
    box.setDefaultButton(def);
    box.setTextFormat(Qt::PlainText);
    return box.exec();
}

// A glyph's light-theme and dark-theme drawings, picked when it is drawn by
// the application palette, so a theme changed while em34xx runs is followed
// by every widget that repaints.
class GlyphEngine : public QIconEngine {
public:
    GlyphEngine(QIcon light, QIcon dark) : light_(std::move(light)), dark_(std::move(dark)) {}
    void paint(QPainter* p, const QRect& r, QIcon::Mode mode, QIcon::State state) override {
        current().paint(p, r, Qt::AlignCenter, mode, state);
    }
    // QIcon calls this for a pixmap at a device pixel ratio of 1. Asked
    // without a ratio, the inner icon would use the application's, the
    // largest of all screens, and hand a 1x screen a drawing twice the size.
    QPixmap pixmap(const QSize& size, QIcon::Mode mode, QIcon::State state) override {
        return current().pixmap(size, 1.0, mode, state);
    }
    QPixmap scaledPixmap(const QSize& size, QIcon::Mode mode, QIcon::State state, qreal scale) override {
        // Before Qt 6.8, QIcon::pixmap(size, scale) hands its engine the
        // size in device pixels (size * scale); from 6.8, unscaled. Passed on
        // as it is, the inner icon would scale it again and pick a larger
        // drawing scaled down instead of the pixel-exact one. The Qt that
        // calls this is the one loaded, not the one em34xx was built against.
        const QSize logical = scale > 0 && !qt_passes_logical_size() ? (QSizeF(size) / scale).toSize() : size;
        return current().pixmap(logical, scale, mode, state);
    }
    QSize actualSize(const QSize& size, QIcon::Mode mode, QIcon::State state) override {
        return current().actualSize(size, mode, state);
    }
    QList<QSize> availableSizes(QIcon::Mode mode, QIcon::State state) override {
        return current().availableSizes(mode, state);
    }
    QIconEngine* clone() const override { return new GlyphEngine(light_, dark_); }
    QString key() const override { return QStringLiteral("em34xx-glyph"); }

private:
    static bool qt_passes_logical_size() {
        static const bool logical = QLibraryInfo::version() >= QVersionNumber(6, 8);
        return logical;
    }
    const QIcon& current() const {
        return QGuiApplication::palette().color(QPalette::Window).lightness() < 128 ? dark_ : light_;
    }
    QIcon light_, dark_;
};

QIcon glyph_sizes(const QString& name) {
    QIcon icon;
    for (int size : {16, 24, 32, 48})
        icon.addFile(QStringLiteral(":/glyphs/%1-%2.png").arg(name).arg(size), QSize(size, size));
    return icon;
}

} // namespace

QLabel* plain_label(const QString& text, QWidget* parent) {
    auto* l = new QLabel(parent);
    l->setTextFormat(Qt::PlainText);
    l->setText(text);
    return l;
}

QLabel* plain_label(QWidget* parent) { return plain_label(QString(), parent); }

QString plain_tip(const QString& text) {
    return QStringLiteral("<p style='white-space:pre'>") + text.toHtmlEscaped() + QStringLiteral("</p>");
}

void error_box(QWidget* owner, const std::string& text) {
    show_box(owner, QMessageBox::Critical, text, QMessageBox::Ok, QMessageBox::Ok);
}

void info_box(QWidget* owner, const std::string& text) {
    show_box(owner, QMessageBox::Information, text, QMessageBox::Ok, QMessageBox::Ok);
}

bool ask_yes_no(QWidget* owner, const std::string& text, bool warning, bool default_no) {
    return show_box(owner, warning ? QMessageBox::Warning : QMessageBox::Question, text,
                    QMessageBox::Yes | QMessageBox::No, default_no ? QMessageBox::No : QMessageBox::Yes) ==
           QMessageBox::Yes;
}

std::string user_folder() {
    if (const char* env = std::getenv("EM34XX_USER_DIR"); env && *env) return env;
    // $XDG_DATA_HOME, else ~/.local/share (QStandardPaths follows the XDG
    // base directory specification).
    const QString data = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (data.isEmpty()) return std::string();
    return us(data) + "/em34xx";
}

bool file_in_folder(const std::string& file, const std::string& folder) {
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::path(file).parent_path();
    return std::filesystem::equivalent(dir.empty() ? std::filesystem::path(".") : dir, folder, ec) && !ec;
}

void open_with_desktop(QWidget* owner, const std::string& path) {
    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(qs(path))))
        error_box(owner, "Cannot open " + path + ": no application is set up for it.");
}

QIcon glyph(const char* name) {
    const QString light = qs(name), dark = light + QStringLiteral("-dark");
    if (!QFile::exists(QStringLiteral(":/glyphs/%1-16.png").arg(dark))) return glyph_sizes(light);
    return QIcon(new GlyphEngine(glyph_sizes(light), glyph_sizes(dark)));
}

} // namespace em34xx::qt
