// Offline tests (no game process): the log sanitizer and the runtime pausePC.swf patch.
//   coop_tests [pausePC.swf [reference.swf]]
// Without a movie path it looks for ..\ContentBaked\pc\FlashMovies\pausePC.swf next to the repo (read only).
// reference.swf: a patched movie made the old way (the pre-recipe pause_patch.inc); compared byte for byte.
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <limits>
#include <map>
#include "../src/log.h"
#include "../src/swfpatch.h"
#include "../src/guestkit.h"
#include "../src/serverlist.h"
#include "../src/wire_policy.h"
#include "../src/player_cap.h"
#include "../src/statebatch.h"

namespace {
int g_fail = 0, g_pass = 0;

void Expect(const std::string& in, const std::string& want) {
    const std::string got = coop::LogSanitize(in);
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        printf("FAIL sanitize\n  in:   %s\n  want: %s\n  got:  %s\n", in.c_str(), want.c_str(), got.c_str());
    }
}
void ExpectAddr(const std::string& in, const std::string& want) {
    const std::string got = coop::LogAddress(in);
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        printf("FAIL address '%s': want '%s' got '%s'\n", in.c_str(), want.c_str(), got.c_str());
    }
}
void Check(bool ok, const char* what) {
    if (ok) ++g_pass;
    else ++g_fail, printf("FAIL %s\n", what);
}

bool ReadFileAll(const std::wstring& path, std::vector<uint8_t>& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(h, &size) && size.QuadPart > 0 && size.QuadPart < (256ll << 20);
    if (ok) {
        out.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        ok = ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) && got == out.size();
    }
    CloseHandle(h);
    return ok;
}

void SanitizeTests() {
    coop::LogSanitizeInit();
    // IPv4 (unchanged behaviour)
    Expect("connect 192.168.1.5:27960", "connect lan:27960");
    Expect("peer 203.0.113.7 port 1", "peer x.x.x.x port 1");
    Expect("bind 0.0.0.0 and 127.0.0.1", "bind 0.0.0.0 and local");
    Expect("version 1.2.3.4.5 build", "version 1.2.3.4.5 build");
    // IPv6
    Expect("listen [::1]:27960", "listen [local]:27960");
    Expect("peer fe80::1c2b:3cff:fe4d:5e6f%12 up", "peer lan%12 up");
    Expect("peer fd12:3456:789a::1 up", "peer lan up");
    Expect("relay 2001:db8::8a2e:370:7334, ok", "relay x:x::x, ok");
    Expect("full 2001:0db8:85a3:0000:0000:8a2e:0370:7334.", "full x:x::x.");
    Expect("mapped ::ffff:203.0.113.8 and ::ffff:192.168.123.45", "mapped x.x.x.x and lan");
    Expect("any :: here", "any :: here");
    Expect("ADDR=[2a02:8070:1234:5678::42]:27015", "ADDR=[x:x::x]:27015");
    // Not addresses
    Expect("coop::Foo::Bar() and std::string", "coop::Foo::Bar() and std::string");
    Expect("at 12:34:56.789 UTC, 10:30", "at 12:34:56.789 UTC, 10:30");
    Expect("Engine::Add(dead, beef) cafe:babe", "Engine::Add(dead, beef) cafe:babe");
    Expect("ratio 3:2 and 1:2:3", "ratio 3:2 and 1:2:3");
    // SteamIDs
    Expect("steamid 76561190000000001 left", "steamid <steamid> left");
    Expect("conn [U:1:51234567] closed", "conn <steamid> closed");
    Expect("[G:1:123] [A:1:4567:890] [U:1:]", "<steamid> <steamid> [U:1:]");
    Expect("legacy STEAM_0:1:2345678 x", "legacy <steamid> x");
    coop::LogAddSecret("51239999", "<steamid>");
    Expect("account 51239999 / 512399990 / x51239999", "account <steamid> / 512399990 / x51239999");
    // Host names typed as the join address
    ExpectAddr("localhost", "local");
    ExpectAddr("127.0.0.1", "local");
    ExpectAddr("192.168.123.46", "lan");
    ExpectAddr("203.0.113.7", "x.x.x.x");
    ExpectAddr("0.0.0.0", "0.0.0.0");
    ExpectAddr("[::1]", "local");
    ExpectAddr("2001:db8::1", "x:x::x");
    ExpectAddr("gamingrig", "lan");
    ExpectAddr("gamingrig.local", "lan");
    ExpectAddr("play.example-friend.net", "host");
    ExpectAddr("", "");
    coop::LogAddAddressSecret("play.example-friend.net");
    coop::LogAddAddressSecret("gamingrig");
    coop::LogAddAddressSecret("server");  // generic word: never registered
    Expect("enet: connecting to play.example-friend.net:27960 failed", "enet: connecting to host:27960 failed");
    Expect("join gamingrig, the server", "join lan, the server");
    // Long lines: the sanitizer itself has no length limit (log.cpp cuts after it).
    std::string longIn(1500, 'a');
    longIn += " 203.0.113.7";
    Check(coop::LogSanitize(longIn) == std::string(1500, 'a') + " x.x.x.x", "long line sanitized past 1024");
}

void SwfTests(int argc, wchar_t** argv) {
    std::wstring swf;
    if (argc > 1) {
        swf = argv[1];
    } else {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring dir(exe);
        // <game>\<repo>\build-*\tests\coop_tests.exe or <game>\<repo>\build-*\coop_tests.exe: walk up to the game folder.
        for (int up = 0; up < 5; ++up) {
            dir = dir.substr(0, dir.find_last_of(L"\\/"));
            const std::wstring cand = dir + L"\\ContentBaked\\pc\\FlashMovies\\pausePC.swf";
            if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) {
                swf = cand;
                break;
            }
        }
    }
    std::vector<uint8_t> in;
    if (swf.empty() || !ReadFileAll(swf, in)) {
        printf("SKIP swf: pausePC.swf not found (pass its path)\n");
        return;
    }
    std::vector<uint8_t> out;
    std::string why;
    const bool ok = coop::ApplyPausePatch(in, out, &why);
    Check(ok, "ApplyPausePatch on the installed pausePC.swf");
    if (!ok) printf("  reason: %s\n", why.c_str());
    else printf("swf: %zu -> %zu bytes, patch %08x\n", in.size(), out.size(), coop::PausePatchHash());
    if (ok && argc > 2) {
        std::vector<uint8_t> ref;
        if (!ReadFileAll(argv[2], ref)) {
            Check(false, "read reference.swf");
        } else {
            size_t diff = ref.size() == out.size() ? out.size() : 0;
            for (size_t i = 0; i < out.size() && i < ref.size(); ++i)
                if (out[i] != ref[i]) {
                    diff = i;
                    break;
                }
            Check(ref == out, "patched movie equals the reference byte for byte");
            if (ref != out) printf("  sizes %zu vs %zu, first difference at %zu\n", out.size(), ref.size(), diff);
        }
    }
    // Fallbacks: a changed movie must be refused, never half-patched.
    {
        std::vector<uint8_t> bad = in, o;
        bad.push_back(0);
        Check(!coop::ApplyPausePatch(bad, o, &why), "refuses a movie of another length");
    }
    if (ok) {
        // Flip the last byte of the first tag the patch is anchored to (and copies from): the outputs are equal up to
        // the first inserted operation, which follows that tag.
        std::vector<uint8_t> bad = in, o;
        size_t flip = 0;
        for (size_t i = 8; i < in.size(); ++i)
            if (i < out.size() && in[i] != out[i]) {  // first place the outputs diverge: inside a patched region
                flip = i - 1;
                break;
            }
        if (flip) {
            bad[flip] ^= 0xFF;
            Check(!coop::ApplyPausePatch(bad, o, &why), "refuses a movie whose patched tag changed");
            printf("  (flipped byte %zu: %s)\n", flip, why.c_str());
        }
        std::vector<uint8_t> cmp = in;
        cmp[0] = 'C';  // compressed movie
        Check(!coop::ApplyPausePatch(cmp, o, &why), "refuses a compressed movie");
    }
}

