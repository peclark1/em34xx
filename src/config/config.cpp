// SPDX-License-Identifier: GPL-3.0-or-later
#include "config/config.hpp"

#include "app/attachments.hpp"
#include "input/keyboard_ids.hpp"
#include "util/fingerprint.hpp"
#include "util/strings.hpp"

#include <toml++/toml.hpp>

#include <cstring>
#include <sstream>

namespace em34xx {

namespace {

bool parse_port(const std::string& text, uint16_t& out) {
    uint64_t v;
    if (!parse_uint(text, v) || v == 0 || v > 65535) return false;
    out = uint16_t(v);
    return true;
}

// "HOST:PORT" or "[IPV6]:PORT": where a cable-level controller listens.
bool parse_twinax_remote(const std::string& text, TwinaxConfig& twinax) {
    const size_t colon = text.rfind(':');
    uint16_t port = 0;
    if (colon == std::string::npos || colon == 0 || !parse_port(text.substr(colon + 1), port)) return false;
    std::string host = text.substr(0, colon);
    if (host.front() == '[') {
        if (host.size() < 3 || host.back() != ']') return false;
        host = host.substr(1, host.size() - 2);
    } else if (host.find(':') != std::string::npos) {
        return false;   // an IPv6 address needs its brackets
    }
    twinax.remote_host = host;
    twinax.remote_port = port;
    return true;
}

bool parse_attachment(const std::string& text, std::string& out) {
    const Attachment* a = find_attachment(text);
    if (!a) return false;
    out = a->id;
    return true;
}

bool parse_env(const std::string& text, TelnetConfig& tn, std::string& error) {
    const auto eq = text.find('=');
    if (eq == std::string::npos || eq == 0) {
        error = "expected NAME=VALUE, got '" + text + "'";
        return false;
    }
    tn.env[text.substr(0, eq)] = text.substr(eq + 1);
    return true;
}

template <class T>
bool get(const toml::table& t, const char* key, T& out) {
    if (auto v = t[key].value<T>()) { out = *v; return true; }
    return false;
}

} // namespace

bool load_config_file(const std::string& path, AppConfig& cfg, std::string& error) {
    toml::table root;
    try {
        root = toml::parse_file(path);
    } catch (const toml::parse_error& e) {
        std::ostringstream os;
        os << path << ": " << e.description() << " (line " << e.source().begin.line << ")";
        error = os.str();
        return false;
    }

    std::string s;
    int64_t i;
    bool b;

    get(root, "model", cfg.model);
    get(root, "rom_dir", cfg.rom_dir);
    get(root, "allow_bad_rom", cfg.allow_bad_rom);

    if (auto* t = root["emulator"].as_table()) {
        if (get(*t, "unmapped", s) && !parse_unmapped_policy(s, cfg.unmapped)) {
            error = path + ": emulator.unmapped must be stop, log or ignore";
            return false;
        }
        if (get(*t, "speed", i)) cfg.speed_percent = unsigned(i < 0 ? 0 : i);
        if (get(*t, "headless", b)) cfg.headless = b;
        if (get(*t, "scale", i)) cfg.scale = int(i);
        if (get(*t, "start_stopped", b)) cfg.start_stopped = b;
        if (get(*t, "straps", i)) {
            if (i < 0 || i > 0xFF) { error = path + ": emulator.straps must be 0..255"; return false; }
            cfg.terminal.straps = int(i);
        }
        get(*t, "eeprom", cfg.terminal.eeprom_path);
        get(*t, "nvram", cfg.terminal.nvram_path);
        get(*t, "printer_pages", cfg.printer_pages);
        get(*t, "printer_tray", cfg.printer_tray);
        get(*t, "printer_capture", cfg.printer_capture);
        // The models' switches: the two older keys, and any in [emulator.options].
        bool on = true;
        if (get(*t, "vdo_shim", on)) cfg.terminal.switches["vdo-shim"] = on;
        if (get(*t, "alignment_shim", on)) cfg.terminal.switches["alignment-shim"] = on;
        if (auto* o = (*t)["options"].as_table())
            for (auto&& kv : *o)
                if (auto v = kv.second.value<bool>()) cfg.terminal.switches[std::string(kv.first.str())] = *v;
    }
    if (auto* t = root["sound"].as_table()) get(*t, "enabled", cfg.sound);
    if (auto* t = root["display"].as_table()) {
        get(*t, "crt", cfg.crt);
        if (auto v = (*t)["crt_beam"].value<double>()) cfg.crt_beam = *v;
        get(*t, "phosphor", cfg.terminal.phosphor);
        DisplaySubtype legacy;
        if (get(*t, "subtype", s) && !s.empty()) {
            if (!parse_display_subtype(s, legacy)) {
                error = path + ": display.subtype must be green, amber, paperwhite or color";
                return false;
            }
            cfg.legacy_display = display_subtype_name(legacy);
        }
    }
    if (auto* t = root["keyboard"].as_table()) {
        get(*t, "type", cfg.terminal.keyboard_type);
        get(*t, "layout", cfg.terminal.keyboard_layout);
        if (get(*t, "id", i)) {
            if (i < 0 || i > 0xFF) { error = path + ": keyboard.id must be 0..255"; return false; }
            cfg.terminal.keyboard_id = int(i);
        }
        get(*t, "shift_fkeys", cfg.terminal.shift_fkeys);
        get(*t, "keymap", cfg.terminal.keymap);
    }
    if (auto* t = root["monitor"].as_table()) {
        get(*t, "rc", cfg.rc_file);
        get(*t, "history", cfg.history_file);
    }
    if (auto* t = root["gdb"].as_table()) {
        get(*t, "enabled", cfg.gdb);
        if (get(*t, "port", i)) {
            if (i <= 0 || i > 65535) { error = path + ": gdb.port out of range"; return false; }
            cfg.gdb_port = uint16_t(i);
        }
        get(*t, "wait", cfg.gdb_wait);
    }
    if (auto* t = root["log"].as_table()) {
        get(*t, "levels", cfg.log_spec);
        get(*t, "file", cfg.log_file);
    }
    // `attachment`, or `host` in [twinax] as before there were attachments.
    if (get(root, "attachment", s) && !parse_attachment(s, cfg.attachment)) {
        error = path + ": attachment must be one of " + attachment_ids();
        return false;
    }
    if (auto* t = root["twinax"].as_table()) {
        if (get(*t, "host", s) && !parse_attachment(s, cfg.attachment)) {
            error = path + ": twinax.host must be one of " + attachment_ids();
            return false;
        }
        if (get(*t, "remote", s) && !parse_twinax_remote(s, cfg.twinax)) {
            error = path + ": twinax.remote must be HOST:PORT or [IPV6]:PORT";
            return false;
        }
        if (get(*t, "station_address", i)) cfg.twinax.station_address = unsigned(i);
        if (auto* list = (*t)["station"].as_array()) {
            cfg.twinax.stations.clear();
            for (const auto& node : *list) {
                const toml::table* st = node.as_table();
                if (!st) { error = path + ": [[twinax.station]] entries must be tables"; return false; }
                StationConfig sc;
                if (!get(*st, "address", i) || i < 0 || i > 6) {
                    error = path + ": twinax.station.address must be 0..6";
                    return false;
                }
                sc.address = unsigned(i);
                if (get(*st, "type", s) && !parse_station_type(s, sc.type)) {
                    error = path + ": twinax.station.type must be display or printer";
                    return false;
                }
                get(*st, "tn5250_device_name", sc.device_name);
                get(*st, "profile", sc.profile);
                get(*st, "tls_min_version", sc.tls_min_version);
                get(*st, "tls_max_version", sc.tls_max_version);
                get(*st, "host", sc.host);
                if (get(*st, "port", i)) {
                    if (i <= 0 || i > 65535) { error = path + ": twinax.station.port out of range"; return false; }
                    sc.port = uint16_t(i);
                }
                get(*st, "tls_cert_sha256", sc.tls_cert_sha256);
                get(*st, "tls_verify", sc.tls_verify);
                if (auto v = (*st)["tls"].value<bool>()) sc.tls = *v ? 1 : 0;
                cfg.twinax.stations.push_back(sc);
            }
        }
    }
    if (auto* t = root["tn5250"].as_table()) {
        get(*t, "host", cfg.tn5250.host);
        if (get(*t, "port", i)) {
            if (i <= 0 || i > 65535) { error = path + ": tn5250.port out of range"; return false; }
            cfg.tn5250.port = uint16_t(i);
        }
        get(*t, "device_name", cfg.tn5250.device_name);
        get(*t, "terminal_type", cfg.tn5250.terminal_type);
        get(*t, "tls", cfg.tn5250.tls);
        if (get(*t, "tls_verify", b)) {
            cfg.tn5250.tls_verify = b ? TlsVerify::System : TlsVerify::None;
        } else if (get(*t, "tls_verify", s) && !parse_tls_verify(s, cfg.tn5250.tls_verify)) {
            error = path + ": tn5250.tls_verify must be \"system\" or \"none\"";
            return false;
        }
        get(*t, "tls_cert_sha256", cfg.tn5250.tls_cert_sha256);
        if (get(*t, "tls_min_version", s) &&
            (!parse_tls_version(s, cfg.tn5250.tls_min_version) || cfg.tn5250.tls_min_version == TlsVersion::Any)) {
            error = path + ": tn5250.tls_min_version must be \"ssl3\", \"1.0\", \"1.1\", \"1.2\" or \"1.3\"";
            return false;
        }
        if (get(*t, "tls_max_version", s) && !parse_tls_version(s, cfg.tn5250.tls_max_version)) {
            error = path + ": tn5250.tls_max_version must be \"ssl3\", \"1.0\", \"1.1\", \"1.2\", \"1.3\" or \"any\"";
            return false;
        }
        get(*t, "ca_file", cfg.tn5250.ca_file);
        get(*t, "codepage", cfg.tn5250.codepage);
        if (auto* env = (*t)["env"].as_table()) {
            for (const auto& kv : *env) {
                if (auto v = kv.second.value<std::string>()) cfg.tn5250.env[std::string(kv.first.str())] = *v;
            }
        }
    }
    return true;
}


std::string usage_text(const char* argv0) {
    std::string u = format("usage: %s [options]\n", argv0);
    u += R"(
Machine:
  -m, --model NAME          terminal model or one of its variants, e.g. 3477,
                            3487-HC (default 3477; see --list-models)
  -r, --rom-dir DIR         directory holding ROM images (default ./roms)
      --allow-bad-rom       load ROM dumps that are known to be defective
      --unmapped POLICY     unexpected accesses: stop (default), log, ignore
      --speed PCT           percent of nominal clock; 0 = unthrottled
  -c, --config FILE         TOML configuration file

Unit options:
      --phosphor NAME       the tube of a monochrome variant: green (default),
                            amber, paperwhite. Only the picture changes
      --display SUBTYPE     as in older versions: green, amber, paperwhite
                            (white) = that phosphor on the model's monochrome
                            variant; color = its colour variant
      --green, --amber, --paperwhite, --color   shorthands for --display
      --no-crt              sharp pixels instead of CRT scan-line rendering
      --no-sound            the terminal's alarm and clicker make no sound (by
                            default a GUI plays them on the host's audio output)
      --keyboard TYPE       122 (terminal, default) or enhanced
      --keyboard-layout L   keyboard country/layout, selects the terminal's
                            language (default us; see docs/keyboard.md)
      --keyboard-id ID      override the country ID byte (hex)
      --no-shift-fkeys      do not enter F13-F24 as Shift+F1..F12 (122-key)
      --keymap MAP          host keymap: pcomm (default; IBM Personal
                            Communications 5250 layout), mac (pcomm with
                            Return as Enter and keypad Enter as Field
                            Exit), unicomp (pcomm plus the keys of the
                            Unicomp PC/5250 keyboard), tn5250 (Return as
                            Enter, functions on Ctrl and Alt chords: no
                            Right Ctrl or keypad needed), positional, or a
                            TOML file (see keymaps/ and docs/keyboard.md)
      --straps HEX          override the configuration strap byte (display
                            type and boot mode; see docs/bringup-3477.md and
                            docs/bringup-3486.md)
      --eeprom FILE         I2C EEPROM image (monitor alignment values);
                            created on the first write. Without it the EEPROM
                            is ephemeral (starts blank, discarded at exit)
      --nvram FILE          battery-backed RAM image (holds the setup
                            configuration); loaded at power-on, saved at exit.
                            Without it the RAM starts cleared every time
      --printer-pages DIR   a printer on the parallel port (a LaserJet III
                            that also takes IBM Proprinter commands): each
                            printed page goes to DIR as page-NNNN.bmp
      --printer-tray DIR    the printer, its jobs kept in an output tray in DIR
                            (raw bytes and job.toml per job; docs/output-tray.md)
      --printer-capture FILE
                            also append the raw bytes the terminal sends the
                            printer to FILE
      --mouse               experimental: plug a PS/2 mouse into the
                            pointing-device port of a 3486/3487; any other
                            model does not start with it. The front end
                            forwards the host's mouse; see
                            docs/bringup-3486.md
      --no-vdo-shim         do not stand in for the unmodelled video
                            signature of the power-on display test (POST then
                            stops at VDO); see docs/bringup-3477.md
      --no-alignment-shim   3486/3487 colour: do not mark the monitor
                            alignment done in the EEPROM (the unit then shows
                            its alignment pattern and stays off line); see
                            docs/bringup-3486.md
      --set NAME=on|off     a switch the model declares (see --list-models);
                            the two above are --set vdo-shim=off and
                            --set alignment-shim=off
      --list-keyboards      list keyboard layouts and their IDs

Front end and monitor:
      --headless            no window; the monitor runs on stdin/stdout
      --scale N             window size factor (default 1, aspect-corrected)
      --rc FILE             run monitor commands from FILE at start-up
      --batch               exit after the rc file (implies --headless)
  -S, --stopped             start with the CPU stopped at the reset vector
      --history FILE        monitor history file

Debugging:
      --gdb[=PORT]          start a GDB remote stub (default port 1234)
      --gdb-wait[=PORT]     the same, and stay stopped until a debugger attaches
      --log SPEC            log levels, e.g. "info" or "bus=debug,mmio=trace"
      --log-file FILE       also write log output to FILE

Host link:
      --attachment KIND     how the line reaches a host, one of
                            @ATTACHMENTS@
                            (default none; docs/architecture.md,
                            "Attachments"); --twinax-host is the old name
      --twinax-remote HOST:PORT
                            where the controller of a cable-level
                            attachment listens ([IPV6]:PORT for an IPv6
                            address), e.g. --attachment twx1
                            --twinax-remote ctl.example:5251
                            (docs/twinax-link.md)
      --station ADDR[:TYPE[:DEVNAME]]
                            a station address the terminal answers on, 0..6;
                            TYPE display (default) or printer; repeatable,
                            e.g. --station 0:display --station 1:printer
      --station-address N   single display station address (default 0)
      --tn5250-host HOST    TN5250 server
      --tn5250-port PORT    (default 23)
      --tn5250-device NAME  device name (DEVNAME)
      --tn5250-type TYPE    terminal type for every display station (default:
                            derived, 3477 colour IBM-3477-FC, mono IBM-3477-FG)
      --tn5250-tls          use TLS (servers listen on port 992 by convention)
      --tn5250-tls-verify MODE
                            system (default: the host's certificate store
                            plus --tn5250-ca, and the host name) or none
      --tn5250-tls-insecure accept any server certificate (= verify none);
                            its SHA-256 fingerprint is logged
      --tn5250-tls-pin HASH accept only the server certificate with this
                            SHA-256 fingerprint (AB:CD:... or abcd...), even
                            if it does not chain to a trusted CA
      --tn5250-ca FILE      extra trusted CA certificates (PEM) for TLS
      --tn5250-tls-min VER  oldest protocol to offer: ssl3, 1.0, 1.1, 1.2
                            (default) or 1.3; lower it for old IBM i/OS/400
      --tn5250-tls-max VER  newest protocol to offer (default: newest known)
      --tn5250-codepage CP  EBCDIC code page (default 37)
      --tn5250-env N=V      extra NEW-ENVIRON variable (repeatable)

Other:
      --list-models         list known models and exit
      --check-roms          verify the model's ROM images and exit
      --dump-config         print the effective configuration as TOML
  -h, --help                this text
  -V, --version             version
)";
    const size_t at = u.find("@ATTACHMENTS@");
    u.replace(at, std::strlen("@ATTACHMENTS@"), attachment_ids());
    return u;
}

