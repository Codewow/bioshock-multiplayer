// Log privacy: one sanitizer applied to every log line (see log.h). No game or engine dependencies, so
// it can also be built into a small test program and run over existing logs.
#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <cstdint>
#include <cctype>
#include <cstring>
#include <cwctype>
#include <string>
#include <vector>

#include "log.h"

#pragma comment(lib, "shell32.lib")

namespace coop {
namespace {
struct Secret {
    std::string lower;  // ASCII-lowercased value to find (case-insensitive)
    std::string repl;
    bool word;          // must not touch letters/digits on either side (names, numbers)
};
SRWLOCK g_secLock = SRWLOCK_INIT;
std::vector<Secret> g_secrets;  // longest first

bool IsAlnum(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; }
bool IsDigit(char c) { return c >= '0' && c <= '9'; }
char Lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }
std::string LowerStr(std::string s) {
    for (char& c : s) c = Lower(c);
    return s;
}

std::string ToNarrow(const std::wstring& w, UINT cp) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(cp, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n : 0, '\0');
    if (n > 0) WideCharToMultiByte(cp, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

// Caller holds the lock exclusively.
void AddLocked(const std::string& value, const std::string& repl, bool word) {
    if (value.size() < 2) return;
    const std::string low = LowerStr(value);
    for (const Secret& s : g_secrets)
        if (s.lower == low) return;
    g_secrets.push_back({low, repl, word});
    std::stable_sort(g_secrets.begin(), g_secrets.end(),
                     [](const Secret& a, const Secret& b) { return a.lower.size() > b.lower.size(); });
}

// A folder root, in both slash styles and both narrow encodings the mod logs paths in.
void AddPathLocked(std::wstring path, const char* repl) {
    while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/')) path.pop_back();
    if (path.size() < 4) return;  // never a bare drive root
    for (UINT cp : {static_cast<UINT>(CP_UTF8), static_cast<UINT>(CP_ACP)}) {
        std::string p = ToNarrow(path, cp);
        AddLocked(p, repl, false);
        std::replace(p.begin(), p.end(), '\\', '/');
        AddLocked(p, repl, false);
    }
}

void AddNameLocked(const std::wstring& name, const char* repl) {
    // Generic account names are not personal and would mangle ordinary log words.
    static const char* const kGeneric[] = {"user", "users", "admin", "administrator", "owner", "pc", "player", "host",
                                           "guest", "default", "public", "system", "windows"};
    for (UINT cp : {static_cast<UINT>(CP_UTF8), static_cast<UINT>(CP_ACP)}) {
        const std::string n = ToNarrow(name, cp);
        if (n.size() < 2) continue;
        const std::string low = LowerStr(n);
        bool generic = false;
        for (const char* g : kGeneric) generic |= low == g;
        if (!generic) AddLocked(n, repl, true);
    }
}

std::wstring Env(const wchar_t* name) {
    wchar_t buf[MAX_PATH * 2];
    const DWORD n = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
    return (n > 0 && n < std::size(buf)) ? std::wstring(buf, n) : std::wstring();
}
std::wstring Folder(int csidl) {
    wchar_t buf[MAX_PATH];
    return SUCCEEDED(SHGetFolderPathW(nullptr, csidl, nullptr, SHGFP_TYPE_CURRENT, buf)) ? std::wstring(buf) : std::wstring();
}

// a.b.c.d at s[i] (each part 0-255, not part of a longer dotted number). Returns its length or 0.
size_t MatchIpv4(const std::string& s, size_t i, int oct[4]) {
    if (i > 0 && (IsDigit(s[i - 1]) || s[i - 1] == '.' || IsAlnum(s[i - 1]))) return 0;
    size_t p = i;
    for (int k = 0; k < 4; ++k) {
        size_t d = 0;
        int v = 0;
        while (p < s.size() && IsDigit(s[p]) && d < 4) v = v * 10 + (s[p++] - '0'), ++d;
        if (d == 0 || d > 3 || v > 255) return 0;
        oct[k] = v;
        if (k < 3) {
            if (p >= s.size() || s[p] != '.') return 0;
            ++p;
        }
    }
    if (p < s.size() && (IsAlnum(s[p]) || (s[p] == '.' && p + 1 < s.size() && IsDigit(s[p + 1])))) return 0;
    return p - i;
}
const char* IpClass(const int o[4]) {
    if (o[0] == 0 && o[1] == 0 && o[2] == 0 && o[3] == 0) return nullptr;  // "any": keep as is
    if (o[0] == 127) return "local";
    if (o[0] == 10 || (o[0] == 172 && o[1] >= 16 && o[1] <= 31) || (o[0] == 192 && o[1] == 168) ||
        (o[0] == 169 && o[1] == 254) || (o[0] == 100 && o[1] >= 64 && o[1] <= 127))
        return "lan";
    return "x.x.x.x";
}
// 17-digit SteamID64 (individual accounts: 7656119...).
size_t MatchSteam64(const std::string& s, size_t i) {
    if (i > 0 && IsAlnum(s[i - 1])) return 0;
    if (s.compare(i, 7, "7656119") != 0) return 0;
    size_t p = i;
    while (p < s.size() && IsDigit(s[p])) ++p;
    if (p - i != 17 || (p < s.size() && IsAlnum(s[p]))) return 0;
    return 17;
}

bool IsHex(char c) { return IsDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
int HexVal(char c) { return IsDigit(c) ? c - '0' : (Lower(c) - 'a' + 10); }

// A whole string that is one dotted IPv4 address.
bool ParseIpv4(const std::string& s, int oct[4]) { return !s.empty() && IsDigit(s[0]) && MatchIpv4(s, 0, oct) == s.size(); }

// IPv6 text t (no brackets, no zone): its 8 groups. Returns false if t is not a valid address.
bool ParseIpv6(const std::string& t, uint16_t g[8]) {
    if (t.size() < 2 || std::count(t.begin(), t.end(), ':') < 2) return false;
    const size_t dbl = t.find("::");
    if (dbl != std::string::npos && t.find("::", dbl + 1) != std::string::npos) return false;
    // Parts on each side of "::" (or the whole thing).
    auto split = [](const std::string& part, std::vector<std::string>& out) {
        out.clear();
        if (part.empty()) return;
        size_t a = 0;
        for (;;) {
            const size_t b = part.find(':', a);
            out.push_back(part.substr(a, b == std::string::npos ? std::string::npos : b - a));
            if (b == std::string::npos) break;
            a = b + 1;
        }
    };
    std::vector<std::string> head, tail;
    if (dbl == std::string::npos) split(t, head);
    else split(t.substr(0, dbl), head), split(t.substr(dbl + 2), tail);
    std::vector<uint16_t> hv, tv;
    auto groups = [](const std::vector<std::string>& parts, std::vector<uint16_t>& out, bool last) {
        for (size_t k = 0; k < parts.size(); ++k) {
            const std::string& p = parts[k];
            if (last && k + 1 == parts.size() && p.find('.') != std::string::npos) {  // embedded IPv4 tail
                int o[4];
                if (!ParseIpv4(p, o)) return false;
                out.push_back(static_cast<uint16_t>(o[0] << 8 | o[1]));
                out.push_back(static_cast<uint16_t>(o[2] << 8 | o[3]));
                continue;
            }
            if (p.empty() || p.size() > 4) return false;
            unsigned v = 0;
            for (char c : p) {
                if (!IsHex(c)) return false;
                v = v * 16 + HexVal(c);
            }
            out.push_back(static_cast<uint16_t>(v));
        }
        return true;
    };
    if (!groups(head, hv, dbl == std::string::npos) || !groups(tail, tv, true)) return false;
    const size_t n = hv.size() + tv.size();
    if (dbl == std::string::npos ? n != 8 : n > 7) return false;
    for (int k = 0; k < 8; ++k) g[k] = 0;
    for (size_t k = 0; k < hv.size(); ++k) g[k] = hv[k];
    for (size_t k = 0; k < tv.size(); ++k) g[8 - tv.size() + k] = tv[k];
    return true;
}
// nullptr = keep as is (the unspecified address "::").
const char* Ipv6Class(const uint16_t g[8]) {
    bool zero6 = true;
    for (int k = 0; k < 6; ++k) zero6 &= g[k] == 0;
    if (zero6 && g[6] == 0 && g[7] == 0) return nullptr;
    if (zero6 && g[6] == 0 && g[7] == 1) return "local";
    bool zero5 = true;
    for (int k = 0; k < 5; ++k) zero5 &= g[k] == 0;
    if (zero5 && g[5] == 0xFFFF) {  // ::ffff:a.b.c.d (IPv4-mapped)
        const int o[4] = {g[6] >> 8, g[6] & 0xFF, g[7] >> 8, g[7] & 0xFF};
        return IpClass(o) ? IpClass(o) : "x.x.x.x";
    }
    if ((g[0] & 0xFFC0) == 0xFE80 || (g[0] & 0xFE00) == 0xFC00) return "lan";  // link-local, unique local
    return "x:x::x";
}
// An IPv6 address at s[i] (not inside a longer word or C++ name). Returns its length or 0; *cls its class.
size_t MatchIpv6(const std::string& s, size_t i, const char** cls) {
    if (i > 0 && (IsAlnum(s[i - 1]) || s[i - 1] == ':' || s[i - 1] == '.' || s[i - 1] == '_')) return 0;
    size_t p = i;
    while (p < s.size() && (IsHex(s[p]) || s[p] == ':' || s[p] == '.')) ++p;
    if (p < s.size() && (IsAlnum(s[p]) || s[p] == '_')) return 0;
    // Sentence punctuation after it ("... ::1." or "fe80::1:") is not part of it.
    while (p > i && (s[p - 1] == '.' || (s[p - 1] == ':' && !(p >= i + 2 && s[p - 2] == ':')))) --p;
    if (p - i < 2 || std::count(s.begin() + i, s.begin() + p, ':') < 2) return 0;
    uint16_t g[8];
    if (!ParseIpv6(s.substr(i, p - i), g)) return 0;
    *cls = Ipv6Class(g);
    return p - i;
}

// [U:1:12345] (SteamID3; any account type letter, optional instance) or STEAM_0:1:12345 (SteamID2).
size_t MatchSteamText(const std::string& s, size_t i) {
    if (s[i] == '[' && i + 5 < s.size() && std::isalpha(static_cast<unsigned char>(s[i + 1])) && s[i + 2] == ':' &&
        IsDigit(s[i + 3]) && s[i + 4] == ':') {
        size_t p = i + 5, d = 0;
        while (p < s.size() && IsDigit(s[p])) ++p, ++d;
        if (d && p < s.size() && s[p] == ':') {  // [A:1:123:456] instance
            ++p;
            while (p < s.size() && IsDigit(s[p])) ++p;
        }
        if (d && p < s.size() && s[p] == ']') return p + 1 - i;
        return 0;
    }
    if ((s[i] == 'S' || s[i] == 's') && (i == 0 || !IsAlnum(s[i - 1])) && i + 10 < s.size() &&
        _strnicmp(s.c_str() + i, "STEAM_", 6) == 0 && IsDigit(s[i + 6]) && s[i + 7] == ':' && IsDigit(s[i + 8]) &&
        s[i + 9] == ':' && IsDigit(s[i + 10])) {
        size_t p = i + 10;
        while (p < s.size() && IsDigit(s[p])) ++p;
        return p - i;
    }
    return 0;
}

bool EndsWithI(const std::string& s, const char* suffix) {
    const size_t n = strlen(suffix);
    return s.size() >= n && _stricmp(s.c_str() + s.size() - n, suffix) == 0;
}
bool GenericHostWord(const std::string& low) {
    static const char* const kWords[] = {"host", "server", "local", "lan", "localhost", "pc", "game", "steam", "none",
                                         "off", "join", "player", "guest", "default", "any", "desktop", "laptop"};
    for (const char* w : kWords)
        if (low == w) return true;
    return false;
}
}  // namespace

std::string LogAddress(const std::string& addrIn) {
    std::string a = addrIn;
    while (!a.empty() && a.back() == ' ') a.pop_back();
    while (!a.empty() && a.front() == ' ') a.erase(a.begin());
    if (a.empty()) return a;
    if (a.size() > 2 && a.front() == '[' && a.back() == ']') a = a.substr(1, a.size() - 2);
    int o[4];
    if (ParseIpv4(a, o)) {
        const char* c = IpClass(o);
        return c ? c : a;
    }
    uint16_t g[8];
    const size_t pct = a.find('%');
    if (ParseIpv6(a.substr(0, pct), g)) {
        const char* c = Ipv6Class(g);
        return c ? c : a;
    }
    const std::string low = LowerStr(a);
    if (low == "localhost" || EndsWithI(low, ".localhost")) return "local";
    // A name without dots (a PC on this network) or a local-only domain.
    if (low.find('.') == std::string::npos || EndsWithI(low, ".local") || EndsWithI(low, ".lan") ||
        EndsWithI(low, ".home") || EndsWithI(low, ".internal") || EndsWithI(low, ".home.arpa") || EndsWithI(low, ".localdomain"))
        return "lan";
    return "host";
}

void LogAddAddressSecret(const std::string& addr) {
    const std::string cls = LogAddress(addr);
    if (cls != "lan" && cls != "host") return;  // IPs are masked by pattern; localhost is not personal
    std::string a = addr;
    while (!a.empty() && a.back() == ' ') a.pop_back();
    while (!a.empty() && a.front() == ' ') a.erase(a.begin());
    int o[4];
    uint16_t g[8];
    if (a.size() < 3 || GenericHostWord(LowerStr(a)) || ParseIpv4(a, o) || ParseIpv6(a, g)) return;
    AcquireSRWLockExclusive(&g_secLock);
    AddLocked(a, cls, true);
    ReleaseSRWLockExclusive(&g_secLock);
}

// Called from LogInit (DllMain): only kernel32/shell32 lookups the game itself has already made.
void LogSanitizeInit() {
    AcquireSRWLockExclusive(&g_secLock);
    // Game folder (…\BioShock Remastered, the parent of Build\Final).
    wchar_t exe[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        std::wstring dir(exe, n);
        dir = dir.substr(0, dir.find_last_of(L"\\/"));
        std::wstring low = dir;
        std::transform(low.begin(), low.end(), low.begin(), ::towlower);
        const std::wstring tail = L"\\build\\final";
        if (low.size() > tail.size() && low.compare(low.size() - tail.size(), tail.size(), tail) == 0)
            AddPathLocked(dir.substr(0, dir.size() - tail.size()), "<game>");
        else
            AddPathLocked(dir, "<game>");
    }
    AddPathLocked(Folder(CSIDL_PERSONAL), "<docs>");
    AddPathLocked(Folder(CSIDL_LOCAL_APPDATA), "<appdata>\\Local");
    AddPathLocked(Env(L"LOCALAPPDATA"), "<appdata>\\Local");
    AddPathLocked(Folder(CSIDL_APPDATA), "<appdata>\\Roaming");
    AddPathLocked(Env(L"APPDATA"), "<appdata>\\Roaming");
    for (const wchar_t* od : {L"OneDrive", L"OneDriveConsumer", L"OneDriveCommercial"}) AddPathLocked(Env(od), "<onedrive>");
    const std::wstring home = Folder(CSIDL_PROFILE).empty() ? Env(L"USERPROFILE") : Folder(CSIDL_PROFILE);
    if (!home.empty()) {
        AddPathLocked(home + L"\\AppData", "<appdata>");
        AddPathLocked(home, "<home>");
        AddNameLocked(home.substr(home.find_last_of(L"\\/") + 1), "<user>");  // profile folder name
    }
    wchar_t tmp[MAX_PATH];
    const DWORD tn = GetTempPathW(MAX_PATH, tmp);
    if (tn > 0 && tn < MAX_PATH) AddPathLocked(std::wstring(tmp, tn), "<temp>");
    AddNameLocked(Env(L"USERNAME"), "<user>");
    wchar_t pc[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD pcn = MAX_COMPUTERNAME_LENGTH + 1;
    if (GetComputerNameW(pc, &pcn)) AddNameLocked(std::wstring(pc, pcn), "<pc>");
    AddNameLocked(Env(L"USERDOMAIN"), "<pc>");
    ReleaseSRWLockExclusive(&g_secLock);
}

void LogAddSecret(const char* value, const char* replacement) {
    if (!value || !replacement) return;
    AcquireSRWLockExclusive(&g_secLock);
    AddLocked(value, replacement, true);
    ReleaseSRWLockExclusive(&g_secLock);
}

std::string LogSanitize(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 16);
    AcquireSRWLockShared(&g_secLock);
    for (size_t i = 0; i < in.size();) {
        bool hit = false;
        const char c0 = Lower(in[i]);
        for (const Secret& s : g_secrets) {
            const size_t len = s.lower.size();
            if (s.lower[0] != c0 || i + len > in.size()) continue;
            size_t k = 1;
            while (k < len && Lower(in[i + k]) == s.lower[k]) ++k;
            if (k < len) continue;
            const bool after = i + len < in.size() && IsAlnum(in[i + len]);
            if (after || (s.word && i > 0 && IsAlnum(in[i - 1]))) continue;
            out += s.repl;
            i += len;
            hit = true;
            break;
        }
        if (hit) continue;
        if (in[i] == '[' || in[i] == 'S' || in[i] == 's') {
            if (size_t len = MatchSteamText(in, i)) {
                out += "<steamid>";
                i += len;
                continue;
            }
        }
        if (IsHex(in[i]) || in[i] == ':') {
            const char* cls = nullptr;
            if (size_t len = MatchIpv6(in, i, &cls)) {
                // A dotted IPv4 address alone is handled below (MatchIpv6 needs two colons, so it never takes one).
                out.append(cls ? std::string(cls) : in.substr(i, len));
                i += len;
                continue;
            }
        }
        if (IsDigit(in[i])) {
            int oct[4];
            if (size_t len = MatchIpv4(in, i, oct)) {
                const char* cls = IpClass(oct);
                out.append(cls ? cls : in.substr(i, len).c_str());
                i += len;
                continue;
            }
            if (size_t len = MatchSteam64(in, i)) {
                out += "<steamid>";
                i += len;
                continue;
            }
            // Skip the rest of this number so a secret/IP never starts inside it.
            while (i < in.size() && IsDigit(in[i])) out += in[i++];
            continue;
        }
        // Security (2026-12-27): peer text (names, paths, lobby strings) must not forge log lines or hide text. C0
        // controls (CR/LF, ESC, ...), DEL, C1 controls, U+2028/2029 and bidi overrides become a space.
        {
            const unsigned char c = static_cast<unsigned char>(in[i]);
            size_t bad = (c < 0x20 || c == 0x7F) ? 1 : 0;
            if (!bad && c == 0xC2 && i + 1 < in.size()) {
                const unsigned char d = static_cast<unsigned char>(in[i + 1]);
                if (d >= 0x80 && d <= 0x9F) bad = 2;
            }
            if (!bad && c == 0xE2 && i + 2 < in.size()) {
                const unsigned char d = static_cast<unsigned char>(in[i + 1]), e = static_cast<unsigned char>(in[i + 2]);
                if ((d == 0x80 && (e == 0x8E || e == 0x8F || (e >= 0xA8 && e <= 0xAE))) || (d == 0x81 && e >= 0xA6 && e <= 0xA9)) bad = 3;
            }
            if (bad) {
                out += ' ';
                i += bad;
                continue;
            }
            // Bytes that are not valid UTF-8 (random peer bytes) are written as \xNN, so a log stays readable text.
            if (c >= 0x80) {
                const size_t len = c >= 0xC2 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
                bool valid = len && i + len <= in.size();
                for (size_t k = 1; valid && k < len; ++k) valid = (static_cast<unsigned char>(in[i + k]) & 0xC0) == 0x80;
                if (valid && len == 3) {
                    const unsigned char d = static_cast<unsigned char>(in[i + 1]);
                    valid = !(c == 0xE0 && d < 0xA0) && !(c == 0xED && d >= 0xA0);  // overlong, surrogates
                }
                if (valid && len == 4) {
                    const unsigned char d = static_cast<unsigned char>(in[i + 1]);
                    valid = !(c == 0xF0 && d < 0x90) && !(c == 0xF4 && d >= 0x90);
                }
                if (!valid) {
                    static const char kHex[] = "0123456789ABCDEF";
                    out += "\\x";
                    out += kHex[c >> 4];
                    out += kHex[c & 15];
                    ++i;
                    continue;
                }
                out.append(in, i, len);
                i += len;
                continue;
            }
        }
        out += in[i++];
    }
    ReleaseSRWLockShared(&g_secLock);
    return out;
}
}  // namespace coop
