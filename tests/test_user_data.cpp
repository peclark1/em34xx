// SPDX-License-Identifier: GPL-3.0-or-later
// The end-user GUI's data: the user folder (config/user_dirs.hpp), settings
// (config/settings.hpp) and connection profiles (config/profile.hpp).
#include "config/profile.hpp"
#include "config/settings.hpp"
#include "config/user_dirs.hpp"
#include "models/model.hpp"
#include "tray/output_tray.hpp"
#include "util/fingerprint.hpp"
#include "util/sha256.hpp"

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <random>

using namespace em34xx;
namespace fs = std::filesystem;

namespace {

// A fresh directory under the system temp folder, removed afterwards.
struct TempRoot {
    fs::path path;
    TempRoot() {
        std::random_device rd;
        path = fs::temp_directory_path() / ("em34xx_userdata_" + std::to_string(rd()));
        fs::remove_all(path);
        fs::create_directories(path);
    }
    ~TempRoot() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    std::string str() const { return path.string(); }
};

void write_bytes(const fs::path& p, const std::vector<uint8_t>& data) {
    std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
}

Sha256Digest digest(uint8_t seed) {
    Sha256Digest d{};
    for (size_t i = 0; i < d.size(); ++i) d[i] = uint8_t(seed + i);
    return d;
}

} // namespace

TEST_CASE("user folder: layout under an injected root") {
    TempRoot tmp;
    const std::string root = user_dirs_root(tmp.str());
    CHECK(fs::path(root) == tmp.path / "em34xx");
    UserDirs dirs(root);
    CHECK(fs::path(dirs.roms()) == tmp.path / "em34xx" / "roms");
    CHECK(fs::path(dirs.profiles()) == tmp.path / "em34xx" / "profiles");
    CHECK(fs::path(dirs.settings_file()) == tmp.path / "em34xx" / "settings.toml");
    CHECK(fs::path(dirs.keymap_file()) == tmp.path / "em34xx" / "keymap.toml");
    CHECK(fs::path(dirs.nvram_file("3477")) == tmp.path / "em34xx" / "3477.nvram");
    std::string err;
    REQUIRE(dirs.ensure(err));
    CHECK(fs::is_directory(dirs.roms()));
    CHECK(fs::is_directory(dirs.profiles()));
    CHECK(dirs.ensure(err));   // idempotent
}

TEST_CASE("user folder: profile files") {
    TempRoot tmp;
    UserDirs dirs(user_dirs_root(tmp.str()));
    std::string err;
    REQUIRE(dirs.ensure(err));
    CHECK(dirs.list_profiles().empty());
    Profile p;
    p.session(0).host = "pub400.com";
    REQUIRE(save_profile(dirs.profile_path("beta"), p, err));
    REQUIRE(save_profile(dirs.profile_path("Alpha"), p, err));
    std::ofstream(fs::path(dirs.profiles()) / "notes.txt") << "not a profile";
    CHECK(dirs.list_profiles() == std::vector<std::string>{"Alpha", "beta"});

    CHECK(dirs.unique_profile_name("gamma") == "gamma");
    CHECK(dirs.unique_profile_name("beta") == "beta (2)");
    REQUIRE(dirs.copy_profile("beta", dirs.unique_profile_name("beta"), err));
    CHECK(dirs.unique_profile_name("beta") == "beta (3)");
    CHECK_FALSE(dirs.copy_profile("beta", "Alpha", err));
    CHECK(err.find("already exists") != std::string::npos);

    REQUIRE(dirs.rename_profile("beta (2)", "Delta", err));
    CHECK_FALSE(dirs.rename_profile("Delta", "Alpha", err));
    REQUIRE(dirs.rename_profile("Alpha", "ALPHA", err));   // case-only rename
    CHECK_FALSE(dirs.rename_profile("Delta", "a/b", err));
    REQUIRE(dirs.delete_profile("Delta", err));
    CHECK_FALSE(dirs.delete_profile("Delta", err));
    CHECK(dirs.list_profiles() == std::vector<std::string>{"ALPHA", "beta"});

    std::string why;
    CHECK(UserDirs::valid_profile_name("PUB400 (TLS)", why));
    CHECK(UserDirs::valid_profile_name("Zürich", why));
    CHECK_FALSE(UserDirs::valid_profile_name("", why));
    CHECK_FALSE(UserDirs::valid_profile_name("a:b", why));
    CHECK_FALSE(UserDirs::valid_profile_name("name.", why));
    CHECK_FALSE(UserDirs::valid_profile_name("CON", why));
    CHECK_FALSE(UserDirs::valid_profile_name("nul.txt", why));
}

