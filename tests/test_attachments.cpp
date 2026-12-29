// SPDX-License-Identifier: GPL-3.0-or-later
// The list of attachment kinds, and the protocol a profile's sessions use.
#include "app/attachments.hpp"
#include "config/config.hpp"
#include "config/profile.hpp"

#include <set>

#include <doctest/doctest.h>

using namespace em34xx;

TEST_CASE("attachments: one list, ids unique, a default per line") {
    std::set<std::string> ids;
    for (const Attachment& a : attachments()) {
        CHECK(ids.insert(a.id).second);
        CHECK(a.make);
        CHECK(find_attachment(a.id) == &a);
        CHECK(attachment_ids().find(a.id) != std::string::npos);
    }
    CHECK(find_attachment("TWX1") == find_attachment("twx1"));   // names are case-blind
    CHECK(find_attachment("remote") == nullptr);

    for (LineKind line : {LineKind::Twinax, LineKind::Coax}) {
        const std::vector<const Attachment*> offered = profile_attachments(line);
        REQUIRE_FALSE(offered.empty());
        CHECK(offered.front() == &default_attachment(line));
        CHECK(default_attachment(line).scope == AttachmentScope::Session);
        for (const Attachment* a : offered) {
            CHECK(a->in_profiles);
            CHECK(a->line == line);
        }
    }
    CHECK(std::string(default_attachment(LineKind::Twinax).id) == "tn5250");
    CHECK(std::string(default_attachment(LineKind::Coax).id) == "tn3270");
    const Attachment* twx1 = find_attachment("twx1");
    REQUIRE(twx1);
    CHECK(twx1->scope == AttachmentScope::Cable);
    CHECK_FALSE(twx1->uses(kFieldTls));
    CHECK_FALSE(twx1->uses(kFieldDeviceName));
}

TEST_CASE("attachments: resolving a kind for a line") {
    std::string err;
    // A per-session kind for the other line stands for this line's (a
    // configuration that says tn5250 for a 3270 meant TN3270).
    CHECK(resolve_attachment("tn5250", LineKind::Coax, err) == &default_attachment(LineKind::Coax));
    CHECK(resolve_attachment("none", LineKind::Coax, err) == find_attachment("none"));
    CHECK(resolve_attachment("twx1", LineKind::Coax, err) == nullptr);
    CHECK(err.find("TWX1") != std::string::npos);
    CHECK(resolve_attachment("sna", LineKind::Twinax, err) == nullptr);
    CHECK(err.find("tn5250") != std::string::npos);   // says what there is
}

TEST_CASE("attachments: the factories check what their kind needs") {
    AppConfig cfg;
    const ModelInfo info = [] {
        ModelInfo i;
        i.line = LineKind::Twinax;
        i.sessions = {SessionKind::Display, SessionKind::DisplayOrPrinter};
        return i;
    }();
    AttachmentContext ctx;
    std::string err;
    CHECK(find_attachment("tn5250")->make(cfg, info, ctx, err) == nullptr);
    CHECK(err.find("host name") != std::string::npos);
    CHECK(find_attachment("twx1")->make(cfg, info, ctx, err) == nullptr);
    CHECK(err.find("HOST:PORT") != std::string::npos);
    auto script = find_attachment("script")->make(cfg, info, ctx, err);
    REQUIRE(script);
    CHECK(std::string(script->kind()) == "script");
    auto none = find_attachment("none")->make(cfg, info, ctx, err);
    REQUIRE(none);
    CHECK(none->line() == LineKind::Twinax);
}

TEST_CASE("configuration: --attachment and its old name take ids from the list") {
    for (const char* opt : {"--attachment", "--twinax-host"}) {
        const char* argv[] = {"em34xx", opt, "TWX1"};
        AppConfig cfg;
        std::string err;
        REQUIRE(parse_command_line(3, const_cast<char**>(argv), cfg, err));
        CHECK(cfg.attachment == "twx1");
        const char* bad[] = {"em34xx", opt, "remote"};
        CHECK_FALSE(parse_command_line(3, const_cast<char**>(bad), cfg, err));
        CHECK(err.find(attachment_ids()) != std::string::npos);
    }
    CHECK(usage_text("em34xx").find(attachment_ids()) != std::string::npos);
}

TEST_CASE("profile: a session's protocol round-trips; old profiles take the line's default") {
    // A profile written before protocols: TN5250 on a 5250, TN3270 on a 3270.
    Profile p;
    std::string err;
    REQUIRE(parse_profile("format = 3\nmodel = \"3477\"\n[[session]]\nhost = \"pub400.com\"\nport = 23\n", "old", p,
                          err));
    CHECK(p.session(0).protocol.empty());
    CHECK(p.attachment() == &default_attachment(LineKind::Twinax));
    CHECK(p.validate().empty());
    Profile coax;
    REQUIRE(parse_profile("format = 3\nmodel = \"3472\"\n[[session]]\nhost = \"mvs.example\"\n", "old", coax, err));
    CHECK(coax.attachment() == &default_attachment(LineKind::Coax));
    // ... and saved again without a protocol, they stay format 3.
    CHECK(profile_to_toml(p).find("format = 3") != std::string::npos);
    CHECK(profile_to_toml(p).find("protocol") == std::string::npos);

    // TWX1 on session 1: format 4, and read back the same.
    p.set_attachment(*find_attachment("twx1"));
    p.session(0).port = 9720;
    CHECK(p.validate().empty());
    const std::string text = profile_to_toml(p);
    CHECK(text.find("format = 4") != std::string::npos);
    CHECK(text.find("protocol = 'twx1'") != std::string::npos);
    Profile back;
    REQUIRE(parse_profile(text, "new", back, err));
    CHECK(back == p);
    CHECK(back.attachment() == find_attachment("twx1"));

    // A profile from a newer em34xx is refused, as before.
    CHECK_FALSE(parse_profile("format = 6\nmodel = \"3477\"\n", "newer", back, err));
}

