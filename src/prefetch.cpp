// Next-level prefetch (file cache warming). See prefetch.h.
#include "prefetch.h"

#include <windows.h>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "config.h"
#include "engine.h"
#include "iat_hook.h"
#include "log.h"
#include "perf.h"
#include "net.h"

namespace coop {
namespace {
bool g_enabled = true;
std::wstring g_mapsDir;  // <game>\ContentBaked\pc\Maps\ (trailing backslash)

const char* const kCampaign[] = {"0-Lighthouse", "1-Welcome", "1-Medical",    "2-Fisheries", "2-SubBay",
                                 "3-Arcadia",    "3-Market",  "4-Recreation", "5-Hephaestus", "5-Ryan",
                                 "6-Resi",       "6-Slums",   "7-Science",    "7-Gauntlet",  "7-BossFight"};

std::string Narrow(const wchar_t* w) {
    std::string s;
    for (; w && *w; ++w) s += static_cast<char>(*w < 128 ? *w : '?');
    return s;
}
std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

// "4-Recreation#Start?quiet" -> "4-Recreation"; "" if it is not a plain map name.
std::string BaseMap(const std::string& in) {
    std::string m = in.substr(0, in.find_first_of("#?"));
    while (!m.empty() && m.back() == ' ') m.pop_back();
    while (!m.empty() && m.front() == ' ') m.erase(m.begin());
    if (m.empty() || m.size() > 64) return std::string();
    for (char c : m)
        if (!(isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')) return std::string();
    if (!_stricmp(m.c_str(), "Entry") || !_stricmp(m.c_str(), "None")) return std::string();
    return m;
}

// ---- language suffix, learned from the game's own file opens ---------------------------------------------
std::mutex g_langMu;
std::string g_lang = "_int";  // guarded by g_langMu
bool g_langSeen = false;
std::set<std::string> g_seenFiles;  // map files the game opened (logged once each, max 60)

using CreateFileW_t = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
CreateFileW_t o_CreateFileW = nullptr;

void NoteGameOpen(const wchar_t* p) {
    const wchar_t* slash = wcsrchr(p, L'\\');
    const wchar_t* fslash = wcsrchr(p, L'/');
    if (fslash > slash) slash = fslash;
    const wchar_t* name = slash ? slash + 1 : p;
    const size_t n = wcslen(name);
    if (n < 5 || _wcsicmp(name + n - 4, L".bsm") != 0) return;
    std::string file = Narrow(name);
    file.resize(file.size() - 4);
    std::lock_guard<std::mutex> l(g_langMu);
    if (g_seenFiles.size() < 60 && g_seenFiles.insert(file).second) Log("prefetch: game opened map file %s.bsm", file.c_str());
    const size_t u = file.rfind('_');
    if (u != std::string::npos && file.size() - u == 4 && isdigit(static_cast<unsigned char>(file[0]))) {
        const std::string suf = file.substr(u);
        if (!g_langSeen || suf != g_lang) Log("prefetch: language map files are '%s'", suf.c_str());
        g_lang = suf;
        g_langSeen = true;
    }
}

HANDLE WINAPI H_CreateFileW(LPCWSTR p, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa, DWORD c, DWORD f, HANDLE t) {
    if (p && (a & GENERIC_READ) && wcsstr(p, L".bsm")) NoteGameOpen(p);
    return o_CreateFileW(p, a, s, sa, c, f, t);
}

// ---- worker ---------------------------------------------------------------------------------------------
struct Job {
    std::string map, why;
};
std::mutex g_qMu;
std::condition_variable g_qCv;
std::deque<Job> g_queue;
std::set<std::string> g_doneThisLevel;  // lower-case map names queued since the last level change
std::string g_busy;                     // file being read now (status)

// Reads one file sequentially at low I/O priority, discarding the data. Returns bytes read.
uint64_t WarmFile(const std::wstring& path, DWORD* ms) {
    const DWORD t0 = GetTickCount();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        *ms = 0;
        return 0;
    }
    FILE_IO_PRIORITY_HINT_INFO hint{};
    hint.PriorityHint = IoPriorityHintLow;
    SetFileInformationByHandle(h, FileIoPriorityHintInfo, &hint, sizeof(hint));
    static std::vector<char> buf(1 << 20);
    uint64_t total = 0;
    DWORD got = 0;
    while (ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr) && got > 0) total += got;
    CloseHandle(h);
    *ms = GetTickCount() - t0;
    return total;
}

void Worker() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        Job j;
        {
            std::unique_lock<std::mutex> l(g_qMu);
            g_qCv.wait(l, [] { return !g_queue.empty(); });
            j = g_queue.front();
            g_queue.pop_front();
            g_busy = j.map;
        }
        std::string lang;
        {
            std::lock_guard<std::mutex> l(g_langMu);
            lang = g_lang;
        }
        const std::wstring base = g_mapsDir + Wide(j.map);
        const std::wstring files[2] = {base + L".bsm", base + Wide(lang) + L".bsm"};
        if (GetFileAttributesW(files[0].c_str()) == INVALID_FILE_ATTRIBUTES) {
            Log("prefetch: %s.bsm not found; skipped (%s)", j.map.c_str(), j.why.c_str());
        } else {
            Log("prefetch: start %s (+%s) (%s)", j.map.c_str(), lang.c_str(), j.why.c_str());
            uint64_t bytes = 0;
            DWORD msAll = 0;
            for (const auto& f : files) {
                DWORD ms = 0;
                bytes += WarmFile(f, &ms);
                msAll += ms;
            }
            Log("prefetch: end %s: %.1f MB in %.1f s", j.map.c_str(), bytes / 1048576.0, msAll / 1000.0);
        }
        std::lock_guard<std::mutex> l(g_qMu);
        g_busy.clear();
    }
}