TEST_CASE("user folder: a profile's output tray follows a rename and goes with a delete") {
    TempRoot tmp;
    UserDirs dirs(user_dirs_root(tmp.str()));
    std::string err;
    REQUIRE(dirs.ensure(err));
    Profile p;
    p.session(0).host = "pub400.com";
    REQUIRE(save_profile(dirs.profile_path("work"), p, err));
    fs::create_directories(fs::u8path(output_tray_dir(dirs.root(), "work")) / "20261201-102233-001");
    REQUIRE(dirs.rename_profile("work", "Work", err));   // case only
    CHECK(fs::exists(fs::u8path(output_tray_dir(dirs.root(), "Work")) / "20261201-102233-001"));
    REQUIRE(dirs.rename_profile("Work", "office", err));
    CHECK(fs::exists(fs::u8path(output_tray_dir(dirs.root(), "office")) / "20261201-102233-001"));
    CHECK_FALSE(fs::exists(fs::u8path(output_tray_dir(dirs.root(), "Work"))));
    REQUIRE(dirs.delete_profile("office", err));
    CHECK_FALSE(fs::exists(fs::u8path(output_tray_dir(dirs.root(), "office"))));
}

TEST_CASE("user folder: which model a front end starts as") {
    TempRoot tmp;
    UserDirs dirs(user_dirs_root(tmp.str()));
    std::string err;
    REQUIRE(dirs.ensure(err));
    const Model* m3477 = find_model("3477");
    const Model* m3486 = find_model("3486");
    const Model* m3487 = find_model("3487");
    REQUIRE(m3477);
    REQUIRE(m3486);
    REQUIRE(m3487);

    // No ROMs: nothing can start, whatever is wanted; a wanted runnable
    // model is reported so that its files can be named.
    CHECK(ready_models(dirs.roms()).empty());
    StartModel sm = choose_start_model("", dirs.roms());
    CHECK(sm.model == nullptr);
    CHECK(sm.wanted_unready == nullptr);
    sm = choose_start_model("3487", dirs.roms());
    CHECK(sm.model == nullptr);
    CHECK(sm.wanted_unready == m3487);
    const std::string text = unusable_roms_text(*m3487, dirs.roms());
    CHECK(text.find(m3487->info().roms[0].file) != std::string::npos);
    CHECK(text.find("missing") != std::string::npos);
    CHECK(unusable_roms(*m3477, dirs.roms()).size() == m3477->info().roms.size());

    // The 3486 and the 3487 run their own firmware levels: with the 3487's
    // image only (right size, unknown hash: usable) the 3487 alone is
    // ready; with the 3486's too, both are, and the 3477 is not.
    const RomSpec& r3487 = m3487->info().roms[0];
    const RomSpec& r3486 = m3486->info().roms[0];
    CHECK(r3486.file != r3487.file);
    write_bytes(fs::path(dirs.roms()) / r3487.file, std::vector<uint8_t>(r3487.size, 0x11));
    REQUIRE(ready_models(dirs.roms()).size() == 1);
    CHECK(ready_models(dirs.roms())[0] == m3487);
    CHECK(unusable_roms_text(*m3486, dirs.roms()).find(r3486.file) != std::string::npos);
    write_bytes(fs::path(dirs.roms()) / r3486.file, std::vector<uint8_t>(r3486.size, 0x11));
    const auto ready = ready_models(dirs.roms());
    REQUIRE(ready.size() == 2);
    CHECK(ready[0] == m3486);
    CHECK(ready[1] == m3487);
    CHECK(unusable_roms_text(*m3487, dirs.roms()).empty());
    sm = choose_start_model("", dirs.roms());
    CHECK(sm.model == m3486);
    CHECK(sm.wanted_unready == nullptr);
    sm = choose_start_model("3487", dirs.roms());
    CHECK(sm.model == m3487);
    CHECK(sm.wanted_unready == nullptr);
    // A profile for the 3477: it is named as wanted, and a ready model is
    // still offered to start with.
    sm = choose_start_model("3477", dirs.roms());
    CHECK(sm.model == m3486);
    CHECK(sm.wanted_unready == m3477);
    // Only one of the 3477's two images: still not ready, and only the
    // other one is listed.
    const RomSpec& first = m3477->info().roms[0];
    write_bytes(fs::path(dirs.roms()) / first.file, std::vector<uint8_t>(first.size, 0x22));
    CHECK_FALSE(model_roms_ready(*m3477, dirs.roms()));
    const auto lacking = unusable_roms(*m3477, dirs.roms());
    REQUIRE(lacking.size() == m3477->info().roms.size() - 1);
    CHECK(lacking[0].spec.file != first.file);
    // The 3477's variants run different firmware: with the monochrome
    // pair only, the colour unit is not ready and names its own files.
    for (const RomSpec& spec : m3477->info().roms)
        write_bytes(fs::path(dirs.roms()) / spec.file, std::vector<uint8_t>(spec.size, 0x22));
    const ModelVariant* fg = m3477->find_variant("3477-FG");
    const ModelVariant* fc = m3477->find_variant("3477-FC");
    REQUIRE(fg);
    REQUIRE(fc);
    CHECK(model_roms_ready(*m3477, dirs.roms()));
    CHECK(model_roms_ready(*m3477, dirs.roms(), fg));
    CHECK_FALSE(model_roms_ready(*m3477, dirs.roms(), fc));
    CHECK(first_ready_variant(*m3477, dirs.roms()) == fg);
    CHECK(unusable_roms(*m3477, dirs.roms()).empty());
    const auto colour_lacking = unusable_roms(*m3477, dirs.roms(), fc);
    REQUIRE(colour_lacking.size() == fc->roms.size());
    CHECK(colour_lacking[0].model == "3477-FC");
    CHECK(unusable_roms_text(*m3477, dirs.roms(), fc).find(fc->roms[0].file) != std::string::npos);
    sm = choose_start_model("3477", dirs.roms());
    CHECK(sm.model == m3477);
    CHECK(sm.variant == fg);
    sm = choose_start_model("3477-FC", dirs.roms());
    CHECK(sm.model == m3477);              // something that can run: its monochrome variant
    CHECK(sm.variant == fg);
    CHECK(sm.wanted_unready == m3477);
    CHECK(sm.wanted_variant == fc);
    // With the colour pair only, a bare "3477" starts the colour unit.
    for (const RomSpec& spec : m3477->info().roms) fs::remove(fs::path(dirs.roms()) / spec.file);
    for (const RomSpec& spec : fc->roms)
        write_bytes(fs::path(dirs.roms()) / spec.file, std::vector<uint8_t>(spec.size, 0x33));
    sm = choose_start_model("3477", dirs.roms());
    CHECK(sm.model == m3477);
    CHECK(sm.variant == fc);
    sm = choose_start_model("3477-FG", dirs.roms());
    CHECK(sm.wanted_unready == m3477);
    CHECK(sm.wanted_variant == fg);
    // The ROM table lists the colour unit's images under its own name.
    size_t fc_rows = 0;
    for (const RomStatusRow& r : rom_status(dirs.roms())) fc_rows += r.model == "3477-FC";
    CHECK(fc_rows == fc->roms.size());
    // Unknown and not yet runnable names are no preference.
    sm = choose_start_model("3489", dirs.roms());
    CHECK(sm.model == m3477);
    CHECK(sm.wanted_unready == nullptr);
    sm = choose_start_model("no-such-model", dirs.roms());
    CHECK(sm.model == m3477);
    CHECK(sm.wanted_unready == nullptr);
}

