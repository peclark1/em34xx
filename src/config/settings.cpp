// SPDX-License-Identifier: GPL-3.0-or-later
#include "config/settings.hpp"

#include "config/user_dirs.hpp"
#include "util/log.hpp"

#include <toml++/toml.hpp>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

namespace em34xx {

namespace fs = std::filesystem;

double snap_zoom(double z) {
    double best = kZoomLevels[0];
    for (double l : kZoomLevels)
        if (std::fabs(l - z) < std::fabs(best - z)) best = l;
    return best;
}

bool read_text_file(const std::string& path, std::string& out, std::string& error) {
    std::ifstream f(fs::u8path(path), std::ios::binary);
    if (!f) {
        error = "cannot open " + path;
        return false;
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

bool write_text_file(const std::string& path, const std::string& text, std::string& error) {
    const fs::path target = fs::u8path(path);
    fs::path tmp = target;
    tmp += ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) {
            error = "cannot write " + path;
            return false;
        }
        f << text;
        f.flush();
        if (!f) {
            error = "cannot write " + path;
            return false;
        }
    }
    std::error_code ec;
    fs::rename(tmp, target, ec);   // replaces an existing file (MoveFileEx on Windows)
    if (ec) {
        fs::remove(tmp, ec);
        error = "cannot replace " + path;
        return false;
    }
    return true;
}

bool parse_settings(const std::string& text, const std::string& origin, AppSettings& out, std::string& error) {
    toml::table root;
    try {
        root = toml::parse(text, origin);
    } catch (const toml::parse_error& e) {
        std::ostringstream os;
        os << origin << ": " << e.description() << " (line " << e.source().begin.line << ")";
        error = os.str();
        return false;
    }
    AppSettings s;
    // model and [display] of em34xx 0.1 are ignored: they are in the profiles now.
    if (auto v = root["startup"]["open_profile"].value<bool>()) s.startup_open = *v;
    if (auto v = root["startup"]["profile"].value<std::string>()) {
        // A profile name, never a path: the name is joined to the profiles
        // folder, so separators, drive letters and UNC names are refused.
        std::string why;
        if (v->empty() || UserDirs::valid_profile_name(*v, why)) s.startup_profile = *v;
        else LOG_WARN("config", "%s: startup.profile ignored: %s", origin.c_str(), why.c_str());
    }
    if (auto v = root["tls"]["min_version"].value<std::string>()) {
        TlsVersion t;
        if (parse_tls_version(*v, t) && t != TlsVersion::Any) s.tls_min_version = t;
    }
    // [display] held the tube of em34xx 0.1; only burn_in is read from it.
    if (auto v = root["display"]["burn_in"].value<std::string>()) parse_burn_speed(*v, s.burn_in);
    if (auto v = root["sound"]["enabled"].value<bool>()) s.sound = *v;
    if (auto v = root["window"]["zoom"].value<double>()) s.zoom = snap_zoom(*v);
    const toml::table* w = root["window"].as_table();
    if (w) {
        auto x = (*w)["x"].value<int64_t>(), y = (*w)["y"].value<int64_t>();
        auto wd = (*w)["width"].value<int64_t>(), ht = (*w)["height"].value<int64_t>();
        if (x && y && wd && ht && *wd > 0 && *ht > 0 && *wd < 100000 && *ht < 100000 && std::llabs(*x) < 100000 &&
            std::llabs(*y) < 100000) {
            s.window.valid = true;
            s.window.x = int(*x);
            s.window.y = int(*y);
            s.window.width = int(*wd);
            s.window.height = int(*ht);
        }
        if (auto m = (*w)["maximized"].value<bool>()) s.window.maximized = *m;
    }
    out = s;
    return true;
}

std::string settings_to_toml(const AppSettings& s) {
    toml::table window{{"zoom", s.zoom}, {"maximized", s.window.maximized}};
    if (s.window.valid) {
        window.insert("x", int64_t(s.window.x));
        window.insert("y", int64_t(s.window.y));
        window.insert("width", int64_t(s.window.width));
        window.insert("height", int64_t(s.window.height));
    }
    toml::table root{
        {"startup", toml::table{{"open_profile", s.startup_open}, {"profile", s.startup_profile}}},
        {"tls", toml::table{{"min_version", tls_version_name(s.tls_min_version)}}},
        {"display", toml::table{{"burn_in", burn_speed_name(s.burn_in)}}},
        {"sound", toml::table{{"enabled", s.sound}}},
        {"window", window},
    };
    std::ostringstream os;
    os << "# em34xx application settings (written by em34xxw; docs/frontend-win32.md)\n\n" << root << "\n";
    return os.str();
}

bool load_settings(const std::string& path, AppSettings& out, std::string& error) {
    std::error_code ec;
    if (!fs::exists(fs::u8path(path), ec)) {
        out = AppSettings();
        return true;
    }
    std::string text;
    if (!read_text_file(path, text, error)) return false;
    return parse_settings(text, path, out, error);
}

bool load_tube(const std::string& path, TubeWear& tube, std::string& error) {
    std::error_code ec;
    if (!fs::exists(fs::u8path(path), ec)) return true;
    std::string data;
    return read_text_file(path, data, error) && tube.deserialize(data, error);
}

bool save_tube(const std::string& path, TubeWear& tube, std::string& error) {
    if (!tube.unsaved()) return true;
    if (!write_text_file(path, tube.serialize(), error)) return false;
    tube.mark_saved();
    return true;
}

bool save_settings(const std::string& path, const AppSettings& s, std::string& error) {
    return write_text_file(path, settings_to_toml(s), error);
}

} // namespace em34xx