TEST_CASE("profile: one protocol for every session; a cable kind is session 1's alone") {
    Profile p;
    p.model = "3477";
    p.session(0) = {"pub400.com", 23, "", "", false, {}};
    p.session(1) = {"pub400.com", 23, "", "", false, {}};
    CHECK(p.validate().empty());

    // Session 2 on TWX1 while session 1 is on TN5250: not on one cable.
    p.session(1).protocol = "twx1";
    CHECK(p.validate().find("same protocol") != std::string::npos);
    // TWX1 on session 1 with session 2 used: the cable is TWX1's.
    p.session(0).protocol = "twx1";
    CHECK(p.validate().find("clear session 2") != std::string::npos);
    // What the editor does: one kind for all, session 2 cleared, no TLS.
    p.session(0).tls = true;
    p.set_attachment(*find_attachment("twx1"));
    CHECK_FALSE(p.session(1).used());
    CHECK_FALSE(p.session(0).tls);
    CHECK(p.validate().empty());
    p.session(0).tls = true;
    CHECK(p.validate().find("no TLS") != std::string::npos);
    p.session(0).tls = false;

    // A coax kind on a 5250, a kind profiles do not offer, an unknown one.
    p.session(0).protocol = "tn3270";
    CHECK(p.validate().find("not for twinax") != std::string::npos);
    p.session(0).protocol = "script";
    CHECK(p.validate().find("unknown protocol") != std::string::npos);
    p.session(0).protocol = "sna";
    CHECK(p.validate().find("unknown protocol") != std::string::npos);
}

TEST_CASE("profile: the connect configuration follows the protocol") {
    AppConfig base;
    base.model = "3477";
    Profile p;
    p.model = "3477";
    p.session(0) = {"ctl.example", 9720, "", "", false, {}};
    std::string err;
    AppConfig c;
    REQUIRE(profile_connect_config(p, base, TlsVersion::Tls1_2, c, err));
    CHECK(c.attachment == "tn5250");
    CHECK(c.tn5250.host == "ctl.example");

    p.set_attachment(*find_attachment("twx1"));
    REQUIRE(profile_connect_config(p, base, TlsVersion::Tls1_2, c, err));
    CHECK(c.attachment == "twx1");
    CHECK(c.twinax.remote_host == "ctl.example");
    CHECK(c.twinax.remote_port == 9720);

    Profile coax;
    coax.model = "3472";
    coax.session(0) = {"mvs.example", 23, "", "", false, {}};
    REQUIRE(profile_connect_config(coax, base, TlsVersion::Tls1_2, c, err));
    CHECK(c.attachment == "tn3270");
}

TEST_CASE("profile: the conventional port follows the protocol") {
    const Attachment& tn5250 = *find_attachment("tn5250");
    const Attachment& twx1 = *find_attachment("twx1");
    for (const bool tls : {false, true}) {
        Profile p;
        p.session(0).host = "host.example";
        p.session(0).tls = tls;
        p.session(0).port = tls ? 992 : 23;
        p.set_attachment(tn5250);   // the same kind: nothing changes
        CHECK(p.session(0).port == (tls ? 992 : 23));
        p.set_attachment(twx1);
        CHECK(p.session(0).port == 5251);
        CHECK_FALSE(p.session(0).tls);
        p.set_attachment(tn5250);
        CHECK(p.session(0).port == 23);
        p.session(0).port = 9720;   // the user's own port stays
        p.set_attachment(twx1);
        CHECK(p.session(0).port == 9720);
    }
}

TEST_CASE("profile: the whole cable has one set of printer settings, saved with it") {
    std::string err;
    Profile p;   // a 3477: session 2 can be the printer
    p.session(0).host = "host.example";
    CHECK_FALSE(p.can_print(0));
    CHECK(p.can_print(1));
    p.session(1).printer.paper = "green";
    p.set_attachment(*find_attachment("twx1"));
    CHECK(p.whole_cable());
    CHECK(p.can_print(0));
    Profile back;
    REQUIRE(parse_profile(profile_to_toml(p), "saved", back, err));
    CHECK(back.printer_for("").paper == "green");

    back.set_attachment(*find_attachment("tn5250"));
    CHECK_FALSE(back.whole_cable());
    CHECK(back.session(0).printer.is_default());
    CHECK(back.session(1).printer.paper == "green");

    Profile none;
    none.set_attachment(*find_attachment("twx1"));
    CHECK(none.validate() == "TWX1 needs a host name");
}
