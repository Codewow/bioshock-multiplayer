// Offline tests (no game process): the log sanitizer and the runtime pausePC.swf patch.
//   coop_tests [pausePC.swf [reference.swf]]
// Without a movie path it looks for ..\ContentBaked\pc\FlashMovies\pausePC.swf next to the repo (read only).
// reference.swf: a patched movie made the old way (the pre-recipe pause_patch.inc); compared byte for byte.
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../src/log.h"
#include "../src/swfpatch.h"
#include "../src/guestkit.h"
#include "../src/wire_policy.h"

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

// Security (2026-12-27): message routing policy, receive budgets, peer text, log line forging.
void WirePolicyTests() {
    using namespace coop;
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
}  // namespace

int wmain(int argc, wchar_t** argv) {
    SanitizeTests();
    WirePolicyTests();
    SwfTests(argc, argv);
    GuestKitTests();
    printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
