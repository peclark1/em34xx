// SPDX-License-Identifier: GPL-3.0-or-later
// Application settings of an end-user GUI build (settings.toml in the user
// folder, config/user_dirs.hpp): global, not per connection profile. The
// terminal model and its display (CRT type, scan lines) belong to the
// profile (config/profile.hpp); em34xx 0.1 kept them here and those keys
// are now ignored.
//
//   [startup]
//   open_profile = false      open `profile` at start (when no profile is
//   profile = ""              given on the command line and it exists)
//   [emulator]
//   speed = 100               percent of the nominal clock, 0 = unthrottled
//   [tls]
//   min_version = "1.2"       default oldest TLS version for profiles that
//                             do not set their own
//   [display]
//   burn_in = "slow"          screen burn-in: "off", "slow", "fast" or
//                             "hyper" (present/burn_in.hpp); one tube for
//                             the whole application, kept in tube.burn
//   [sound]
//   enabled = true            the terminal's alarm and clicker play (false =
//                             silent, as --no-sound)
//   [window]
//   zoom = 1.0                1.0, 1.5 or 2.0: picture size relative to the
//                             presented frame, times the DPI scale
//   x, y, width, height       last window placement (pixels); absent = default
//   maximized = false
//
// Unknown keys are ignored and missing ones keep their defaults, so the
// file survives version changes either way.
#pragma once

#include "host/host_config.hpp"
#include "machine/display_subtype.hpp"
#include "present/burn_in.hpp"

#include <string>

namespace em34xx {

struct WindowPlacement {
    bool valid = false;
    int x = 0, y = 0, width = 0, height = 0;
    bool maximized = false;
};

struct AppSettings {
    TlsVersion tls_min_version = TlsVersion::Tls1_2;
    double zoom = 1.0;
    BurnSpeed burn_in = BurnSpeed::Slow;
    bool sound = true;   // the terminal's alarm and clicker play
    WindowPlacement window;
    bool startup_open = false;
    std::string startup_profile;   // profile name (file stem in profiles\)
};

// The zoom levels offered (View > Zoom); zoom values are snapped to these.
constexpr double kZoomLevels[] = {1.0, 1.5, 2.0};
double snap_zoom(double z);

bool parse_settings(const std::string& text, const std::string& origin, AppSettings& out, std::string& error);
std::string settings_to_toml(const AppSettings& s);
// A missing file is not an error (defaults).
bool load_settings(const std::string& path, AppSettings& out, std::string& error);
bool save_settings(const std::string& path, const AppSettings& s, std::string& error);

// The tube's wear (UserDirs::tube_file). A missing file is a new tube, not
// an error; an unreadable one leaves the tube as it was. Saving writes only
// when the tube has changed.
bool load_tube(const std::string& path, TubeWear& tube, std::string& error);
bool save_tube(const std::string& path, TubeWear& tube, std::string& error);

// Read / write a whole file with a UTF-8 path (wide on Windows). Writes go
// to a temporary file first and replace the target.
bool read_text_file(const std::string& path, std::string& out, std::string& error);
bool write_text_file(const std::string& path, const std::string& text, std::string& error);

} // namespace em34xx