// Guest story kit (guestkit.cpp): a first join / dead-at-travel guest gets the host's story kit and its own progress.
void GuestKitTests() {
    using coop::ComposeGuestState;
    using coop::StoryKitPlasmids;
    const std::string host =
        "W Pistol 6 3 Pistol_Bullet Damage#0:2 Clip:1\n"
        "W Shotgun 4 0 Shotgun_00Buck - -\n"
        "H Pistol\n"
        "I Pistol_Bullet 40\nI MedHypo 5\nI RubberHoseComponent 3\nI EnzymeSampleComponent 2\nI R-34 1\n"
        "A ElectricBoltTwo#0\nA IncinerationTwo#0\nA TelekinesisTwo#0\nA WinterBlast#0\nA ShorterAlarm#0\n"
        "T 1 4 ElectricBoltTwo#0 IncinerationTwo#0 TelekinesisTwo#0 WinterBlast#0 None#0 None#0\n"
        "T 2 2 ShorterAlarm#0 None#0 None#0 None#0 None#0 None#0\n"
        "T 3 1 None#0 None#0 None#0 None#0 None#0 None#0\nT 4 1 None#0 None#0 None#0 None#0 None#0 None#0\n"
        "F 1\nE 80.000\nC 900\nD 300\nP 100.000 150.000 120.000\n";
    auto own = [](const std::string& c) { return coop::GuestItemLooksConsumable(c); };
    auto has = [](const std::string& t, const char* line) { return t.find(line) != std::string::npos; };
    std::string rep;
    // kit by level: Electro Bolt from 1-Medical on, Incinerate on 1-Medical only once the host has it, later always
    Check(StoryKitPlasmids("1-Welcome", {}).empty(), "kit: 1-Welcome before the grant");
    Check(StoryKitPlasmids("1-Welcome", {"ElectricBolt#0"}).size() == 1, "kit: 1-Welcome after the grant");
    Check(StoryKitPlasmids("1-Medical", {}).size() == 1, "kit: 1-Medical before Incinerate");
    Check(StoryKitPlasmids("1-Medical", {"IncinerationTwo#0"}).size() == 2, "kit: 1-Medical after Incinerate (upgraded)");
    Check(StoryKitPlasmids("1-Medical", {"IncinerationTwo#0", "Telekinesis#0"}).size() == 3, "kit: 1-Medical after Telekinesis");
    Check(StoryKitPlasmids("3-Arcadia", {}).size() == 3, "kit: later level, not from the host's inventory");
    // fresh join on 3-Arcadia: no own progress
    std::string t = ComposeGuestState(host, "", "3-Arcadia", own, rep);
    Check(has(t, "W Pistol 6 0 Pistol_Bullet - -\n"), "fresh: weapon without the host's upgrades");
    Check(has(t, "I Pistol_Bullet 40\n") && has(t, "I EnzymeSampleComponent 2\n") && has(t, "I R-34 1\n"), "fresh: ammo and quest items");
    Check(!has(t, "MedHypo") && !has(t, "RubberHose"), "fresh: no host consumables or parts");
    Check(has(t, "A ElectricBolt#0\n") && has(t, "A Incineration#0\n") && has(t, "A Telekinesis#0\n"), "fresh: story plasmids");
    Check(!has(t, "WinterBlast") && !has(t, "ShorterAlarm") && !has(t, "Two#0"), "fresh: no host-found plasmids or tonics");
    Check(has(t, "T 1 4 ElectricBolt#0 Incineration#0 Telekinesis#0 None#0"), "fresh: story plasmids equipped");
    Check(has(t, "T 2 2 None#0 None#0"), "fresh: no tonics equipped");
    Check(has(t, "C 0\n") && has(t, "D 0\n"), "fresh: no host money or ADAM");
    // returning guest: own progress
    const std::string mine = "W Pistol 2 5 Pistol_Bullet Damage#0:5 Clip:1\nI MedHypo 2\nI Pistol_Bullet 7\n"
                             "A ElectricBolt#0\nA Cyclone#0\nA HackerExpert#0\n"
                             "T 1 2 ElectricBolt#0 Cyclone#0 None#0 None#0 None#0 None#0\n"
                             "T 2 1 HackerExpert#0 None#0 None#0 None#0 None#0 None#0\nC 55\nD 40\n";
    t = ComposeGuestState(host, mine, "3-Arcadia", own, rep);
    Check(has(t, "W Pistol 6 5 Pistol_Bullet Damage#0:5 Clip:1\n"), "own: weapon keeps own upgrades");
    Check(has(t, "I MedHypo 2\n") && !has(t, "I MedHypo 5") && has(t, "I Pistol_Bullet 40\n") && !has(t, "I Pistol_Bullet 7"), "own: own consumables, kit ammo");
    Check(has(t, "A Cyclone#0\n") && has(t, "A HackerExpert#0\n") && has(t, "A Incineration#0\n") && !has(t, "WinterBlast"), "own: own plasmids + kit, not the host's");
    Check(has(t, "T 1 2 ElectricBolt#0 Cyclone#0 None#0"), "own: own track kept (no free unlocked slot)");
    Check(has(t, "T 2 1 HackerExpert#0"), "own: own tonic");
    Check(has(t, "C 55\n") && has(t, "D 40\n"), "own: own money and ADAM");
    Check(coop::IsStoryKitPlasmid("TelekinesisTwo") && !coop::IsStoryKitPlasmid("WinterBlast") && !coop::IsStoryKitPlasmid("ShorterAlarm"), "story kit plasmid names");
    Check(coop::GuestItemLooksConsumable("Gin") && !coop::GuestItemLooksConsumable("EngineeringKey"), "consumable names");
}