bool parse_command_line(int argc, char** argv, AppConfig& cfg, std::string& error) {
    // Pass 1: configuration file.
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        std::string file;
        if ((a == "-c" || a == "--config") && i + 1 < argc) file = argv[i + 1];
        else if (starts_with(a, "--config=")) file = a.substr(9);
        if (!file.empty() && !load_config_file(file, cfg, error)) return false;
    }

    // Pass 2: everything else.
    bool cli_stations = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        std::string value;
        bool has_inline = false;
        if (starts_with(a, "--")) {
            const auto eq = a.find('=');
            if (eq != std::string::npos) {
                value = a.substr(eq + 1);
                a = a.substr(0, eq);
                has_inline = true;
            }
        }
        auto need = [&](std::string& out) -> bool {
            if (has_inline) { out = value; return true; }
            if (i + 1 >= argc) { error = "option " + a + " needs a value"; return false; }
            out = argv[++i];
            return true;
        };
        std::string v;

        if (a == "-h" || a == "--help") cfg.show_help = true;
        else if (a == "-V" || a == "--version") cfg.show_version = true;
        else if (a == "--list-models") cfg.list_models = true;
        else if (a == "--check-roms") cfg.check_roms = true;
        else if (a == "--list-keyboards") cfg.list_keyboards = true;
        else if (a == "-c" || a == "--config") { if (!need(v)) return false; }
        else if (a == "-m" || a == "--model") { if (!need(cfg.model)) return false; }
        else if (a == "-r" || a == "--rom-dir") { if (!need(cfg.rom_dir)) return false; }
        else if (a == "--allow-bad-rom") cfg.allow_bad_rom = true;
        else if (a == "--unmapped") {
            if (!need(v)) return false;
            if (!parse_unmapped_policy(v, cfg.unmapped)) { error = "--unmapped must be stop, log or ignore"; return false; }
        } else if (a == "--speed") {
            if (!need(v)) return false;
            uint64_t n;
            if (v == "max") n = 0;
            else if (!parse_uint(v, n)) { error = "--speed needs a percentage"; return false; }
            cfg.speed_percent = unsigned(n);
        } else if (a == "--display" || a == "--subtype") {
            if (!need(v)) return false;
            DisplaySubtype legacy;
            if (!parse_display_subtype(v, legacy)) {
                error = "--display must be green, amber, paperwhite or color";
                return false;
            }
            cfg.legacy_display = display_subtype_name(legacy);
        } else if (a == "--phosphor") { if (!need(cfg.terminal.phosphor)) return false; }
        else if (a == "--no-crt") cfg.crt = false;
        else if (a == "--no-sound") cfg.sound = false;
        else if (a == "--green") cfg.legacy_display = "green";
        else if (a == "--amber") cfg.legacy_display = "amber";
        else if (a == "--paperwhite" || a == "--white") cfg.legacy_display = "paperwhite";
        else if (a == "--color" || a == "--colour") cfg.legacy_display = "color";
        else if (a == "--keyboard") { if (!need(cfg.terminal.keyboard_type)) return false; }
        else if (a == "--keyboard-layout") { if (!need(cfg.terminal.keyboard_layout)) return false; }
        else if (a == "--keyboard-id") {
            if (!need(v)) return false;
            uint64_t n;
            if (!parse_uint(v, n, 16) || n > 0xFF) { error = "--keyboard-id must be a hex byte"; return false; }
            cfg.terminal.keyboard_id = int(n);
        } else if (a == "--no-shift-fkeys") cfg.terminal.shift_fkeys = false;
        else if (a == "--keymap") { if (!need(cfg.terminal.keymap)) return false; }
        else if (a == "--straps") {
            if (!need(v)) return false;
            uint64_t n;
            if (!parse_uint(v, n, 16) || n > 0xFF) { error = "--straps must be a hex byte"; return false; }
            cfg.terminal.straps = int(n);
        } else if (a == "--eeprom") { if (!need(cfg.terminal.eeprom_path)) return false; }
        else if (a == "--nvram") { if (!need(cfg.terminal.nvram_path)) return false; }
        else if (a == "--printer-pages") { if (!need(cfg.printer_pages)) return false; }
        else if (a == "--printer-tray") { if (!need(cfg.printer_tray)) return false; }
        else if (a == "--printer-capture") { if (!need(cfg.printer_capture)) return false; }
        else if (a == "--no-vdo-shim") cfg.terminal.switches["vdo-shim"] = false;
        else if (a == "--no-alignment-shim") cfg.terminal.switches["alignment-shim"] = false;
        else if (a == "--set") {
            // A switch the model declares: NAME=on|off (see --list-models).
            if (!need(v)) return false;
            const size_t eq = v.find('=');
            const std::string state = eq == std::string::npos ? std::string("on") : to_lower(v.substr(eq + 1));
            if (eq == 0 || (state != "on" && state != "off")) {
                error = "--set needs NAME=on or NAME=off";
                return false;
            }
            cfg.terminal.switches[v.substr(0, eq)] = state == "on";
        }
        else if (a == "--mouse") cfg.terminal.pointing_device = "mouse";
        else if (a == "--headless") cfg.headless = true;
        else if (a == "--scale") {
            if (!need(v)) return false;
            uint64_t n;
            if (!parse_uint(v, n) || n < 1 || n > 8) { error = "--scale must be 1..8"; return false; }
            cfg.scale = int(n);
        } else if (a == "--rc") { if (!need(cfg.rc_file)) return false; }
        else if (a == "--batch") { cfg.batch = true; cfg.headless = true; }
        else if (a == "-S" || a == "--stopped") cfg.start_stopped = true;
        else if (a == "--history") { if (!need(cfg.history_file)) return false; }
        else if (a == "--gdb") {
            cfg.gdb = true;
            if (has_inline && !parse_port(value, cfg.gdb_port)) { error = "bad --gdb port"; return false; }
        } else if (a == "--gdb-wait") {
            cfg.gdb = true;
            cfg.gdb_wait = true;
            if (has_inline && !parse_port(value, cfg.gdb_port)) { error = "bad --gdb-wait port"; return false; }
        }
        else if (a == "--log") { if (!need(cfg.log_spec)) return false; }
        else if (a == "--log-file") { if (!need(cfg.log_file)) return false; }
        else if (a == "--attachment" || a == "--twinax-host") {
            if (!need(v)) return false;
            if (!parse_attachment(v, cfg.attachment)) { error = a + " must be one of " + attachment_ids(); return false; }
        } else if (a == "--twinax-remote") {
            if (!need(v)) return false;
            if (!parse_twinax_remote(v, cfg.twinax)) { error = "--twinax-remote wants HOST:PORT or [IPV6]:PORT"; return false; }
        } else if (a == "--station-address") {
            if (!need(v)) return false;
            uint64_t n;
            if (!parse_uint(v, n) || n > 6) { error = "--station-address must be 0..6"; return false; }
            cfg.twinax.station_address = unsigned(n);
        } else if (a == "--station") {
            if (!need(v)) return false;
            StationConfig sc;
            if (!parse_station_spec(v, sc, error)) return false;
            if (!cli_stations) cfg.twinax.stations.clear();  // the command line replaces the file's list
            cli_stations = true;
            cfg.twinax.stations.push_back(sc);
        } else if (a == "--tn5250-host") { if (!need(cfg.tn5250.host)) return false; }
        else if (a == "--tn5250-port") {
            if (!need(v)) return false;
            if (!parse_port(v, cfg.tn5250.port)) { error = "bad --tn5250-port"; return false; }
        } else if (a == "--tn5250-device") { if (!need(cfg.tn5250.device_name)) return false; }
        else if (a == "--tn5250-type") { if (!need(cfg.tn5250.terminal_type)) return false; }
        else if (a == "--tn5250-tls") cfg.tn5250.tls = true;
        else if (a == "--tn5250-tls-insecure" || a == "--tn5250-no-verify") cfg.tn5250.tls_verify = TlsVerify::None;
        else if (a == "--tn5250-tls-verify") {
            if (!need(v)) return false;
            if (!parse_tls_verify(v, cfg.tn5250.tls_verify)) { error = "--tn5250-tls-verify must be system or none"; return false; }
        } else if (a == "--tn5250-tls-min") {
            if (!need(v)) return false;
            if (!parse_tls_version(v, cfg.tn5250.tls_min_version) || cfg.tn5250.tls_min_version == TlsVersion::Any) {
                error = "--tn5250-tls-min must be ssl3, 1.0, 1.1, 1.2 or 1.3";
                return false;
            }
        } else if (a == "--tn5250-tls-max") {
            if (!need(v)) return false;
            if (!parse_tls_version(v, cfg.tn5250.tls_max_version)) {
                error = "--tn5250-tls-max must be ssl3, 1.0, 1.1, 1.2, 1.3 or any";
                return false;
            }
        } else if (a == "--tn5250-tls-pin") {
            if (!need(cfg.tn5250.tls_cert_sha256)) return false;
            Sha256Digest d;
            if (!parse_sha256_fingerprint(cfg.tn5250.tls_cert_sha256, d)) {
                error = "--tn5250-tls-pin needs a SHA-256 fingerprint (32 hex bytes, colons optional)";
                return false;
            }
        }
        else if (a == "--tn5250-ca") { if (!need(cfg.tn5250.ca_file)) return false; }
        else if (a == "--tn5250-codepage") { if (!need(cfg.tn5250.codepage)) return false; }
        else if (a == "--tn5250-env") {
            if (!need(v)) return false;
            if (!parse_env(v, cfg.tn5250, error)) return false;
        } else if (a == "--dump-config") {
            // handled by main after parsing
        } else {
            error = "unknown option '" + a + "' (see --help)";
            return false;
        }
    }
    return true;
}