TEST_CASE("user folder: ROM status and import") {
    TempRoot tmp;
    UserDirs dirs(user_dirs_root(tmp.str()));
    std::string err;
    REQUIRE(dirs.ensure(err));
    const Model* m3477 = find_model("3477");
    REQUIRE(m3477);
    CHECK_FALSE(model_roms_ready(*m3477, dirs.roms()));
    const auto rows = rom_status(dirs.roms());
    size_t rows3477 = 0;
    for (const RomStatusRow& r : rows) {
        CHECK(r.status.state == RomFileStatus::State::Missing);
        if (r.model == "3477") ++rows3477;
    }
    CHECK(rows3477 == m3477->info().roms.size());
    // Models without a good dump are not asked for.
    for (const RomStatusRow& r : rows) CHECK(r.model != "3489");

    // An image of the right size with an unknown hash, imported under its own
    // name: it is "unknown hash", which still runs.
    const RomSpec& spec = m3477->info().roms[0];
    std::vector<uint8_t> data(spec.size, 0x5A);
    const fs::path src = tmp.path / spec.file;
    write_bytes(src, data);
    std::string stored, note;
    REQUIRE(dirs.import_rom(src.string(), stored, note, err));
    CHECK(stored == spec.file);
    CHECK(note.find("hash is not known") != std::string::npos);
    RomFileStatus st = check_rom_file(dirs.roms(), spec, m3477->info().known_bad_roms);
    CHECK(st.state == RomFileStatus::State::UnknownHash);
    CHECK(st.sha256 == sha256_hex(data.data(), data.size()));
    CHECK(st.usable());

    // Wrong size.
    write_bytes(fs::path(dirs.roms()) / spec.file, std::vector<uint8_t>(16, 0));
    st = check_rom_file(dirs.roms(), spec, m3477->info().known_bad_roms);
    CHECK(st.state == RomFileStatus::State::WrongSize);
    CHECK(st.note.find("16 bytes") != std::string::npos);
    CHECK_FALSE(st.usable());

    // Importing over an existing image replaces it and leaves no temporary.
    REQUIRE(dirs.import_rom(src.string(), stored, note, err));
    CHECK(check_rom_file(dirs.roms(), spec, m3477->info().known_bad_roms).state ==
          RomFileStatus::State::UnknownHash);
    CHECK_FALSE(fs::exists(fs::path(dirs.roms()) / (spec.file + ".tmp")));

    // A file nobody needs keeps its name.
    const fs::path other = tmp.path / "other.bin";
    write_bytes(other, {1, 2, 3});
    REQUIRE(dirs.import_rom(other.string(), stored, note, err));
    CHECK(stored == "other.bin");
    CHECK(fs::exists(fs::path(dirs.roms()) / "other.bin"));
    REQUIRE(dirs.remove_rom("other.bin", err));
    CHECK_FALSE(fs::exists(fs::path(dirs.roms()) / "other.bin"));
    CHECK_FALSE(dirs.remove_rom("../x", err));

    // The real dumps, when the repository has them: recognised by hash under
    // any name, and then the model is ready.
    const fs::path repo_roms = fs::path(EM34XX_SOURCE_DIR) / "roms";
    bool have_all = true;
    for (const RomSpec& s : m3477->info().roms) have_all = have_all && fs::exists(repo_roms / s.file);
    if (have_all) {
        for (const RomSpec& s : m3477->info().roms) {
            const fs::path renamed = tmp.path / ("dump-" + s.file);
            fs::copy_file(repo_roms / s.file, renamed, fs::copy_options::overwrite_existing);
            INFO(err);
            REQUIRE(dirs.import_rom(renamed.string(), stored, note, err));
            CHECK(stored == s.file);
            CHECK(note.find("known good") != std::string::npos);
            CHECK(check_rom_file(dirs.roms(), s, {}).state == RomFileStatus::State::Good);
        }
        CHECK(model_roms_ready(*m3477, dirs.roms()));
    }
}