// Server list core (serverlist.cpp): metadata, privacy, LAN packets, filters, merge, JSON, master protocol.
void ServerListTests() {
    namespace sl = coop::serverlist;
    sl::Listing l;
    l.game = "bs1"; l.proto = 2; l.version = "0.1.0"; l.name = "Rapture  \"Night\"\n Club"; l.mode = "TDM";
    l.map = "4-Recreation"; l.players = 3; l.maxPlayers = 8; l.pvp = true; l.friendlyFire = true;
    l.killLimit = 15; l.timeLimitMin = 10; l.transport = "steam"; l.steamHost = 76561197960265729ull;
    l.instance = "00ab12cd34ef5678"; l.pingLocation = "fra=21+2,ams=29+2/27+2";
    sl::KeyValues kv = sl::EncodeListing(l);
    sl::Listing d;
    Check(sl::DecodeListing(kv, "bs1", d), "listing: steam round trip");
    Check(d.name == "Rapture Night Club", "listing: name cleaned (quotes, newline, spaces)");
    Check(d.mode == "tdm" && d.map == "4-Recreation" && d.players == 3 && d.maxPlayers == 8, "listing: mode/map/counts");
    Check(d.pvp && d.friendlyFire && d.killLimit == 15 && d.timeLimitMin == 10, "listing: pvp rules");
    Check(d.steamHost == l.steamHost && d.transport == "steam" && d.pingLocation == l.pingLocation, "listing: steam join + ping location");
    Check(d.instance == l.instance && d.proto == 2 && d.version == "0.1.0", "listing: instance/proto/version");
    Check(!sl::DecodeListing(kv, "bs2", d), "listing: other game refused");
    sl::KeyValues bad = kv;
    for (auto& p : bad) if (p.first == "sh") p.second = "12345";
    Check(!sl::DecodeListing(bad, "bs1", d), "listing: non-individual SteamID refused");
    sl::Listing e = l; e.transport = "enet"; e.port = 27960; e.steamHost = 0;
    kv = sl::EncodeListing(e);
    Check(!sl::FindKey(kv, "sh") && !sl::FindKey(kv, "ploc"), "listing: enet carries no SteamID or ping location");
    Check(sl::DecodeListing(kv, "bs1", d) && d.port == 27960 && d.transport == "enet", "listing: enet round trip");
    e.port = 0;
    Check(!sl::DecodeListing(sl::EncodeListing(e), "bs1", d), "listing: enet without port refused");
    // only listing keys ever written; never an address key
    for (const auto& p : sl::EncodeListing(l)) {
        bool known = false;
        for (const char* k : sl::ListingKeys()) known |= p.first == k;
        Check(known, "listing: key is in ListingKeys");
    }
    // privacy
    const std::vector<std::string> forbidden = {"sampleuser", "DESKTOP-AB12"};
    Check(sl::SafeServerName("SampleUser's game", forbidden, "BioShock game") == "BioShock game", "privacy: Windows user name");
    Check(sl::SafeServerName("on desktop-ab12", forbidden, "X") == "X", "privacy: PC name");
    Check(sl::SafeServerName("D:\\Games\\x\\game", {}, "X") == "X", "privacy: path");
    Check(sl::SafeServerName("join 192.168.1.20", {}, "X") == "X", "privacy: IPv4");
    Check(sl::SafeServerName("fe80::1c2b:3cff", {}, "X") == "X", "privacy: IPv6");
    Check(sl::SafeServerName("me@mail.com", {}, "X") == "X", "privacy: e-mail");
    Check(sl::SafeServerName("Host-1234's game", forbidden, "X") == "Host-1234's game", "privacy: normal name kept");
    Check(sl::SafeServerName("Big Daddy v1.2 game", {}, "X") == "Big Daddy v1.2 game", "privacy: version-like text kept");
    Check(sl::CleanText(std::string(60, 'a'), 40).size() == 40, "clean: cut to 40");
    Check(sl::CleanText("\xC3\xA9\xC3\xA9", 3) == "\xC3\xA9", "clean: UTF-8 boundary");
    // LAN packets
    const std::string q = sl::LanQuery("bs1", 4000000000u);
    std::string game; uint32_t nonce = 0;
    Check(sl::ParseLanQuery(q.data(), q.size(), game, nonce) && game == "bs1" && nonce == 4000000000u, "lan: query");
    Check(!sl::ParseLanQuery("BSMP?1 bs1\n", 11, game, nonce), "lan: bad query");
    e.port = 27960;
    const std::string r = sl::LanReply(77, e);
    Check(r.size() <= sl::kLanMaxPacket, "lan: reply size");
    Check(sl::ParseLanReply(r.data(), r.size(), "bs1", nonce, d) && nonce == 77 && d.port == 27960, "lan: reply");
    Check(!sl::ParseLanReply(r.data(), r.size(), "bsi", nonce, d), "lan: reply of another game");
    Check(sl::LanReply(1, l).find("ploc") == std::string::npos, "lan: no ping location in LAN reply");
    // filters and sorting
    auto entry = [](const char* name, const char* mode, int pl, int mx, int proto, int ping, bool pw) {
        sl::ServerEntry x; x.info.name = name; x.info.mode = mode; x.info.players = pl; x.info.maxPlayers = mx;
        x.info.proto = proto; x.pingMs = ping; x.info.password = pw; x.info.map = "1-Medical"; x.source = "lan";
        x.info.transport = "enet"; x.info.port = 27960; x.address = name; return x;
    };
    std::vector<sl::ServerEntry> v = {entry("b", "coop", 4, 4, 2, 80, false), entry("a", "ffa", 0, 8, 2, -1, false),
                                      entry("c", "coop", 2, 4, 1, 20, true)};
    sl::Filter f;
    int n = 0;
    for (auto& x : v) n += sl::PassesFilter(x, f, 2);
    Check(n == 2, "filter: version match hides old protocol");
    f.versionMatch = false; f.notFull = true; n = 0;
    for (auto& x : v) n += sl::PassesFilter(x, f, 2);
    Check(n == 2, "filter: not full");
    f.notFull = false; f.hasPlayers = true; f.hidePassword = true; n = 0;
    for (auto& x : v) n += sl::PassesFilter(x, f, 2);
    Check(n == 1, "filter: has players + no password");
    f = sl::Filter{}; f.versionMatch = false; f.mode = "coop"; n = 0;
    for (auto& x : v) n += sl::PassesFilter(x, f, 2);
    Check(n == 2, "filter: mode");
    f.mode.clear(); f.search = "MEDI"; n = 0;
    for (auto& x : v) n += sl::PassesFilter(x, f, 2);
    Check(n == 3, "filter: search map case-insensitive");
    sl::SortEntries(v, sl::SortKey::Ping, true);
    Check(v[0].info.name == "c" && v[2].info.name == "a", "sort: ping ascending, unknown last");
    sl::SortEntries(v, sl::SortKey::Ping, false);
    Check(v[0].info.name == "b" && v[2].info.name == "a", "sort: ping descending, unknown still last");
    sl::SortEntries(v, sl::SortKey::Name, true);
    Check(v[0].info.name == "a" && v[2].info.name == "c", "sort: name");
    sl::SortEntries(v, sl::SortKey::Players, false);
    Check(v[0].info.name == "b", "sort: players descending");
    // merge: one Steam host seen via the lobby list and via a friend's lobby / LAN
    sl::ServerEntry s1; s1.info = l; s1.source = "steam"; s1.pingMs = 60;
    sl::ServerEntry s2 = s1; s2.source = "lan"; s2.pingMs = 5;
    std::vector<sl::ServerEntry> m;
    sl::MergeEntries(m, {s1});
    sl::MergeEntries(m, {s2});
    Check(m.size() == 1 && m[0].pingMs == 5 && m[0].source == "lan", "merge: same host once, best ping");
    Check(m[0].via == "steam+lan", "merge: both sources kept in via");
    sl::MergeEntries(m, {s2});
    Check(m.size() == 1 && m[0].via == "steam+lan", "merge: a source is listed once");
    sl::ServerEntry s3 = s1; s3.info.steamHost = 76561197960265730ull;
    sl::MergeEntries(m, {s3});
    Check(m.size() == 2, "merge: other host added");
    // JSON
    sl::Json j;
    Check(sl::ParseJson("{\"a\":[1,2.5,-3e2],\"b\":\"x\\u00e9\\n\",\"c\":true,\"d\":null}", j), "json: parse");
    Check(j.Get("a") && j.Get("a")->arr.size() == 3 && j.Get("a")->arr[2].num == -300, "json: numbers");
    Check(j.Str("b") == "x\xC3\xA9\n" && j.Bool("c"), "json: string escapes + bool");
    Check(!sl::ParseJson("{\"a\":1,}", j) && !sl::ParseJson("[1 2]", j) && !sl::ParseJson("{\"a\":1} x", j), "json: refuses bad input");
    Check(!sl::ParseJson(std::string(40, '[') + std::string(40, ']'), j), "json: depth limit");
    Check(sl::JsonEscape("a\"b\\\x01") == "\"a\\\"b\\\\\\u0001\"", "json: escape");
    // master protocol
    Check(!sl::MasterUrlValid("") && !sl::MasterUrlValid("http://example.com") && !sl::MasterUrlValid("https://") &&
              !sl::MasterUrlValid("https://user@example.com") && sl::MasterUrlValid("https://list.example.com/bsmp"),
          "master: https URLs only");
    const std::string body = sl::MasterRegisterBody(l, "eu");
    Check(sl::ParseJson(body, j) && j.Str("game") == "bs1" && j.Num("proto") == 2 && j.Str("mode") == "tdm" &&
              j.Get("join") && j.Get("join")->Str("type") == "steam" && j.Get("join")->Str("steamid") == "76561197960265729" &&
              j.Str("region") == "eu",
          "master: register body");
    Check(body.find("ploc") == std::string::npos && body.find("address") == std::string::npos, "master: no address/ping data in register");
    const std::string eb = sl::MasterRegisterBody(e, "");
    Check(sl::ParseJson(eb, j) && j.Get("join")->Str("type") == "direct" && j.Get("join")->Num("port") == 27960, "master: direct join body");
    Check(sl::ParseJson(sl::MasterHeartbeatBody("id1", "tok", l), j) && j.Str("id") == "id1" && j.Str("token") == "tok" && j.Num("players") == 3,
          "master: heartbeat body");
    Check(sl::ParseJson(sl::MasterUnregisterBody("id1", "tok"), j) && j.Str("id") == "id1", "master: unregister body");
    Check(sl::MasterListPath("bs1&x", 2) == "/v1/list?game=bs1x&proto=2", "master: list path");
    sl::MasterRegistration reg;
    Check(sl::ParseMasterRegister("{\"id\":\"abc\",\"token\":\"t0k\",\"heartbeat\":5}", reg) && reg.id == "abc" && reg.heartbeatSec == 15,
          "master: register response (heartbeat clamped)");
    Check(!sl::ParseMasterRegister("{\"id\":\"abc\"}", reg), "master: register response without token");
    std::vector<sl::ServerEntry> list;
    const char* resp =
        "{\"servers\":[{\"id\":\"1\",\"game\":\"bs1\",\"proto\":2,\"version\":\"0.1.0\",\"name\":\"A\",\"mode\":\"horde\","
        "\"map\":\"6-Slums\",\"players\":2,\"max\":8,\"region\":\"eu\",\"join\":{\"type\":\"direct\",\"address\":\"203.0.113.5\",\"port\":27960}},"
        "{\"game\":\"bs1\",\"proto\":2,\"name\":\"B\",\"join\":{\"type\":\"steam\",\"steamid\":\"76561197960265729\"}},"
        "{\"game\":\"bs2\",\"name\":\"other\",\"join\":{\"type\":\"steam\",\"steamid\":\"76561197960265729\"}},"
        "{\"game\":\"bs1\",\"name\":\"badaddr\",\"join\":{\"type\":\"direct\",\"address\":\"x/../y\",\"port\":1}},"
        "{\"game\":\"bs1\",\"name\":\"noport\",\"join\":{\"type\":\"direct\",\"address\":\"203.0.113.6\"}}]}";
    Check(sl::ParseMasterList(resp, "bs1", list) && list.size() == 2, "master: list keeps valid bs1 entries only");
    Check(list.size() == 2 && list[0].address == "203.0.113.5" && list[0].info.port == 27960 && list[0].region == "eu" &&
              list[0].info.mode == "horde" && list[1].info.steamHost == 76561197960265729ull && list[1].source == "master",
          "master: list entry fields");
    Check(!sl::ParseMasterList("{\"servers\":3}", "bs1", list), "master: list refuses bad shape");
    // native menu rows: compact summary + paging
    sl::ServerEntry ce; ce.info = l; ce.info.mode = "coop"; ce.info.map = "3-Arcadia"; ce.info.players = 2; ce.info.maxPlayers = 4; ce.pingMs = 27;
    Check(sl::CompactSummary(ce, 2, 32) == "Co-op, 3-Arcadia, 2/4, 27 ms", "summary: full");
    ce.pingMs = -1; ce.info.proto = 1;
    Check(sl::CompactSummary(ce, 2, 64) == "Co-op, 3-Arcadia, 2/4, ? ms, other version", "summary: unknown ping, other version");
    ce.info.map = "4-Recreation-Extra-Long-Name"; ce.info.proto = 2; ce.pingMs = 120;
    const std::string cs = sl::CompactSummary(ce, 2, 32);
    Check(cs.size() <= 32 && cs.find("2/4, 120 ms") != std::string::npos, "summary: long map shortened, counts kept");
    Check(sl::PageCount(0, 2) == 1 && sl::PageCount(2, 2) == 1 && sl::PageCount(3, 2) == 2 && sl::PageCount(5, 2) == 3, "paging: pages");
    Check(sl::ClampPage(5, 3, 2) == 1 && sl::ClampPage(-1, 3, 2) == 0 && sl::ClampPage(1, 0, 2) == 0, "paging: clamp");
    sl::Visibility vis;
    Check(sl::ParseVisibility("Friends", vis) && vis == sl::Visibility::Friends && sl::ParseVisibility("off", vis) &&
              vis == sl::Visibility::Off && !sl::ParseVisibility("everyone", vis),
          "visibility parse");
}
// Security (2026-12-27): message routing policy, receive budgets, peer text, log line forging.
void WirePolicyTests() {
    using namespace coop;
    // Loot sync: another player's pickup, put away here (hidden, collision off), is not usable; anything else is.
    Check(LootUseRefused(true, true, false, false), "loot: a pickup another player took is not usable here");
    Check(!LootUseRefused(true, false, true, false) && !LootUseRefused(true, true, true, false) &&
              !LootUseRefused(false, true, false, false) && !LootUseRefused(true, true, false, true),
          "loot: live pickups, level-hidden colliding ones, non-pickups and personal loot stay usable");
    // A pickup already taken here (deleted or pending, LootSlot freed) is not used again; a live one or a non-pickup is.
    Check(PickupUseGone(true, true, false, true) && PickupUseGone(true, false, true, true) && PickupUseGone(true, false, false, false),
          "loot: a deleted pickup or one without a LootSlot is gone");
    Check(!PickupUseGone(true, false, false, true) && !PickupUseGone(false, true, true, false), "loot: live pickups and non-pickups usable");
    // Partial takes (stock: what does not fit stays in the pickup).
    Check(PartialTakeLeft(false, 4, 2, 2, 4) == 2, "loot: partial take, stack lowered -> what is left");
    Check(PartialTakeLeft(false, 4, 4, 2, 4) == 2, "loot: partial take, stack kept but inventory grew -> left from the inventory");
    Check(PartialTakeLeft(false, 4, 4, 0, 4) == -1 && PartialTakeLeft(false, 4, 4, 0, 9) == -1, "loot: all came in, pickup stayed -> full pick");
    Check(PartialTakeLeft(true, 4, 2, 2, 4) == 0, "loot: full take is the picked-up path, not partial");
    Check(PartialTakeLeft(false, 4, 4, 2, 2) == 0 && PartialTakeLeft(false, 4, 4, -1, -1) == 0 && PartialTakeLeft(false, 4, 4, 5, 3) == 0,
          "loot: nothing taken (inventory full, unknown, or lower) -> nothing sent");
    Check(PartialTakeLeft(false, -1, 2, 2, 4) == 0 && PartialTakeLeft(false, 0, 0, 0, 4) == 0 &&
              PartialTakeLeft(false, kMaxPickupStack + 1, 1, 0, 1) == 0,
          "loot: unknown or bad stack before -> nothing sent");
    Check(PartialTakeLeft(false, 4, 0, 2, 4) == 2, "loot: an emptied stack field falls back to the inventory");
    // First-of-its-kind box (JudgeLocalPickup): used at 1000.
    Check(JudgeLocalPickup(false, true, 2500, 1000, false, false) == PickupStep::Held, "loot: box paused 1.5 s after the use -> held for others");
    Check(JudgeLocalPickup(false, true, 3000, 1000, false, false) == PickupStep::Wait &&
              JudgeLocalPickup(false, true, 900, 1000, false, false) == PickupStep::Wait,
          "loot: a pause 2 s+ after the use, or from before it, is not its box");
    Check(JudgeLocalPickup(true, true, 2500, 1000, false, true) == PickupStep::Wait, "loot: held, box still open -> wait (no repeat)");
    Check(JudgeLocalPickup(true, false, 0, 1000, true, false) == PickupStep::Final &&
              JudgeLocalPickup(false, false, 0, 1000, true, false) == PickupStep::Final,
          "loot: gone -> final");
    Check(JudgeLocalPickup(true, false, 0, 1000, false, true) == PickupStep::Undo, "loot: held, still there after the wait -> back to the others");
    Check(JudgeLocalPickup(false, false, 0, 1000, false, true) == PickupStep::Refused &&
              JudgeLocalPickup(false, false, 0, 1000, false, false) == PickupStep::Wait,
          "loot: never held, still there -> others keep theirs; before the wait -> wait");
    Check(JudgeLocalPickup(true, true, 2500, 1000, false, true) != PickupStep::Undo, "loot: no undo while the game is still paused");
    {
        Check(PickupLeftWire("3-Market.ShotgunAnd00BuckPickup0", 2, 127) == "3-Market.ShotgunAnd00BuckPickup0|2", "loot: partial wire");
        Check(PickupLeftWire("", 2, 127).empty() && PickupLeftWire("a|b", 2, 127).empty() && PickupLeftWire("a.b", 0, 127).empty() &&
                  PickupLeftWire("a.b", kMaxPickupStack + 1, 127).empty(),
              "loot: partial wire refuses empty/barred paths and bad counts");
        Check(PickupLeftWire(std::string(125, 'x'), 7, 127).size() == 127 && PickupLeftWire(std::string(125, 'x'), 17, 127).empty(),
              "loot: partial wire never longer than the field (a cut number would be a different count)");
        std::string p;
        int n = 0;
        Check(ParsePickupLeft("3-Market.ShotgunAnd00BuckPickup0|2", p, n) && p == "3-Market.ShotgunAnd00BuckPickup0" && n == 2,
              "loot: partial parse");
        Check(ParsePickupLeft("a.b|100000", p, n) && n == kMaxPickupStack, "loot: partial parse at the cap");
        bool bad = false;
        for (const char* w : {"", "|2", "a.b", "a.b|", "a.b|0", "a.b|-1", "a.b|+2", "a.b|2x", "a.b| 2", "a.b|100001", "a.b|9999999",
                              "a|b|2", "a.b|00000000002", "chair|x|1"})
            bad |= ParsePickupLeft(w, p, n);
        Check(!bad, "loot: partial parse refuses malformed, zero, negative, oversized and multi-bar input");
        const std::string round = PickupLeftWire("L.P", 37, 127);
        Check(ParsePickupLeft(round, p, n) && p == "L.P" && n == 37, "loot: partial wire round trip");
    }
    Check(PickupLeftApply(4, 2) == 2 && PickupLeftApply(4, 3) == 3, "loot: partial lowers the stack here");
    Check(PickupLeftApply(2, 2) == -1 && PickupLeftApply(2, 4) == -1 && PickupLeftApply(-1, 2) == -1 && PickupLeftApply(4, 0) == -1 &&
              PickupLeftApply(1, 1) == -1,
          "loot: partial never raises, never empties, needs a known stack");
    // Host-only types a guest might send to kToAll to speak for the host: never relayed, never handled.
    for (int t : {65, 66, 69, 71, 73, 75, 80, 83, 87, 90, 113, 128, 162, 163, 164, 165, 178, 184})
        Check(HostRouteClientMsg(static_cast<uint8_t>(t), 255, 10) == RelayAction::Drop, "relay: host-only type from a client dropped");
    // Client -> host types: handled by the host, never relayed even if addressed to everyone.
    for (int t : {18, 21, 64, 68, 74, 85, 117, 160, 161})
        Check(HostRouteClientMsg(static_cast<uint8_t>(t), 255, 10) == RelayAction::HostOnly, "relay: client-to-host type kept on the host");
    Check(HostRouteClientMsg(17, 255, 10) == RelayAction::Relay, "relay: door event relayed");
    Check(HostRouteClientMsg(49, 0, 10) == RelayAction::HostOnly, "relay: addressed to the host");
    Check(HostRouteClientMsg(49, 255, 3 + 1001) == RelayAction::Drop, "relay: oversized payload dropped");
    Check(HostRouteClientMsg(49, 255, 2) == RelayAction::Drop, "relay: short header dropped");
    // Client side: a host-only type stamped with a guest's id (a relay the host should not have made) is refused.
    Check(!ClientAcceptMsg(73, 2, 40), "client: travel order from a guest refused");
    Check(ClientAcceptMsg(73, 0, 40), "client: travel order from the host accepted");
    Check(!ClientAcceptMsg(161, 0, 40), "client: client-to-host type refused");
    Check(ClientAcceptMsg(17, 3, 40) && !ClientAcceptMsg(17, 255, 40), "client: any-player type, sender 255 refused");
    // Budget: normal rate passes, a flood is dropped, a sustained flood is kicked.
    PeerBudget b;
    uint32_t t = 1000;
    bool ok = true;
    for (int s = 0; s < 5; ++s, t += 1000)
        for (int i = 0; i < 150; ++i) ok &= ChargeBudget(b, t, 200) == BudgetVerdict::Ok;
    Check(ok, "budget: 150 msgs/s of 200 bytes pass");
    PeerBudget f;
    int drops = 0, kicks = 0;
    for (int s = 0; s < 6; ++s, t += 1000)
        for (int i = 0; i < 3000; ++i) {
            const BudgetVerdict v = ChargeBudget(f, t, 100);
            drops += v == BudgetVerdict::Drop;
            kicks += v == BudgetVerdict::Kick;
        }
    Check(drops > 0 && kicks > 0, "budget: sustained flood dropped then kicked");
    PeerBudget big;
    Check(ChargeBudget(big, 5, 400u << 10) == BudgetVerdict::Drop, "budget: byte limit");
    // Peer text.
    Check(CleanPeerText("evil\r\n[12:00:00.000][tid 1] net: fake", 64) == "evil [12:00:00.000][tid 1] net: fake",
          "peer text: CR/LF removed");
    Check(CleanPeerText("a\x1b[31mb", 16) == "a [31mb", "peer text: ESC removed");
    Check(CleanPeerText("x\xe2\x80\xae" "gpj.exe", 32) == "x gpj.exe", "peer text: bidi override removed");
    Check(CleanPeerText("a\xe2\x80\xa8" "b", 8) == "a b", "peer text: line separator removed");
    Check(CleanPeerText("\xc3\xa9\xc3\xa9\xc3\xa9", 5) == "\xc3\xa9\xc3\xa9", "peer text: cut on a UTF-8 boundary");
    const char nm[24] = "<a href='x'>Bob&\n";
    Check(CleanPlayerName(nm, sizeof(nm)) == "a href='x'Bob", "player name: markup characters removed");
    const char full[24] = {'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A',
                           'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A'};  // no terminator
    Check(CleanPlayerName(full, sizeof(full)).size() == 23, "player name: unterminated buffer");
    // Log lines: a peer string cannot start a new line or hide text.
    Expect("player 'x\r\n[00:00:00.000][tid 1] fake' joined", "player 'x  [00:00:00.000][tid 1] fake' joined");
    Expect("tab\there", "tab here");
    Expect("rtl\xe2\x80\xae" "txt", "rtl txt");
    Expect("caf\xc3\xa9 ok", "caf\xc3\xa9 ok");
}