// ---- next-map discovery (game thread) ---------------------------------------------------------------------
bool CopyFString(uintptr_t addr, wchar_t* buf, int cap) {
    __try {
        const wchar_t* data = *reinterpret_cast<wchar_t* const*>(addr);
        const int num = *reinterpret_cast<const int*>(addr + 4);
        if (!data || num <= 0 || num >= cap) return false;
        for (int i = 0; i < num && data[i]; ++i) buf[i] = data[i];
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::string ReadFStringAt(uintptr_t addr) {
    wchar_t buf[128] = {};
    return CopyFString(addr, buf, 128) ? Narrow(buf) : std::string();
}

// The current level's exits: MapName of every ActionChangeLevel whose path starts with "<map>.".
std::vector<std::string> LevelExits(const std::string& map) {
    std::vector<std::string> out;
    std::set<std::string> seen;
    const std::string prefix = map + ".";
    for (void* a : FindObjectsOfClass("ActionChangeLevel", "", 2000)) {
        if (_strnicmp(ObjectPath(a).c_str(), prefix.c_str(), prefix.size()) != 0) continue;
        const int off = FindPropertyOffset(a, "MapName");
        if (off < 0) continue;
        const std::string dest = BaseMap(ReadFStringAt(reinterpret_cast<uintptr_t>(a) + off));
        if (dest.empty() || !_stricmp(dest.c_str(), map.c_str())) continue;
        std::string key = dest;
        for (auto& c : key) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (seen.insert(key).second) out.push_back(dest);
    }
    return out;
}

std::string CampaignNext(const std::string& map) {
    const size_t n = sizeof(kCampaign) / sizeof(kCampaign[0]);
    for (size_t i = 0; i + 1 < n; ++i)
        if (!_stricmp(kCampaign[i], map.c_str())) return kCampaign[i + 1];
    return std::string();
}

struct {
    std::string map;
    DWORD arrived = 0;
    bool scanned = false;
    std::string hostMapQueued;
} g_lv;

void PrefetchFrame(float) {
    PERF_SCOPE("prefetch");
    if (!g_enabled) return;
    const std::string map = CurrentMapName();
    const DWORD now = GetTickCount();
    if (map != g_lv.map) {
        g_lv.map = map;
        g_lv.arrived = now;
        g_lv.scanned = false;
        g_lv.hostMapQueued.clear();
        std::lock_guard<std::mutex> l(g_qMu);
        g_doneThisLevel.clear();  // once per map per level change
        std::string k = map;
        for (auto& c : k) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        g_doneThisLevel.insert(k);  // the level we are in is loaded already
    }
    const bool inLevel = !BaseMap(map).empty();
    // 1 + 3: the level's exits, 5 s after arrival (scripts are spawned by then).
    if (inLevel && !g_lv.scanned && now - g_lv.arrived > 5000 && ReadLocalPlayer().pawn) {
        g_lv.scanned = true;
        const auto exits = LevelExits(map);
        std::string list;
        for (const auto& e : exits) list += (list.empty() ? "" : ", ") + e;
        Log("prefetch: %s exits: %s", map.c_str(), list.empty() ? "(none found)" : list.c_str());
        const std::string next = CampaignNext(map);
        // Campaign-next first when it is an exit (the usual way on), then the other exits.
        for (const auto& e : exits)
            if (!_stricmp(e.c_str(), next.c_str())) PrefetchMap(e, "level exit, campaign order");
        for (const auto& e : exits) PrefetchMap(e, "level exit");
        if (exits.empty() && !next.empty()) PrefetchMap(next, "campaign order (no exit found)");
    }
    // 2: a client follows the host; the host being on another map means we load it next.
    if (GetNetStatus().mode == "join") {
        for (const auto& r : RemotePlayers()) {
            if (r.id != 0) continue;
            const std::string hm = BaseMap(r.map);
            if (!hm.empty() && _stricmp(hm.c_str(), map.c_str()) != 0 && hm != g_lv.hostMapQueued) {
                g_lv.hostMapQueued = hm;
                PrefetchMap(hm, "host is there");
            }
        }
    }
}
}  // namespace

void PrefetchMap(const std::string& in, const char* why) {
    if (!g_enabled || g_mapsDir.empty()) return;
    const std::string map = BaseMap(in);
    if (map.empty()) return;
    std::string key = map;
    for (auto& c : key) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    {
        std::lock_guard<std::mutex> l(g_qMu);
        if (!g_doneThisLevel.insert(key).second) return;
        g_queue.push_back({map, why ? why : ""});
    }
    g_qCv.notify_one();
}

void StartPrefetch() {
    g_enabled = GetPrivateProfileIntW(L"Coop", L"PrefetchNextLevel", 1, ConfigPath().c_str()) != 0;
    if (!g_enabled) {
        Log("prefetch: off ([Coop] PrefetchNextLevel=0)");
        return;
    }
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring root(exe);  // <game>\Build\Final\BioshockHD.exe -> <game>
    for (int i = 0; i < 3; ++i) {
        const size_t sl = root.find_last_of(L"\\/");
        if (sl != std::wstring::npos) root.resize(sl);
    }
    g_mapsDir = root + L"\\ContentBaked\\pc\\Maps\\";
    o_CreateFileW = reinterpret_cast<CreateFileW_t>(
        HookIat(GetModuleHandleW(nullptr), "KERNEL32.dll", "CreateFileW", reinterpret_cast<void*>(&H_CreateFileW)));
    if (!o_CreateFileW) o_CreateFileW = &CreateFileW;  // never null; just no language detection
    std::thread(Worker).detach();
    AddFrameCallback(&PrefetchFrame);
    Log("prefetch: on (maps in %s; !prefetch status|<map>)", Narrow(g_mapsDir.c_str()).c_str());
}

bool PrefetchCommand(const char* line) {
    if (strncmp(line, "prefetch", 8) != 0 || (line[8] != 0 && line[8] != ' ')) return false;
    const char* a = line + 8;
    while (*a == ' ') ++a;
    if (!*a || !strcmp(a, "status")) {
        std::lock_guard<std::mutex> l(g_qMu);
        std::string done;
        for (const auto& d : g_doneThisLevel) done += (done.empty() ? "" : ", ") + d;
        std::string lang;
        {
            std::lock_guard<std::mutex> l2(g_langMu);
            lang = g_lang + (g_langSeen ? "" : " (default)");
        }
        Log("prefetch: %s; reading '%s', %u queued; this level: %s; language %s", g_enabled ? "on" : "off",
            g_busy.c_str(), static_cast<unsigned>(g_queue.size()), done.c_str(), lang.c_str());
        return true;
    }
    if (!g_enabled) {
        Log("prefetch: off ([Coop] PrefetchNextLevel=0)");
        return true;
    }
    std::string key = BaseMap(a);
    for (auto& c : key) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    {
        std::lock_guard<std::mutex> l(g_qMu);
        g_doneThisLevel.erase(key);  // the command always reads it again
    }
    PrefetchMap(a, "command");
    return true;
}
}  // namespace coop