TEST_CASE("settings: an old emulator speed is not read or written") {
    AppSettings s;
    std::string err;
    REQUIRE(parse_settings("[emulator]\nspeed = 400\n", "old", s, err));
    CHECK(settings_to_toml(s).find("speed") == std::string::npos);
}

TEST_CASE("settings: defaults, round trip, tolerance") {
    AppSettings s;
    std::string err;
    REQUIRE(parse_settings("", "empty", s, err));
    CHECK(s.zoom == 1.0);
    CHECK_FALSE(s.window.valid);
    CHECK(s.burn_in == BurnSpeed::Slow);   // on unless turned off
    CHECK(s.sound);

    s.startup_open = true;
    s.startup_profile = "PUB400";
    s.tls_min_version = TlsVersion::Tls1_0;
    s.zoom = 1.5;
    s.burn_in = BurnSpeed::Off;
    s.sound = false;
    s.window = {true, -20, 30, 1024, 800, true};
    AppSettings back;
    REQUIRE(parse_settings(settings_to_toml(s), "rt", back, err));
    CHECK(back.burn_in == BurnSpeed::Off);
    CHECK_FALSE(back.sound);
    CHECK(back.startup_open);
    CHECK(back.startup_profile == "PUB400");
    CHECK(back.tls_min_version == TlsVersion::Tls1_0);
    CHECK(back.zoom == 1.5);
    CHECK(back.window.valid);
    CHECK(back.window.x == -20);
    CHECK(back.window.height == 800);
    CHECK(back.window.maximized);

    REQUIRE(parse_settings("[window]\nzoom = 1.7\nunknown = 3\n[display]\nsubtype = \"plaid\"\n", "t", back, err));
    CHECK(back.zoom == 1.5);
    CHECK(snap_zoom(3.0) == 2.0);
    CHECK_FALSE(parse_settings("[window", "bad", back, err));

    TempRoot tmp;
    const std::string path = (tmp.path / "settings.toml").string();
    REQUIRE(load_settings(path, back, err));   // missing file: defaults
    REQUIRE(save_settings(path, s, err));
    REQUIRE(save_settings(path, s, err));      // replaces
    REQUIRE(load_settings(path, back, err));
    CHECK(back.zoom == 1.5);
}