// Round 3 hardening (2026-12-27): travel URLs, slot paths, saves, menu text, log bytes, LAN replies, passwords,
// lookup budgets, PvP hit checks and co-op damage clamps.
void HardeningTests() {
    using namespace coop;
    // Travel URLs: the real ones pass, options other than TRAVEL/quiet do not.
    for (const char* u : {"3-market#FromArcadiaPS?TRAVEL", "7-BossFight?TRAVEL", "6-Resi#PlayerStart_First?quiet?TRAVEL",
                          "1-welcome?quiet?TRAVEL", "4-Recreation", "1-medical#MedicalStart"})
        Check(SaneTravelUrl(u), (std::string("travel url accepted: ") + u).c_str());
    for (const char* u : {"", "None?TRAVEL", "Entry", "entry?TRAVEL", "3-market?game=x", "3-market?load", "3-market?restart",
                          "3-market#", "3-market#A#B", "3-market?TRAVEL?listen", "..\\x", "3 market", "3-market?",
                          "#FromArcadiaPS?TRAVEL", "3-market?TRAVEL?Name=x"})
        Check(!SaneTravelUrl(u), (std::string("travel url refused: ") + u).c_str());
    Check(!SaneTravelUrl(std::string(201, 'a')), "travel url refused: too long");

    // Save slot tails.
    Check(SafeSlotTail(L"BSCoopSync.bsb"), "slot tail: the save file");
    Check(SafeSlotTail(L"BSCoopSync\\mainSave.bsg"), "slot tail: an unpacked file");
    Check(SafeSlotTail(L"BSCoopSync\\*"), "slot tail: folder listing");
    Check(SafeSlotTail(L"BSCoopSync/sub/file.bsg"), "slot tail: forward slashes");
    for (const wchar_t* t : {L"BSCoopSync\\..\\..\\x.dll", L"BSCoopSync\\..", L"BSCoopSync\\.\\x", L"BSCoopSync\\C:\\x",
                             L"BSCoopSync\\x:stream", L"\\x", L"BSCoopSync\\. .\\x", L"BSCoopSync\\a|b", L"BSCoopSync\\...\\x"})
        Check(!SafeSlotTail(t), "slot tail refused");
    Check(!SafeSlotTail(nullptr), "slot tail: null refused");

    // Save file header.
    std::vector<uint8_t> save(1000, 0);
    memcpy(save.data(), "RGMH", 4);
    Check(LooksLikeSaveFile(save.data(), save.size(), 64u << 20), "save file: RGMH header accepted");
    Check(!LooksLikeSaveFile(save.data(), 10, 64u << 20), "save file: too short refused");
    Check(!LooksLikeSaveFile(save.data(), save.size(), 500), "save file: over the cap refused");
    save[0] = 'M';
    Check(!LooksLikeSaveFile(save.data(), save.size(), 64u << 20), "save file: other header refused");

    // Flash menu rows: no markup, no control characters; spacing kept.
    Check(PlainMenuText("<font size='99'>A</font> & B") == "font size='99'A/font  B", "menu row: markup removed");
    Check(PlainMenuText("  NAME\x01\x7F") == "  NAME  ", "menu row: control characters become spaces");
    Check(PlainMenuText("MAP  3/8  FFA") == "MAP  3/8  FFA", "menu row: plain text unchanged");

    // Log bytes: invalid UTF-8 is written as \xNN, valid UTF-8 kept.
    Expect("a\xFF" "b", "a\\xFFb");
    Expect("\xC3\xA9t\xC3\xA9", "\xC3\xA9t\xC3\xA9");
    Expect("x\xC3", "x\\xC3");
    Expect("\xE0\x80\x80", "\\xE0\\x80\\x80");
    Expect("\xED\xA0\x80", "\\xED\\xA0\\x80");
    Expect("\xF0\x9F\x98\x80!", "\xF0\x9F\x98\x80!");
    Expect("\xC0\xAF", "\\xC0\\xAF");

    // LAN replies: local senders only, and a few per sender a second.
    using namespace coop::serverlist;
    const std::vector<std::pair<uint32_t, uint32_t>> links = {{0x19000000u, 0xFF000000u}};  // a 25.x VPN adapter
    Check(LanSourceAllowed(0xC0A80105u, {}), "lan: 192.168.1.5 answered");
    Check(LanSourceAllowed(0x0A000001u, {}) && LanSourceAllowed(0xAC1F0001u, {}) && LanSourceAllowed(0x7F000001u, {}),
          "lan: 10/8, 172.16/12, loopback answered");
    Check(LanSourceAllowed(0x64400001u, {}) && LanSourceAllowed(0xA9FE0001u, {}), "lan: CGNAT and link-local answered");
    Check(!LanSourceAllowed(0x08080808u, {}), "lan: internet sender not answered");
    Check(!LanSourceAllowed(0xAC200001u, {}), "lan: 172.32.x is not private");
    Check(LanSourceAllowed(0x19010203u, links), "lan: sender in this PC's own subnet answered");
    LanReplyLimiter lim;
    int allowed = 0;
    for (int i = 0; i < 20; ++i) allowed += lim.Allow(0xC0A80105u, 5000);
    Check(allowed == kLanRepliesPerSource, "lan: replies per sender capped");
    Check(lim.Allow(0xC0A80106u, 5000), "lan: another sender still answered");
    Check(lim.Allow(0xC0A80105u, 6100), "lan: the next second answers again");

    // Join password tag.
    Check(JoinPasswordTag("") == 0, "password: none = 0");
    Check(JoinPasswordTag("rapture") != 0 && JoinPasswordTag("rapture") == JoinPasswordTag("rapture"), "password: stable tag");
    Check(JoinPasswordTag("rapture") != JoinPasswordTag("Rapture"), "password: case matters");

    // Lookup miss budget: the host is never budgeted; a guest past the budget is skipped for the rest of the second.
    MissBudget mb;
    for (uint32_t i = 0; i < kLookupMissesPerSec + 10; ++i) mb.Charge(3, 10000), mb.Charge(0, 10000);
    Check(mb.Over(3, 10500), "lookups: guest over the miss budget");
    Check(!mb.Over(0, 10500) && !mb.Over(4, 10500), "lookups: host and other guests not budgeted");
    Check(!mb.Over(3, 11001), "lookups: budget resets after a second");

    // Capped maps.
    std::map<std::string, int> cm;
    for (int i = 0; i < 100; ++i) {
        CapMap(cm, 50);
        cm[std::to_string(i)] = i;
    }
    Check(cm.size() <= 50, "maps: capped");

    // Rejection log: once per window per peer, with the count.
    RejectLog rl;
    uint32_t n = 0;
    Check(rl.Note(2, 1000, n) && n == 1, "reject log: first logged");
    Check(!rl.Note(2, 1500, n) && !rl.Note(2, 2000, n), "reject log: quiet inside the window");
    Check(rl.Note(2, 7000, n) && n == 3, "reject log: next window logs the count");
    Check(rl.Note(5, 1600, n) && n == 1, "reject log: per peer");

    // PvP hits: real hits pass.
    auto full = [](float amount, float dist) {
        HitFacts f;
        static uint8_t ty[2] = {8, 9};
        static float am[2], ch[2] = {1.f, 0.5f};
        am[0] = amount;
        am[1] = 0.f;
        f.nStim = 2;
        f.stimType = ty;
        f.stimAmount = am;
        f.stimChance = ch;
        f.attackerKnown = true;
        f.distance = dist;
        return f;
    };
    Check(CheckPvpHit(full(52.f, 1500.f)) == nullptr, "pvp: machine gun hit accepted");
    Check(CheckPvpHit(full(562.5f, 4000.f)) == nullptr, "pvp: crossbow bolt accepted");
    HitFacts mel = full(40.f, 150.f);
    mel.melee = true;
    Check(CheckPvpHit(mel) == nullptr, "pvp: wrench hit in reach accepted");
    HitFacts unknown = full(52.f, 0.f);
    unknown.attackerKnown = false;
    Check(CheckPvpHit(unknown) == nullptr, "pvp: no position for the attacker: range not judged");
    HitFacts justDied = full(52.f, 1500.f);
    justDied.attackerDeadMs = 2000;
    Check(CheckPvpHit(justDied) == nullptr, "pvp: projectile from a player who just died accepted");
    // Impossible hits are refused.
    Check(CheckPvpHit(full(100000.f, 500.f)) != nullptr, "pvp: damage over the cap refused");
    Check(CheckPvpHit(full(-50.f, 500.f)) != nullptr, "pvp: negative damage refused");
    Check(CheckPvpHit(full(std::numeric_limits<float>::quiet_NaN(), 500.f)) != nullptr, "pvp: NaN damage refused");
    Check(CheckPvpHit(full(52.f, 60000.f)) != nullptr, "pvp: out of range refused");
    HitFacts distant = full(40.f, 3000.f);
    distant.melee = true;
    Check(CheckPvpHit(distant) != nullptr, "pvp: melee from across the room refused");
    HitFacts dead = full(52.f, 500.f);
    dead.attackerDeadMs = 20000;
    Check(CheckPvpHit(dead) != nullptr, "pvp: attacker long dead refused");
    HitFacts other = full(52.f, 500.f);
    other.sameMap = false;
    Check(CheckPvpHit(other) != nullptr, "pvp: attacker on another map refused");
    HitFacts badType = full(52.f, 500.f);
    static uint8_t bt[2] = {200, 8};
    badType.stimType = bt;
    Check(CheckPvpHit(badType) != nullptr, "pvp: stimulus type outside the enum refused");
    HitFacts many = full(52.f, 500.f);
    many.nStim = 9;
    Check(CheckPvpHit(many) != nullptr, "pvp: too many stimuli refused");
    HitFacts crit = full(52.f, 500.f);
    crit.crit = 1e9f;
    Check(CheckPvpHit(crit) != nullptr, "pvp: crit out of range refused");
    HitFacts simple;
    simple.simple = true;
    simple.simpleType = 8;
    simple.simpleAmount = 30.f;
    Check(CheckPvpHit(simple) == nullptr, "pvp: simple hit accepted");
    simple.simpleType = 38;
    Check(CheckPvpHit(simple) != nullptr, "pvp: simple hit type outside the enum refused");
    // Fire rate: an automatic weapon passes, a flood of hits or of big hits does not.
    HitRate r;
    bool ok = true;
    for (int i = 0; i < 12; ++i) ok &= ChargeHitRate(r, 20000 + i * 80, 52.f);
    Check(ok, "pvp: machine gun fire rate accepted");
    HitRate shotgun;
    ok = true;
    for (int i = 0; i < 16; ++i) ok &= ChargeHitRate(shotgun, 30000 + (i / 8) * 900, 25.f);
    Check(ok, "pvp: shotgun pellets accepted");
    HitRate flood;
    int refused = 0;
    for (int i = 0; i < 100; ++i) refused += !ChargeHitRate(flood, 40000 + i, 10.f);
    Check(refused == 100 - static_cast<int>(kMaxHitsPerSec), "pvp: hit flood capped");
    HitRate big;
    refused = 0;
    for (int i = 0; i < 10; ++i) refused += !ChargeHitRate(big, 50000 + i * 50, 562.f);
    Check(refused == 10 - static_cast<int>(kMaxBigHitsPerSec), "pvp: big hits per second capped");
    Check(HitTotal(full(52.f, 0.f)) == 52.f, "pvp: hit total");

    // Co-op damage claims: only impossible numbers go.
    Check(PlausibleCoopDamage(52.f, 0.f, 1.f, 1) && PlausibleCoopDamage(0.f, 0.f, 1.f, 0), "coop: normal damage accepted");
    Check(PlausibleCoopDamage(3000.f, 2.f, 1.f, 3), "coop: a big boss hit accepted");
    Check(!PlausibleCoopDamage(1e9f, 0.f, 1.f, 1), "coop: impossible damage refused");
    Check(!PlausibleCoopDamage(-5.f, 0.f, 1.f, 1), "coop: negative damage refused");
    Check(!PlausibleCoopDamage(std::numeric_limits<float>::infinity(), 0.f, 1.f, 1), "coop: infinite damage refused");
    Check(!PlausibleCoopDamage(10.f, 0.f, 1.f, 200), "coop: impossible hit count refused");
}