std::string config_to_toml(const AppConfig& cfg) {
    toml::table root{
        {"model", cfg.model},
        {"rom_dir", cfg.rom_dir},
        {"allow_bad_rom", cfg.allow_bad_rom},
        {"emulator", toml::table{
            {"unmapped", unmapped_policy_name(cfg.unmapped)},
            {"speed", int64_t(cfg.speed_percent)},
            {"headless", cfg.headless},
            {"scale", int64_t(cfg.scale)},
            {"start_stopped", cfg.start_stopped},
            {"eeprom", cfg.terminal.eeprom_path},
            {"nvram", cfg.terminal.nvram_path},
            {"printer_pages", cfg.printer_pages},
            {"printer_tray", cfg.printer_tray},
            {"printer_capture", cfg.printer_capture},
        }},
        {"display", toml::table{{"phosphor", cfg.terminal.phosphor},
                                {"subtype", cfg.legacy_display},
                                {"crt", cfg.crt},
                                {"crt_beam", cfg.crt_beam}}},
        {"sound", toml::table{{"enabled", cfg.sound}}},
        {"keyboard", toml::table{
            {"type", cfg.terminal.keyboard_type},
            {"layout", cfg.terminal.keyboard_layout},
            {"shift_fkeys", cfg.terminal.shift_fkeys},
            {"keymap", cfg.terminal.keymap},
        }},
        {"monitor", toml::table{{"rc", cfg.rc_file}, {"history", cfg.history_file}}},
        {"gdb", toml::table{{"enabled", cfg.gdb}, {"port", int64_t(cfg.gdb_port)}, {"wait", cfg.gdb_wait}}},
        {"log", toml::table{{"levels", cfg.log_spec}, {"file", cfg.log_file}}},
        {"twinax", toml::table{
            {"station_address", int64_t(cfg.twinax.station_address)},
        }},
    };
    root.insert("attachment", cfg.attachment);
    toml::table env;
    for (const auto& kv : cfg.tn5250.env) env.insert(kv.first, kv.second);
    if (!cfg.terminal.switches.empty()) {
        toml::table options;
        for (const auto& kv : cfg.terminal.switches) options.insert(kv.first, kv.second);
        root["emulator"].as_table()->insert("options", options);
    }
    root.insert("tn5250", toml::table{
        {"host", cfg.tn5250.host},
        {"port", int64_t(cfg.tn5250.port)},
        {"device_name", cfg.tn5250.device_name},
        {"terminal_type", cfg.tn5250.terminal_type},
        {"tls", cfg.tn5250.tls},
        {"tls_verify", tls_verify_name(cfg.tn5250.tls_verify)},
        {"tls_cert_sha256", cfg.tn5250.tls_cert_sha256},
        {"tls_min_version", tls_version_name(cfg.tn5250.tls_min_version)},
        {"tls_max_version", tls_version_name(cfg.tn5250.tls_max_version)},
        {"ca_file", cfg.tn5250.ca_file},
        {"codepage", cfg.tn5250.codepage},
        {"env", env},
    });
    if (cfg.twinax.remote_port)
        root["twinax"].as_table()->insert(
            "remote", format(cfg.twinax.remote_host.find(':') != std::string::npos ? "[%s]:%u" : "%s:%u",
                             cfg.twinax.remote_host.c_str(), cfg.twinax.remote_port));
    if (!cfg.twinax.stations.empty()) {
        toml::array stations;
        for (const StationConfig& sc : cfg.twinax.stations) {
            toml::table st{{"address", int64_t(sc.address)}, {"type", station_type_name(sc.type)}};
            if (!sc.device_name.empty()) st.insert("tn5250_device_name", sc.device_name);
            if (!sc.profile.empty()) st.insert("profile", sc.profile);
            if (!sc.tls_min_version.empty()) st.insert("tls_min_version", sc.tls_min_version);
            if (!sc.tls_max_version.empty()) st.insert("tls_max_version", sc.tls_max_version);
            if (!sc.host.empty()) st.insert("host", sc.host);
            if (sc.port) st.insert("port", int64_t(sc.port));
            if (!sc.tls_cert_sha256.empty()) st.insert("tls_cert_sha256", sc.tls_cert_sha256);
            if (!sc.tls_verify.empty()) st.insert("tls_verify", sc.tls_verify);
            if (sc.tls >= 0) st.insert("tls", sc.tls != 0);
            stations.push_back(std::move(st));
        }
        root["twinax"].as_table()->insert("station", std::move(stations));
    }
    if (cfg.terminal.straps >= 0)
        root["emulator"].as_table()->insert("straps", int64_t(cfg.terminal.straps));
    if (cfg.terminal.keyboard_id >= 0)
        root["keyboard"].as_table()->insert("id", int64_t(cfg.terminal.keyboard_id));
    std::ostringstream os;
    os << root << "\n";
    return os.str();
}

} // namespace em34xx