TEST_CASE("profile: TOML round trip and validation") {
    Profile p;
    p.model = "3477";
    p.phosphor = "amber";
    p.crt = false;
    p.session(0) = {"pub400.com", 992, "QPADEV0001", format_sha256_fingerprint(digest(1)), true, {}};
    p.session(0).tls_mode = ProfileTlsMode::Fingerprint;
    p.session(0).tls_min_version = "1.1";
    p.session(1) = {"other.example", 9992, "", format_sha256_fingerprint(digest(9)), false, {}};
    CHECK(p.validate().empty());
    const std::string text = profile_to_toml(p);
    CHECK(text.find("password") == std::string::npos);   // never stored (the comment says "Passwords")
    Profile back;
    std::string err;
    REQUIRE(parse_profile(text, "rt.em34xx", back, err));
    CHECK(back == p);
    CHECK(back.variant == "3477-FG");
    CHECK(back.phosphor == "amber");
    CHECK(text.find("model = '3477-FG'") != std::string::npos);
    CHECK_FALSE(back.crt);
    CHECK(back.session(0).tls);
    CHECK_FALSE(back.session(1).tls);
    Profile changed = p;
    changed.variant = "3477-FC";
    CHECK(changed != p);
    changed = p;
    changed.session(1).tls = true;
    CHECK(changed != p);

    TempRoot tmp;
    const std::string path = (tmp.path / "x.em34xx").string();
    REQUIRE(save_profile(path, p, err));
    REQUIRE(load_profile(path, back, err));
    CHECK(back == p);

    // An unused second session is not written, and reads back unused.
    Profile one;
    one.session(0).host = "pub400.com";
    REQUIRE(parse_profile(profile_to_toml(one), "one", back, err));
    CHECK(back == one);
    CHECK_FALSE(back.session(1).used());

    Profile bad = one;
    bad.session(0).host.clear();
    CHECK(bad.validate().find("session 1") != std::string::npos);
    bad = one;
    bad.session(0).tls_mode = ProfileTlsMode::Fingerprint;
    CHECK(bad.validate().empty());   // no session uses TLS
    bad.session(0).tls = true;
    CHECK_FALSE(bad.validate().empty());
    bad.session(0).cert_sha256 = "zz";
    CHECK_FALSE(bad.validate().empty());
    bad = one;
    bad.session(0).tls = true;
    bad.session(0).tls_min_version = "1.9";
    CHECK_FALSE(bad.validate().empty());
    bad = one;
    bad.session(0).device_name = "ELEVENCHARS";
    CHECK_FALSE(bad.validate().empty());

    CHECK_FALSE(parse_profile("format = 99\n", "new", back, err));
    CHECK(err.find("newer") != std::string::npos);
    CHECK_FALSE(parse_profile("[tls]\nverify = \"maybe\"\n", "v", back, err));
    CHECK_FALSE(parse_profile("[[session]]\nport = 0\n", "p", back, err));
    std::string eight;
    for (int i = 0; i < 8; ++i) eight += "[[session]]\n";
    CHECK_FALSE(parse_profile(eight, "8", back, err));   // more than a cable carries
    CHECK_FALSE(parse_profile("[display]\nsubtype = \"plaid\"\n", "d", back, err));

    // Format 1 (em34xx 0.1): one tls.enabled for every session, no [display].
    REQUIRE(parse_profile("format = 1\nmodel = \"3477\"\n[tls]\nenabled = true\nverify = \"system\"\n"
                          "[[session]]\nhost = \"a\"\nport = 992\n[[session]]\nhost = \"b\"\nport = 992\n",
                          "v1", back, err));
    CHECK(back.session(0).tls);
    CHECK(back.session(1).tls);
    CHECK(back.variant == "3477-FG");
    CHECK(back.phosphor == "green");
    CHECK(back.crt);
    CHECK(profile_to_toml(back).find("format = 3") != std::string::npos);
    // Format 2: a display subtype. Monochrome ones are a phosphor of the
    // model's monochrome variant; colour is its colour variant.
    REQUIRE(parse_profile("format = 2\nmodel = \"3487\"\n[display]\nsubtype = \"paperwhite\"\n"
                          "[[session]]\nhost = \"a\"\n", "v2", back, err));
    CHECK(back.model == "3487");
    CHECK(back.variant == "3487-HG");
    CHECK(back.phosphor == "paperwhite");
    REQUIRE(parse_profile("format = 2\nmodel = \"3487\"\n[display]\nsubtype = \"color\"\n"
                          "[[session]]\nhost = \"a\"\n", "v2c", back, err));
    CHECK(back.variant == "3487-HC");
    CHECK(back.phosphor.empty());
    // A profile that names no variant or phosphor equals one that names the defaults.
    Profile bare, full;
    full.variant = "3477-FG";
    full.phosphor = "green";
    CHECK(bare == full);
}

TEST_CASE("profile: a session's printer settings") {
    Profile p;
    p.model = "3487";
    p.session(0).host = "slonky";
    p.session(1).host = "slonky";
    p.session(1).device_name = "EMPRT02";
    CHECK(p.session(1).printer.is_default());
    CHECK(profile_to_toml(p).find("[session.printer]") == std::string::npos);   // defaults are not written

    p.session(1).printer.paper = "green";
    p.session(1).printer.courier = "Courier Prime";
    CHECK(p.validate().empty());
    const std::string text = profile_to_toml(p);
    CHECK(text.find("paper = 'green'") != std::string::npos);
    Profile back;
    std::string error;
    REQUIRE(parse_profile(text, "x", back, error));
    CHECK(back == p);
    CHECK(back.session(1).printer.paper == "green");
    CHECK(back.session(1).printer.courier == "Courier Prime");
    CHECK(back.session(1).printer.univers.empty());

    // A printout's session; no session: the first one that is set.
    CHECK(p.printer_for("Session 2").paper == "green");
    CHECK(p.printer_for("Session 1").paper.empty());
    CHECK(p.printer_for("").paper == "green");
    CHECK(p.printer_for("Session 9").paper == "green");

    // "plain" and "" are the same paper.
    Profile q = p;
    q.session(1).printer.paper = "plain";
    Profile r = p;
    r.session(1).printer.paper = "";
    CHECK(q == r);

    p.session(1).printer.paper = "pink";
    CHECK(p.validate().find("paper") != std::string::npos);
    p.session(1).printer.paper = "blue";
    p.session(1).printer.univers = "Arial\nBold";
    CHECK(p.validate().find("font") != std::string::npos);
}