// 16-player FFA/TDM (2026-12-27): limits per mode, bots under the limit, scoreboard columns, place names, spawn rings,
// and the host -> client state batches.
void PlayerCapTests() {
    using namespace coop;
    const PlayerLimits d = MakePlayerLimits(0, 0, 0);
    Check(d.coop == 4 && d.pvp == 16 && d.horde == 8, "limits: defaults 4 / 16 / 8");
    const PlayerLimits c = MakePlayerLimits(99, 99, 99);
    Check(c.coop == 8 && c.pvp == 16 && c.horde == 8, "limits: clamped to the hard caps");
    Check(MakePlayerLimits(1, 1, 1).pvp == 2, "limits: at least 2");
    Check(PlayerLimitFor(SessionKind::Ffa, d) == 16 && PlayerLimitFor(SessionKind::Tdm, d) == 16, "limit: FFA/TDM 16");
    Check(PlayerLimitFor(SessionKind::Coop, d) == 4 && PlayerLimitFor(SessionKind::Horde, d) == 8, "limit: co-op 4, Horde 8");
    // Host + 15 guests = 16: the 16th guest is refused; a server copy (no player) takes 16 guests.
    Check(JoinAllowed(14, true, 16) && !JoinAllowed(15, true, 16), "join: host + 15 guests is full");
    Check(JoinAllowed(15, false, 16) && !JoinAllowed(16, false, 16), "join: server copy + 16 guests is full");
    Check(!JoinAllowed(3, true, 4) && JoinAllowed(2, true, 4), "join: co-op 4");
    Check(!JoinAllowed(7, true, 4), "join: over a lowered limit stays refused (no kick, no join)");
    Check(kTransportSlots >= kMaxSessionPlayers + 1, "transport: a slot left to tell a joiner 'full'");
    Check(BotsAllowed(4, 2, 16) == 4 && BotsAllowed(8, 12, 16) == 4 && BotsAllowed(8, 16, 16) == 0 && BotsAllowed(-1, 0, 16) == 0,
          "bots: players + bots within the limit");
    BoardLayout b = ScoreboardLayout(10, 10);
    Check(b.columns == 1 && b.rowsPerColumn == 10, "board: 10 rows, one column");
    b = ScoreboardLayout(11, 10);
    Check(b.columns == 2 && b.rowsPerColumn == 6, "board: 11 rows, 6 + 5");
    b = ScoreboardLayout(16, 10);
    Check(b.columns == 2 && b.rowsPerColumn == 8, "board: 16 rows, 8 + 8");
    b = ScoreboardLayout(24, 10);
    Check(b.columns == 3 && b.rowsPerColumn == 8, "board: 16 players + 8 bots, 3 x 8");
    Check(ScoreboardLayout(0, 10).rowsPerColumn == 0, "board: empty");
    Check(OrdinalText(1) == "1st" && OrdinalText(2) == "2nd" && OrdinalText(3) == "3rd" && OrdinalText(4) == "4th",
          "place: 1st-4th");
    Check(OrdinalText(11) == "11th" && OrdinalText(12) == "12th" && OrdinalText(13) == "13th" && OrdinalText(16) == "16th",
          "place: teens");
    Check(OrdinalText(21) == "21st" && OrdinalText(22) == "22nd" && OrdinalText(0) == "-", "place: 21st, 22nd, none");
    // Rings: slot 0 is the point; 16 players at one point all stand apart (>= 90 uu).
    float pts[16][2];
    for (int k = 0; k < 16; ++k) SpawnRingOffset(k, &pts[k][0], &pts[k][1]);
    Check(pts[0][0] == 0.f && pts[0][1] == 0.f, "ring: slot 0 is the point");
    float minD = 1e9f, maxR = 0.f;
    for (int i = 0; i < 16; ++i) {
        maxR = (std::max)(maxR, sqrtf(pts[i][0] * pts[i][0] + pts[i][1] * pts[i][1]));
        for (int j = i + 1; j < 16; ++j) {
            const float dx = pts[i][0] - pts[j][0], dy = pts[i][1] - pts[j][1];
            minD = (std::min)(minD, sqrtf(dx * dx + dy * dy));
        }
    }
    Check(minD >= 90.f, "ring: 16 players stand >= 90 uu apart");
    Check(maxR <= 301.f, "ring: 16 players within 300 uu of the point");
}

