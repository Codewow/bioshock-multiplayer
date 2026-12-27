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
}  // namespace

int wmain(int argc, wchar_t** argv) {
    SanitizeTests();
    SwfTests(argc, argv);
    printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