TEST_CASE("profile: a mouse on the terminal's pointing-device port") {
    Profile p;
    p.model = "3487";
    p.session(0).host = "slonky";
    CHECK(profile_to_toml(p).find("pointing_device") == std::string::npos);   // none is not written

    p.pointing_device = "mouse";
    CHECK(p.validate().empty());
    const std::string text = profile_to_toml(p);
    CHECK(text.find("pointing_device = 'mouse'") != std::string::npos);
    Profile back;
    std::string error;
    REQUIRE(parse_profile(text, "x", back, error));
    CHECK(back.pointing_device == "mouse");
    CHECK(back == p);
    Profile none = p;
    none.pointing_device.clear();
    CHECK(none != p);

    // "none" is no device; a model without the port, or another device, is
    // not a valid profile.
    REQUIRE(parse_profile("model = '3487'\npointing_device = 'none'\n[[session]]\nhost = 'slonky'\n", "x", back,
                          error));
    CHECK(back.pointing_device.empty());
    p.model = "3477";
    p.variant.clear();
    CHECK(p.validate().find("pointing-device port") != std::string::npos);
    p.model = "3486";
    p.pointing_device = "light pen";
    CHECK(p.validate().find("light pen") != std::string::npos);
}

TEST_CASE("profile: TLS settings per session") {
    AppConfig base;
    base.model = "3477";
    AppConfig c;
    Profile back;
    std::string err;
    auto session2 = [&](const Profile& p) {
        REQUIRE(profile_connect_config(p, base, TlsVersion::Tls1_2, c, err));
        TelnetConfig cfg = c.tn5250;
        apply_station_tls(cfg, c.twinax.stations.at(1));
        return cfg;
    };
    const std::string pin1 = format_sha256_fingerprint(digest(1)), pin2 = format_sha256_fingerprint(digest(2));
    Profile p;
    p.session(0) = {"a.example", 992, "", "", true, {}};
    p.session(1) = {"b.example", 992, "", "", true, {}};

    // The same settings: as before, readable by older versions.
    p.session(0).tls_min_version = p.session(1).tls_min_version = "1.0";
    CHECK(profile_to_toml(p).find("format = 3") != std::string::npos);
    REQUIRE(parse_profile(profile_to_toml(p), "same", back, err));
    CHECK(back == p);
    CHECK(session2(back).tls_min_version == TlsVersion::Tls1_0);

    // Session 1 accepts anything, session 2 verifies: nothing carries over,
    // and an older version, which would apply [tls] to both, refuses it.
    p.session(0).tls_mode = ProfileTlsMode::AcceptAll;
    p.session(1).tls_min_version.clear();
    CHECK(profile_to_toml(p).find("format = 5") != std::string::npos);
    REQUIRE(parse_profile(profile_to_toml(p), "differ", back, err));
    CHECK(back == p);
    TelnetConfig s2 = session2(back);
    CHECK(c.tn5250.tls_verify == TlsVerify::None);
    CHECK(c.tn5250.tls_min_version == TlsVersion::Tls1_0);
    CHECK(s2.tls_verify == TlsVerify::System);
    CHECK(s2.tls_min_version == TlsVersion::Tls1_2);
    // A pin on session 1 is not session 2's either.
    p.session(0).tls_mode = ProfileTlsMode::Fingerprint;
    p.session(0).cert_sha256 = pin1;
    s2 = session2(p);
    CHECK(c.tn5250.tls_cert_sha256 == pin1);
    CHECK(s2.tls_cert_sha256.empty());
    p.session(1).tls_mode = ProfileTlsMode::AcceptAll;
    s2 = session2(p);
    CHECK(s2.tls_verify == TlsVerify::None);
    CHECK(s2.tls_cert_sha256.empty());
    // Only another certificate: what older versions know as well.
    p.session(1).tls_mode = ProfileTlsMode::Fingerprint;
    p.session(1).cert_sha256 = pin2;
    p.session(1).tls_min_version = "1.0";
    CHECK(profile_to_toml(p).find("format = 3") != std::string::npos);
    REQUIRE(parse_profile(profile_to_toml(p), "pins", back, err));
    CHECK(back == p);
    CHECK(session2(back).tls_cert_sha256 == pin2);

    // An older file: [tls] is every TLS session's, a session's own
    // certificate wins, and a session without TLS starts from the defaults.
    REQUIRE(parse_profile("format = 3\nmodel = \"3486\"\n[tls]\nverify = \"none\"\nmin_version = \"1.1\"\n"
                          "[[session]]\nhost = \"a\"\ntls = true\n[[session]]\nhost = \"b\"\ntls = true\n"
                          "cert_sha256 = \"" + pin2 + "\"\n[[session]]\nhost = \"c\"\ntls = false\n",
                          "old", back, err));
    CHECK(back.session(0).tls_mode == ProfileTlsMode::AcceptAll);
    CHECK(back.session(1).tls_mode == ProfileTlsMode::Fingerprint);
    CHECK(back.session(1).cert_sha256 == pin2);
    CHECK(back.session(1).tls_min_version == "1.1");
    CHECK(back.session(2).tls_mode == ProfileTlsMode::System);
    CHECK_FALSE(parse_profile("[[session]]\nhost = \"a\"\ntls = true\ntls_verify = \"maybe\"\n", "v", back, err));
}