void StateBatchTests() {
    using namespace coop;
    std::vector<CompactState> in;
    for (int i = 0; i < 15; ++i) {
        CompactState e;
        e.id = static_cast<uint8_t>(i + 1);
        e.x = 100.5f * i, e.y = -3.25f * i, e.z = 7.f;
        e.yaw = static_cast<uint16_t>(1000 * i), e.pitch = 65000, e.roll = 1;
        e.physics = 1, e.flags = static_cast<uint8_t>(i & 3);
        e.vx = PackVelocity(250.6f), e.vy = PackVelocity(-99999.f), e.vz = PackVelocity(0.f);
        e.hasInfo = (i % 2) == 0;
        if (e.hasInfo) e.name = "Player " + std::to_string(i), e.map = "4-Recreation";
        in.push_back(e);
    }
    Check(PackVelocity(250.6f) == 251 && PackVelocity(-99999.f) == -32767 && PackVelocity(NAN) == 0, "batch: velocity pack");
    size_t next = 0;
    std::vector<uint8_t> pkt;
    Check(EncodeStateBatch(in, &next, pkt) && next == in.size(), "batch: 15 players fit one batch");
    Check(pkt.size() <= kStateBatchMaxBytes, "batch: under the MTU budget");
    Check(pkt.size() < 15 * 96, "batch: smaller than 15 protocol-2 state messages");
    std::vector<CompactState> out;
    Check(DecodeStateBatch(pkt.data(), pkt.size(), out) && out.size() == 15, "batch: decodes 15");
    bool same = out.size() == 15;
    for (size_t i = 0; same && i < out.size(); ++i)
        same = out[i].id == in[i].id && out[i].x == in[i].x && out[i].y == in[i].y && out[i].yaw == in[i].yaw &&
               out[i].pitch == in[i].pitch && out[i].vx == in[i].vx && out[i].vy == in[i].vy && out[i].flags == in[i].flags &&
               out[i].hasInfo == in[i].hasInfo && out[i].name == in[i].name && out[i].map == in[i].map;
    Check(same, "batch: round trip");
    // All 15 with info (a new joiner): split into several batches, each under the budget, none lost.
    for (auto& e : in) e.hasInfo = true, e.name = std::string(23, 'N'), e.map = std::string(31, 'M');
    next = 0;
    size_t total = 0, batches = 0;
    bool under = true;
    while (next < in.size() && EncodeStateBatch(in, &next, pkt)) {
        ++batches;
        under &= pkt.size() <= kStateBatchMaxBytes;
        Check(DecodeStateBatch(pkt.data(), pkt.size(), out), "batch: split part decodes");
        total += out.size();
    }
    Check(total == 15 && batches >= 2 && under, "batch: full info splits under the budget");
    // Malformed input: truncated, trailing bytes, wrong type, bad bits, oversized string, NaN position, id 255.
    next = 0;
    in.resize(3);
    EncodeStateBatch(in, &next, pkt);
    Check(!DecodeStateBatch(pkt.data(), pkt.size() - 1, out) && out.empty(), "batch: truncated rejected");
    std::vector<uint8_t> extra = pkt;
    extra.push_back(0);
    Check(!DecodeStateBatch(extra.data(), extra.size(), out), "batch: trailing bytes rejected");
    std::vector<uint8_t> t = pkt;
    t[0] = 3;
    Check(!DecodeStateBatch(t.data(), t.size(), out), "batch: wrong type rejected");
    t = pkt;
    t[3] = 2;  // first entry's bits
    Check(!DecodeStateBatch(t.data(), t.size(), out), "batch: unknown bits rejected");
    t = pkt;
    t[1] = 200;  // count larger than the entries
    Check(!DecodeStateBatch(t.data(), t.size(), out), "batch: overstated count rejected");
    t = pkt;
    t[2 + kStateEntryBytes] = 40;  // name length 40 > 23
    Check(!DecodeStateBatch(t.data(), t.size(), out), "batch: overlong name rejected");
    t = pkt;
    const float nan = NAN;
    memcpy(&t[4], &nan, 4);
    Check(!DecodeStateBatch(t.data(), t.size(), out), "batch: NaN position rejected");
    t = pkt;
    t[2] = 255;
    Check(!DecodeStateBatch(t.data(), t.size(), out), "batch: id 255 rejected");
    Check(!DecodeStateBatch(nullptr, 0, out) && !DecodeStateBatch(pkt.data(), 1, out), "batch: empty rejected");
    // Fuzz: random bytes never crash and never decode garbage past the buffer.
    uint32_t r = 12345;
    int accepted = 0;
    for (int n = 0; n < 20000; ++n) {
        std::vector<uint8_t> f(1 + (r % 300));
        for (auto& x : f) r = r * 1664525u + 1013904223u, x = static_cast<uint8_t>(r >> 24);
        f[0] = kStateBatchType;
        accepted += DecodeStateBatch(f.data(), f.size(), out) ? 1 : 0;
    }
    Check(accepted < 20000, "batch: fuzz (no crash)");
    // Rates: near 20 Hz, far 10 Hz, another map 4 Hz.
    Check(StateMinIntervalMs(true, 100.f) < 50 && StateMinIntervalMs(true, 7000.f * 7000.f) >= 90 &&
              StateMinIntervalMs(false, 0.f) >= 240,
          "batch: relay rates by distance and map");
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
    SanitizeTests();
    WirePolicyTests();
    HardeningTests();
    SwfTests(argc, argv);
    GuestKitTests();
    ServerListTests();
    PlayerCapTests();
    StateBatchTests();
    printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