TEST_CASE("profile: the connect configuration and trusting a certificate") {
    AppConfig base;
    base.model = "3477";
    Profile p;
    p.session(0) = {"pub400.com", 23, "", "", false, {}};
    AppConfig c;
    std::string err;
    REQUIRE(profile_connect_config(p, base, TlsVersion::Tls1_2, c, err));
    CHECK(c.attachment == "tn5250");
    REQUIRE(c.twinax.stations.size() == 1);
    CHECK(c.twinax.stations[0].address == 0);
    CHECK(c.tn5250.host == "pub400.com");
    CHECK(c.tn5250.port == 23);
    CHECK_FALSE(c.tn5250.tls);

    p.session(0).port = 992;
    p.session(0).tls = true;
    p.session(1) = {"pub400.com", 992, "SECOND", "", true, {}};
    for (size_t i : {0, 1}) p.session(i).tls_mode = ProfileTlsMode::AcceptAll;
    REQUIRE(profile_connect_config(p, base, TlsVersion::Tls1_0, c, err));
    CHECK(c.tn5250.tls);
    CHECK(c.tn5250.tls_verify == TlsVerify::None);
    CHECK(c.tn5250.tls_min_version == TlsVersion::Tls1_0);   // the application default
    REQUIRE(c.twinax.stations.size() == 2);
    CHECK(c.twinax.stations[1].address == 1);
    CHECK(c.twinax.stations[1].device_name == "SECOND");
    CHECK(c.twinax.stations[1].host.empty());   // same system as session 1

    // Trust permanently: every session on that host and port.
    for (size_t i : {0, 1}) p.session(i).tls_mode = ProfileTlsMode::System;
    profile_trust_certificate(p, 1, digest(3));
    for (size_t i : {0, 1}) {
        CHECK(p.session(i).tls_mode == ProfileTlsMode::Fingerprint);
        CHECK(p.session(i).cert_sha256 == format_sha256_fingerprint(digest(3)));
    }
    REQUIRE(profile_connect_config(p, base, TlsVersion::Tls1_2, c, err));
    CHECK(c.tn5250.tls_cert_sha256 == p.session(0).cert_sha256);
    CHECK(c.tn5250.tls_verify == TlsVerify::System);

    // Session 2 on another system: its own fingerprint, and its own host.
    p.session(1).host = "other.example";
    p.session(1).port = 9992;
    p.session(0).tls_min_version = "1.3";
    profile_trust_certificate(p, 1, digest(7));
    CHECK(p.session(0).cert_sha256 == format_sha256_fingerprint(digest(3)));
    CHECK(p.session(1).cert_sha256 == format_sha256_fingerprint(digest(7)));
    REQUIRE(profile_connect_config(p, base, TlsVersion::Tls1_2, c, err));
    CHECK(c.tn5250.tls_min_version == TlsVersion::Tls1_3);
    CHECK(c.twinax.stations[1].host == "other.example");
    CHECK(c.twinax.stations[1].port == 9992);
    CHECK(c.twinax.stations[1].tls_cert_sha256 == p.session(1).cert_sha256);

    CHECK(c.twinax.stations[1].tls == 1);
    CHECK(c.twinax.stations[1].tls_min_version == "1.2");   // its own: the default

    // Mixed: session 1 plain, session 2 with TLS and a pin.
    Profile mixed;
    const std::string pin = format_sha256_fingerprint(digest(4));
    mixed.session(0) = {"pub400.com", 23, "", "", false, {}};
    mixed.session(1) = {"pub400.com", 992, "", pin, true, {}};
    mixed.session(1).tls_mode = ProfileTlsMode::Fingerprint;
    REQUIRE(profile_connect_config(mixed, base, TlsVersion::Tls1_2, c, err));
    CHECK_FALSE(c.tn5250.tls);
    CHECK(c.tn5250.tls_cert_sha256.empty());
    REQUIRE(c.twinax.stations.size() == 2);
    CHECK(c.twinax.stations[1].tls == 1);
    CHECK(c.twinax.stations[1].port == 992);
    CHECK(c.twinax.stations[1].tls_cert_sha256 == pin);
    TelnetConfig s2 = c.tn5250;
    apply_station_tls(s2, c.twinax.stations[1]);
    CHECK(s2.tls);
    CHECK(s2.tls_cert_sha256 == pin);
    // And the other way round: session 2 plain.
    mixed.session(0).tls = true;
    mixed.session(0).port = 992;
    mixed.session(1).tls = false;
    mixed.session(1).port = 23;
    REQUIRE(profile_connect_config(mixed, base, TlsVersion::Tls1_2, c, err));
    CHECK(c.tn5250.tls);
    CHECK(c.twinax.stations[1].tls == 0);
    s2 = c.tn5250;
    apply_station_tls(s2, c.twinax.stations[1]);
    CHECK_FALSE(s2.tls);
    CHECK(s2.validate().empty());

    Profile invalid;
    CHECK_FALSE(profile_connect_config(invalid, base, TlsVersion::Tls1_2, c, err));
}

TEST_CASE("models offered to end users") {
    const auto models = runnable_models();
    REQUIRE_FALSE(models.empty());
    // 3270 terminals first, then 5250; monochrome before colour.
    CHECK(models[0]->info().name == "3472");
    for (const Model* m : models) CHECK(m->info().status == ModelStatus::Bringup);
    std::vector<std::string> ids;
    for (const TerminalVariant& t : runnable_variants()) ids.push_back(t.variant->id);
    CHECK(ids == std::vector<std::string>{"3472-G", "3483-V", "3477-FG", "3486-BA", "3487-HG", "3477-FC", "3487-HC"});
}

TEST_CASE("profile: a 3270 terminal has one session and an LU name of at most 8 characters") {
    Profile p;
    p.model = "3483";
    p.session(0).host = "mvs.example";
    p.session(0).port = 23;
    p.session(0).device_name = "tcp00001";
    CHECK(p.validate().empty());
    p.session(1).host = "mvs.example";
    p.session(1).port = 23;
    CHECK(p.validate().find("one session") != std::string::npos);
    p.session(1) = ProfileSession();
    p.session(0).device_name = "TCP000001";
    CHECK(p.validate().find("8 characters") != std::string::npos);
    p.session(0).device_name = "tcp00001";
    AppConfig c;
    std::string err;
    REQUIRE(profile_connect_config(p, AppConfig(), TlsVersion::Tls1_2, c, err));
    CHECK(c.tn5250.device_name == "TCP00001");   // upper case, whatever was typed
}

TEST_CASE("profile: the terminal's sessions decide how many a profile has and what they are") {
    Profile p;
    p.model = "3477";
    CHECK(p.session_slots() == 2);
    CHECK(p.session_kind(0) == SessionKind::Display);
    CHECK(p.session_kind(1) == SessionKind::DisplayOrPrinter);
    p.model = "3483";
    CHECK(p.session_slots() == 1);
    p.model = "3489";   // four displays and a printer [doc 3489 UG 1.1.5]
    CHECK(p.session_slots() == 5);
    CHECK(p.session_kind(4) == SessionKind::Printer);
    p.model = "nonesuch";
    CHECK(p.session_slots() == 1);

    // A third session on a two-session terminal: shown, so it can be cleared.
    p.model = "3477";
    p.session(0).host = "pub400.com";
    p.session(2).host = "other.example";
    CHECK(p.session_slots() == 3);
    CHECK(p.validate().find("has 2 sessions: clear session 3") != std::string::npos);

    // An unused session before a used one keeps its place in the file.
    p.model = "3489";
    CHECK(p.validate().empty());
    Profile back;
    std::string err;
    REQUIRE(parse_profile(profile_to_toml(p), "gap", back, err));
    CHECK(back == p);
    CHECK_FALSE(back.session(1).used());
    CHECK(back.session(2).host == "other.example");

    // Stations: session N at address N - 1; the 3477's second session is
    // whatever the terminal reports there.
    p.model = "3477";
    p.session(2) = ProfileSession();
    p.session(1).host = "pub400.com";
    AppConfig c;
    REQUIRE(profile_connect_config(p, AppConfig(), TlsVersion::Tls1_2, c, err));
    REQUIRE(c.twinax.stations.size() == 2);
    CHECK(c.twinax.stations[0].type == StationType::Display);
    CHECK(c.twinax.stations[1].address == 1);
    CHECK(c.twinax.stations[1].type == StationType::Auto);
    p.model = "3489";
    p.session(4).host = "pub400.com";
    p.session(4).device_name = "prt01";
    REQUIRE(profile_connect_config(p, AppConfig(), TlsVersion::Tls1_2, c, err));
    REQUIRE(c.twinax.stations.size() == 3);
    CHECK(c.twinax.stations[2].address == 4);
    CHECK(c.twinax.stations[2].type == StationType::Printer);
    CHECK(c.twinax.stations[2].device_name == "PRT01");
}
