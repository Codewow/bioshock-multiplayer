// M7, the co-op session (re/m7_session.md):
//
// 1. Save transfer. Only the host runs the game for real. A joining client gets the host's state as
//    an ordinary save named BSCoopSync:
//      - The host runs "SAVEGAMESCRIPTED BSCoopSync". A scripted save keeps its name; a plain
//        SAVEGAME would be renamed to a timestamp.
//      - The host reads the .bsb back, hashes it (FNV-1a 64) and sends it in reliable chunks of
//        1000 bytes or less (messages 65/66).
//      - The client checks size and hash, writes the file and runs "LOADGAME BSCoopSync".
//    The real save folders are never written: every path whose component is BSCoopSync
//    (SaveGames\BSCoopSync.bsb, plus the unpacked SaveGames\BSCoopSync\*.bsg the engine writes
//    beside it) is rewritten to %LOCALAPPDATA%\BioShockCoop\sync\<pid>. This is done by IAT hooks on
//    the exe's own file APIs (CreateFileW, GetFileAttributes[Ex]W, FindFirstFileW, DeleteFileW,
//    CreateDirectoryW, MoveFileW, CopyFileW).
// 2. Travel. When the host's level changes (bathysphere, level exit, host load), every client gets
//    a fresh sync once the host has arrived. On a client, LevelInfo.ServerTravel is blocked through
//    the script hook and sent to the host as a travel request; by default the host travels and
//    everyone follows. As a fallback, a non-empty LevelInfo.NextURL on a client is cleared each
//    frame before the engine tick acts on it.
//    TravelSync=snapshot (default since 2026-12-23, user-approved "save-free level transitions"): no sync save on a
//    host travel. The host's ServerTravel is sent to every client (message 73) and each client runs the same
//    ServerTravel itself. Once it is on the new level it asks for the host's player state (74). The host
//    answers when it is there too: its LoadoutSerialize text in chunks (75). The client applies it (weapons,
//    ammo, plasmids + slots, tonics, money, ADAM, health and EVE with maxima) and runs the story replays it held
//    for that level. The save path stays for a join, a recovery, a host load and TravelSync=save.
// 3. Respawn. Each copy runs the vanilla Vita-Chamber death for its own player.
//      - On a client, before ShockPlayer.PrepareToDie picks a station, the nearest station is
//        switched on if none is usable, so the "no station" branch (death screen or open entry)
//        isn't taken.
//      - If a client is still dead after 20 s, or ends up in Entry, it asks the host for a fresh
//        sync.
// 4. Client saves. UGameEngine::SaveGame (0x4E1B70) returns 0 on joining copies. Manual, quick,
//    scripted, autosave and travel saves all go through it.
//      - UGameEngine::LoadGame (0x4E2EE0) is refused on a connected client unless it loads
//        BSCoopSync.
//      - Both hooks check the function prologue bytes first.
// 5. Several clients. Each join request is answered to that player only. Travel and host reloads
//    go to everyone. Requests that arrive while a save is being sent reuse that save.
#include "puppets.h"
#include "gamesync.h"
#include "grenades.h"
#include "pvpmodes.h"
#include "arena.h"
#include "story.h"
#include "sisters.h"
#include "overlay.h"
#include <imgui.h>

#include <windows.h>
#include <MinHook.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "config.h"
#include "wire_policy.h"
#include "engine.h"
#include "iat_hook.h"
#include "loadout.h"
#include "guestkit.h"
#include "worldsync.h"
#include "log.h"
#include "perf.h"
#include "scaling.h"
#include "net.h"
#include "scripthook.h"
#include "frontend.h"

namespace coop {
namespace {
// ---- Constants ------------------------------------------------------------------------------------
constexpr wchar_t kSaveName[] = L"BSCoopSync";
constexpr size_t kSaveNameLen = 10;
constexpr uintptr_t kRvaGEngine = 0x1885DE4;
constexpr uintptr_t kRvaSaveGame = 0x4E1B70;  // UGameEngine::SaveGame(Name, bScripted, bQuick) ret 0xC
constexpr uintptr_t kRvaLoadGame = 0x4E2EE0;  // UGameEngine::LoadGame(Name) ret 4
constexpr uintptr_t kEngGLevel = 0x118;
constexpr uintptr_t kLevelActors = 0x44;      // ULevel::Actors.Data; [0] = LevelInfo
constexpr uintptr_t kActLevel = 0xF8;         // AActor::Level
constexpr uintptr_t kStationBitsOff = 0x4E4;  // bIsActivated|bIsAvailable dword (GetClosestStation)

enum : uint8_t {
    kMsgSyncRequest = 64,    // client -> host: {reason}
    kMsgSaveBegin = 65,      // host -> client(s): SaveBeginMsg
    kMsgSaveChunk = 66,      // host -> client(s): SaveChunkHdr + data
    kMsgSaveAck = 67,        // client -> host: SaveAckMsg
    kMsgTravelRequest = 68,  // client -> host: TravelRequestMsg
    kMsgHostClock = 69,      // host -> all, twice a second: HostClockMsg
    kMsgClientLoaded = 70,   // client -> host: ClientLoadedMsg (load barrier)
    kMsgNewGameIntro = 71,   // host -> all: NewGameIntroMsg (shared New Game intro)
    kMsgIntroDone = 72,      // client -> host: ClientLoadedMsg layout (its intro is over: it has control)
    kMsgTravelNow = 73,      // host -> all: TravelNowMsg (TravelSync=snapshot: run this ServerTravel yourself)
    kMsgSnapRequest = 74,    // client -> host: ClientLoadedMsg layout (on this map now: send the player state)
    kMsgSnapChunk = 75,      // host -> client: SnapChunkHdr + text
};
enum : uint8_t { kReasonJoin = 1, kReasonTravel = 2, kReasonManual = 3, kReasonRecover = 4, kReasonRespawn = 5 };

#pragma pack(push, 1)
struct HostClockMsg {
    char map[32] = {};
    float timeSeconds = 0.f;  // host LevelInfo.TimeSeconds
    uint8_t holding = 0;      // 1: host is frozen waiting for players to load (load barrier)
};
struct ClientLoadedMsg {
    char map[32] = {};
};
struct NewGameIntroMsg {
    char map[32] = {};
    int32_t difficulty = -1;  // PCOptions.DifficultyValue of the host, -1 unknown
};
struct TravelNowMsg {
    char url[200] = {};
    uint32_t storySeq = 0;
};
struct SnapChunkHdr {
    uint32_t xfer = 0;
    uint16_t idx = 0, count = 0;
    uint32_t storySeq = 0;
    char map[64] = {};
};
struct SyncRequestMsg {
    uint8_t reason = 0;
};
struct SaveBeginMsg {
    uint32_t xfer = 0;
    uint32_t size = 0;
    uint32_t chunks = 0;
    uint64_t hash = 0;
    uint8_t reason = 0;
    char map[64] = {};
    uint32_t storySeq = 0;  // the host's last story exec # when the save was taken (later ones are replayed after the load)
};
struct SaveChunkHdr {
    uint32_t xfer = 0;
    uint32_t index = 0;
};
struct SaveAckMsg {
    uint32_t xfer = 0;
    uint8_t ok = 0;
};
struct TravelRequestMsg {
    char url[256] = {};
};
#pragma pack(pop)

float g_catchUpRate = 4.f;  // [Coop] CatchUpRate: time dilation while catching up; 1 = off

struct {
    float hostTime = 0.f;
    uint64_t hostTimeAtMs = 0;
    std::string hostMap;
    bool active = false;
    uint64_t startedMs = 0;
    uint64_t lastLogMs = 0;
    bool hostHolding = false;
} g_clock;

// Load barrier: after a level change the host freezes its game once the level save is out, until
// every connected client reports it loaded (or 90 s pass). Clients that finish early freeze too.
struct {
    bool armed = false;     // level sync queued: freeze once the save is sent
    bool active = false;    // host frozen
    uint64_t startedMs = 0;
    std::set<uint8_t> loaded;
    std::string map;
} g_bar;
bool g_selfFrozen = false;  // either side: our game is frozen by the barrier
float g_savedDilation = 1.f;
constexpr size_t kChunkData = 1000 - sizeof(SaveChunkHdr);
constexpr int kChunksPerFrame = 48;              // ~47 KB per frame
constexpr uint32_t kMaxSaveBytes = 64u << 20;    // sanity limit (late saves reach ~14 MB)
constexpr uint64_t kSaveTimeoutMs = 60000;
constexpr uint64_t kHostArriveDelayMs = 4000;    // after a level change, before saving for clients
constexpr uint64_t kClientRequestGapMs = 8000;
constexpr uint64_t kDeadResyncMs = 45000;

const char* ReasonName(uint8_t r) {
    switch (r) {
        case kReasonJoin: return "join";
        case kReasonTravel: return "travel";
        case kReasonManual: return "manual";
        case kReasonRecover: return "recover";
        case kReasonRespawn: return "respawn";
    }
    return "?";
}

uint64_t NowMs() { return GetTickCount64(); }
bool NetOn() { return Cfg().netMode != NetMode::Off; }
bool IsJoin() { return Cfg().netMode == NetMode::Join; }

uint64_t Fnv1a64(const uint8_t* p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

std::string Narrow(const std::wstring& w) {
    std::string s(w.size() * 3 + 1, '\0');
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), static_cast<int>(s.size()), nullptr, nullptr);
    s.resize(n > 0 ? n - 1 : 0);
    return s;
}
std::wstring Widen(const char* s) {
    wchar_t buf[512];
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, buf, 512);
    return n > 0 ? std::wstring(buf) : std::wstring();
}

// ---- Safe engine reads (no C++ objects in these frames: they use SEH) -----------------------------
template <typename T>
bool Rd(uintptr_t a, T& out) {
    if (!a) return false;
    __try {
        out = *reinterpret_cast<const T*>(a);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
// Copies a wide string from engine memory (up to cap-1 chars). False on a bad pointer.
bool CopyWide(const wchar_t* src, wchar_t* dst, size_t cap) {
    dst[0] = 0;
    if (!src) return false;
    __try {
        size_t i = 0;
        for (; i + 1 < cap && src[i]; ++i) dst[i] = src[i];
        dst[i] = 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        dst[0] = 0;
        return false;
    }
}
uintptr_t GEngine() {
    uintptr_t e = 0;
    Rd(ExeBase() + kRvaGEngine, e);
    return e;
}
uintptr_t GLevel() {
    uintptr_t e = GEngine(), l = 0;
    if (e) Rd(e + kEngGLevel, l);
    return l;
}
uintptr_t LevelInfoOf(uintptr_t level) {
    uintptr_t data = 0, li = 0;
    if (level && Rd(level + kLevelActors, data) && data) Rd(data, li);
    return li;
}
float PawnHealth(void* pawn) {
    static int off = -2;
    if (off == -2) off = FindPropertyOffset(pawn, "Health");
    float h = 1.f;
    if (pawn && off > 0) Rd(reinterpret_cast<uintptr_t>(pawn) + off, h);
    return h;
}

// LevelInfo.NextURL (FString {Data, Num, Max}; +0x81C in this build, resolved by reflection).
struct FStringRaw {
    wchar_t* data;
    int32_t num;
    int32_t max;
};
std::wstring ReadNextUrl(uintptr_t li, wchar_t** dataOut) {
    *dataOut = nullptr;
    if (!li) return L"";
    static int off = -2;
    if (off == -2) {
        off = FindPropertyOffset(reinterpret_cast<void*>(li), "NextURL");
        Log("travel: LevelInfo.NextURL at +%#x (Tick reads +0x81C)", off);
    }
    if (off <= 0) return L"";
    FStringRaw s{};
    if (!Rd(li + off, s) || !s.data || s.num <= 1) return L"";
    wchar_t buf[512];
    if (!CopyWide(s.data, buf, 512) || !buf[0]) return L"";
    *dataOut = s.data;
    return buf;
}
bool ClearFirstChar(wchar_t* p) {
    __try {
        *p = 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ---- Save file redirect (IAT hooks on the exe) ----------------------------------------------------
std::wstring g_syncRoot;  // %LOCALAPPDATA%\BioShockCoop\sync
std::wstring g_syncDir;   // g_syncRoot\<pid>

// Index of the path separator before a BSCoopSync component (followed by '.', a separator or the
// end), or -1. Paths already inside g_syncDir are left alone.
int FindSyncComponent(const wchar_t* in) {
    __try {
        const size_t n = wcslen(in);
        if (n < kSaveNameLen + 1 || n > 1024) return -1;
        if (_wcsnicmp(in, g_syncDir.c_str(), g_syncDir.size()) == 0) return -1;
        for (size_t i = 0; i + kSaveNameLen < n; ++i) {
            if (in[i] != L'\\' && in[i] != L'/') continue;
            if (_wcsnicmp(in + i + 1, kSaveName, kSaveNameLen) != 0) continue;
            const wchar_t c = in[i + 1 + kSaveNameLen];
            if (c == 0 || c == L'.' || c == L'\\' || c == L'/') return static_cast<int>(i);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return -1;
}
// If `in` names something in the BSCoopSync slot, gives the same tail under g_syncDir.
bool RewritePath(const wchar_t* in, std::wstring& out) {
    if (!in || g_syncDir.empty()) return false;
    const int i = FindSyncComponent(in);
    if (i < 0) return false;
    if (!SafeSlotTail(in + i + 1)) {
        // Names inside a save decide this path: one that would leave the sync folder opens nothing.
        static int said = 0;
        if (said++ < 5) Log("sync: refused a save-slot path that leaves the sync folder");
        out = g_syncDir + L"\\<refused>";
        return true;
    }
    out = g_syncDir;
    out += L'\\';
    for (const wchar_t* p = in + i + 1; *p; ++p) out += (*p == L'/') ? L'\\' : *p;
    return true;
}
void LogRedirect(const char* api, const wchar_t* from, const std::wstring& to) {
    static int n = 0;
    if (n++ < 60) Log("sync: %s %s -> %s", api, Narrow(from).c_str(), Narrow(to).c_str());
}

using CreateFileW_t = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using GetFileAttributesW_t = DWORD(WINAPI*)(LPCWSTR);
using GetFileAttributesExW_t = BOOL(WINAPI*)(LPCWSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
using FindFirstFileW_t = HANDLE(WINAPI*)(LPCWSTR, LPWIN32_FIND_DATAW);
using DeleteFileW_t = BOOL(WINAPI*)(LPCWSTR);
using CreateDirectoryW_t = BOOL(WINAPI*)(LPCWSTR, LPSECURITY_ATTRIBUTES);
using MoveFileW_t = BOOL(WINAPI*)(LPCWSTR, LPCWSTR);
using CopyFileW_t = BOOL(WINAPI*)(LPCWSTR, LPCWSTR, BOOL);
CreateFileW_t o_CreateFileW;
GetFileAttributesW_t o_GetFileAttributesW;
GetFileAttributesExW_t o_GetFileAttributesExW;
FindFirstFileW_t o_FindFirstFileW;
DeleteFileW_t o_DeleteFileW;
CreateDirectoryW_t o_CreateDirectoryW;
MoveFileW_t o_MoveFileW;
CopyFileW_t o_CopyFileW;

// Shift 44: the save file a host LoadGame reads (its .bsb), so the clients can be sent that file instead of a fresh
// scripted save (a ~3.2 s freeze of the host on every load with guests connected).
bool g_capLoad = false;
std::wstring g_capPath;
struct HostLoaded {
    std::wstring path;
    uint64_t ms = 0;     // when the LoadGame returned (0: none usable)
    uint32_t seq = 0;    // story exec # then: every exec after it is replayed on the clients
} g_hostLoaded;
bool EndsWithI(const wchar_t* p, const wchar_t* tail) {
    __try {
        const size_t n = wcslen(p), m = wcslen(tail);
        return n >= m && _wcsicmp(p + n - m, tail) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

HANDLE WINAPI H_CreateFileW(LPCWSTR p, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa, DWORD c, DWORD f, HANDLE t) {
    if (g_capLoad && p && g_capPath.empty() && (a & GENERIC_READ) && !(a & GENERIC_WRITE) && EndsWithI(p, L".bsb"))
        g_capPath = p;
    std::wstring r;
    if (RewritePath(p, r)) {
        LogRedirect("CreateFileW", p, r);
        return o_CreateFileW(r.c_str(), a, s, sa, c, f, t);
    }
    return o_CreateFileW(p, a, s, sa, c, f, t);
}
DWORD WINAPI H_GetFileAttributesW(LPCWSTR p) {
    std::wstring r;
    return RewritePath(p, r) ? o_GetFileAttributesW(r.c_str()) : o_GetFileAttributesW(p);
}
BOOL WINAPI H_GetFileAttributesExW(LPCWSTR p, GET_FILEEX_INFO_LEVELS l, LPVOID i) {
    std::wstring r;
    return RewritePath(p, r) ? o_GetFileAttributesExW(r.c_str(), l, i) : o_GetFileAttributesExW(p, l, i);
}
HANDLE WINAPI H_FindFirstFileW(LPCWSTR p, LPWIN32_FIND_DATAW d) {
    std::wstring r;
    if (RewritePath(p, r)) {
        LogRedirect("FindFirstFileW", p, r);
        return o_FindFirstFileW(r.c_str(), d);
    }
    return o_FindFirstFileW(p, d);
}
BOOL WINAPI H_DeleteFileW(LPCWSTR p) {
    std::wstring r;
    if (RewritePath(p, r)) {
        LogRedirect("DeleteFileW", p, r);
        return o_DeleteFileW(r.c_str());
    }
    return o_DeleteFileW(p);
}
BOOL WINAPI H_CreateDirectoryW(LPCWSTR p, LPSECURITY_ATTRIBUTES sa) {
    std::wstring r;
    if (RewritePath(p, r)) {
        LogRedirect("CreateDirectoryW", p, r);
        return o_CreateDirectoryW(r.c_str(), sa);
    }
    return o_CreateDirectoryW(p, sa);
}
BOOL WINAPI H_MoveFileW(LPCWSTR a, LPCWSTR b) {
    std::wstring ra, rb;
    const bool x = RewritePath(a, ra), y = RewritePath(b, rb);
    if (x || y) LogRedirect("MoveFileW", y ? b : a, y ? rb : ra);
    return o_MoveFileW(x ? ra.c_str() : a, y ? rb.c_str() : b);
}
BOOL WINAPI H_CopyFileW(LPCWSTR a, LPCWSTR b, BOOL f) {
    std::wstring ra, rb;
    const bool x = RewritePath(a, ra), y = RewritePath(b, rb);
    if (x || y) LogRedirect("CopyFileW", y ? b : a, y ? rb : ra);
    return o_CopyFileW(x ? ra.c_str() : a, y ? rb.c_str() : b, f);
}

// The original is filled in from kernel32 first, so the hook never calls a null pointer. It is then
// replaced by the IAT's previous value, if the hook was installed.
template <typename T>
void HookFileApi(const char* name, void* repl, T& orig) {
    orig = reinterpret_cast<T>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), name));
    if (!orig) return;
    void* prev = HookIat(GetModuleHandleW(nullptr), "KERNEL32.dll", name, repl);
    if (prev) orig = reinterpret_cast<T>(prev);
}

void InstallFileRedirect() {
    wchar_t local[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    if (!n || n >= MAX_PATH) {
        Log("sync: LOCALAPPDATA not set; save sync disabled");
        return;
    }
    const std::wstring root = std::wstring(local) + L"\\BioShockCoop\\sync";
    const std::wstring dir = root + L"\\" + std::to_wstring(GetCurrentProcessId());
    HookFileApi("CreateFileW", reinterpret_cast<void*>(&H_CreateFileW), o_CreateFileW);
    HookFileApi("GetFileAttributesW", reinterpret_cast<void*>(&H_GetFileAttributesW), o_GetFileAttributesW);
    HookFileApi("GetFileAttributesExW", reinterpret_cast<void*>(&H_GetFileAttributesExW), o_GetFileAttributesExW);
    HookFileApi("FindFirstFileW", reinterpret_cast<void*>(&H_FindFirstFileW), o_FindFirstFileW);
    HookFileApi("DeleteFileW", reinterpret_cast<void*>(&H_DeleteFileW), o_DeleteFileW);
    HookFileApi("CreateDirectoryW", reinterpret_cast<void*>(&H_CreateDirectoryW), o_CreateDirectoryW);
    HookFileApi("MoveFileW", reinterpret_cast<void*>(&H_MoveFileW), o_MoveFileW);
    HookFileApi("CopyFileW", reinterpret_cast<void*>(&H_CopyFileW), o_CopyFileW);
    g_syncRoot = root;
    g_syncDir = dir;
    Log("sync: save sync folder %s (slot name %s)", Narrow(dir).c_str(), Narrow(kSaveName).c_str());
}

void MakeDirs(const std::wstring& path) {
    for (size_t i = 3; i <= path.size(); ++i)
        if (i == path.size() || path[i] == L'\\') CreateDirectoryW(path.substr(0, i).c_str(), nullptr);
}

// Deletes the files in dir (and one level of subfolders), then the folders. Only under g_syncRoot.
void DeleteTree(const std::wstring& dir, int depth = 0) {
    if (g_syncRoot.empty() || _wcsnicmp(dir.c_str(), g_syncRoot.c_str(), g_syncRoot.size()) != 0) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            const std::wstring p = dir + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (depth < 2) DeleteTree(p, depth + 1);
            } else {
                DeleteFileW(p.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

// Removes sync folders of copies that are no longer running.
void CleanupOldSyncDirs() {
    if (g_syncRoot.empty()) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_syncRoot + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        const DWORD pid = static_cast<DWORD>(wcstoul(fd.cFileName, nullptr, 10));
        if (!pid || pid == GetCurrentProcessId()) continue;
        HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
        if (p) {
            const bool running = WaitForSingleObject(p, 0) == WAIT_TIMEOUT;
            CloseHandle(p);
            if (running) continue;
        }
        DeleteTree(g_syncRoot + L"\\" + fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

std::wstring SyncFile() { return g_syncDir + L"\\" + kSaveName + L".bsb"; }

// ---- Native hooks (joining copies): no saving, no foreign loads ------------------------------------
using SaveGame_t = int(__thiscall*)(void* self, const wchar_t* name, int scripted, int quick);
using LoadGame_t = int(__thiscall*)(void* self, const wchar_t* name);
SaveGame_t g_origSaveGame = nullptr;
LoadGame_t g_origLoadGame = nullptr;
int g_blockedSaves = 0;

bool IsSyncName(const wchar_t* name) {
    wchar_t buf[64];
    return CopyWide(name, buf, 64) && _wcsicmp(buf, kSaveName) == 0;
}

int __fastcall HookSaveGame(void* self, void* /*edx*/, const wchar_t* name, int scripted, int quick) {
    if (IsJoin()) {
        wchar_t buf[64];
        CopyWide(name, buf, 64);
        ++g_blockedSaves;
        Log("sync: blocked client save '%s' (scripted=%d quick=%d); only the host saves", Narrow(buf).c_str(), scripted,
            quick);
        return 0;
    }
    // Remote-player bodies are ordinary Splicers to the saver: a save would bring them back as
    // AI-less Splicers standing where they were (seen by joiners loading the sync save).
    DespawnPuppetsForSave();
    // A PvP-mode loadout must not end up in a save: the real inventory goes back for the save
    // (loadout.cpp; no-op unless a loadout is granted).
    LoadoutBeforeSave(IsSyncName(name));
    ScalingBeforeSave();
    const double t0 = PerfNowMs();
    const int r = g_origSaveGame(self, name, scripted, quick);
    perf::NoteSave(PerfNowMs() - t0);
    LoadoutAfterSave();
    return r;
}

int __fastcall HookLoadGame(void* self, void* /*edx*/, const wchar_t* name) {
    if (IsJoin() && IsNetActive() && !IsSyncName(name)) {
        wchar_t buf[64];
        CopyWide(name, buf, 64);
        Log("sync: blocked client load of '%s' while connected (the host's game is loaded instead)",
            Narrow(buf).c_str());
        return 0;
    }
    BeginLevelChange("LoadGame");
    const double t0 = PerfNowMs();
    const bool host = !IsJoin() && !IsSyncName(name);
    g_capPath.clear();
    g_capLoad = host;
    const int r = g_origLoadGame(self, name);
    g_capLoad = false;
    g_hostLoaded.ms = 0;
    if (host && r && !g_capPath.empty()) {
        g_hostLoaded.path = g_capPath;
        g_hostLoaded.ms = NowMs();
        g_hostLoaded.seq = StoryExecSeq();
    }
    perf::NoteLoad(PerfNowMs() - t0);
    if (!r) EndLevelChange("LoadGame returned 0");
    return r;
}

// Prologue shared by both functions: push ebp; mov ebp,esp; push -1; push imm32; mov eax,fs:[0]
bool PrologueOk(const uint8_t* p) {
    static const uint8_t a[] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF, 0x68};
    static const uint8_t b[] = {0x64, 0xA1, 0x00, 0x00, 0x00, 0x00, 0x50};
    __try {
        return memcmp(p, a, sizeof(a)) == 0 && memcmp(p + 10, b, sizeof(b)) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template <typename T>
bool InlineHook(uintptr_t rva, void* detour, T& orig, const char* label) {
    void* target = reinterpret_cast<void*>(ExeBase() + rva);
    if (!PrologueOk(static_cast<const uint8_t*>(target))) {
        Log("sync: NOT hooking %s at %p: prologue bytes differ (build mismatch?)", label, target);
        return false;
    }
    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) return false;
    if (MH_CreateHook(target, detour, reinterpret_cast<void**>(&orig)) != MH_OK || MH_EnableHook(target) != MH_OK) {
        orig = nullptr;
        Log("sync: could not hook %s", label);
        return false;
    }
    Log("sync: hooked %s at %p", label, target);
    return true;
}

void InstallClientHooks() {
    static bool done = false;
    if (done) return;
    done = true;
    InlineHook(kRvaSaveGame, reinterpret_cast<void*>(&HookSaveGame), g_origSaveGame, "UGameEngine::SaveGame");
    InlineHook(kRvaLoadGame, reinterpret_cast<void*>(&HookLoadGame), g_origLoadGame, "UGameEngine::LoadGame");
    if (!g_origSaveGame) Log("sync: WARNING: client saves are NOT blocked");
}

// ---- Host: save, read back and send -----------------------------------------------------------------
enum class HostState { Idle, Saving, Sending };
struct Dest {
    uint8_t to;
    uint32_t next;
};
struct HostSync {
    HostState state = HostState::Idle;
    uint32_t storySeq = 0;
    std::set<uint8_t> pending;  // player ids, or kToAll
    uint8_t pendingReason = 0;
    std::set<uint8_t> targets;  // being served by the current save
    uint8_t reason = 0;
    uint64_t startedMs = 0, lastPollMs = 0;
    int64_t lastSize = -1;
    int stablePolls = 0;
    std::vector<uint8_t> data;
    uint64_t hash = 0;
    uint32_t xfer = 0;
    uint32_t chunks = 0;
    std::vector<Dest> sends;
    std::string map;
    // level change tracking
    uintptr_t lastLevel = 0;
    uint64_t levelChangedMs = 0;
    bool levelSyncDue = false;
    bool followClientTravel = true;
    // TravelSync=snapshot
    uint64_t snapTravelMs = 0;  // host ServerTravel sent to the clients (its level change skips the sync save)
    struct SnapWait {
        uint8_t from;
        std::string map;
        uint64_t since;
    };
    std::vector<SnapWait> snapWaiting;
    uint32_t snapXfer = 0;
} g_host;

bool HostReady(std::string* why) {
    LocalPlayer p = ReadLocalPlayer();
    const std::string map = CurrentMapName();
    const char* w = nullptr;
    if (!p.pawn) w = "no pawn";
    else if (map.empty() || _stricmp(map.c_str(), "Entry") == 0) w = "in the main menu";
    else if (PawnHealth(p.pawn) <= 0.f) w = "dead";
    else if (NowMs() - g_host.levelChangedMs < 2000) w = "level just changed";
    else {
        wchar_t* d = nullptr;
        if (!ReadNextUrl(LevelInfoOf(GLevel()), &d).empty()) w = "travelling";
    }
    if (why) *why = w ? w : "";
    return w == nullptr;
}

void QueueSync(uint8_t to, uint8_t reason) {
    if (g_host.state == HostState::Sending && NowMs() - g_host.startedMs < 30000) {
        // Reuse the save that is going out now.
        for (auto& d : g_host.sends)
            if (d.to == to || d.to == kToAll) return;
        SaveBeginMsg b;
        b.xfer = g_host.xfer;
        b.size = static_cast<uint32_t>(g_host.data.size());
        b.chunks = g_host.chunks;
        b.hash = g_host.hash;
        b.reason = reason;
        strncpy_s(b.map, g_host.map.c_str(), _TRUNCATE);
        b.storySeq = g_host.storySeq;
        SendMsg(kMsgSaveBegin, &b, sizeof(b), to);
        g_host.sends.push_back({to, 0});
        Log("sync: player %u added to transfer %u (%s)", to, g_host.xfer, ReasonName(reason));
        return;
    }
    if (g_host.state == HostState::Saving) {
        g_host.targets.insert(to);
        return;
    }
    g_host.pending.insert(to);
    if (!g_host.pendingReason || reason == kReasonTravel) g_host.pendingReason = reason;
}

bool ReadWholeFile(const std::wstring& path, std::vector<uint8_t>& out);
void BeginHostSends(std::vector<uint8_t>& data, uint64_t now, const char* what);
constexpr uint64_t kReuseLoadMs = 20000;  // a host load this recent: its file is sent as the sync save
void StartHostSave() {
    g_host.targets = g_host.pending;
    if (g_host.targets.count(kToAll)) g_host.targets = {kToAll};
    g_host.reason = g_host.pendingReason;
    g_host.pending.clear();
    g_host.pendingReason = 0;
    MakeDirs(g_syncDir);
    DeleteFileW(SyncFile().c_str());
    DeleteTree(g_syncDir + L"\\" + kSaveName);
    g_host.startedMs = g_host.lastPollMs = NowMs();
    g_host.lastSize = -1;
    g_host.stablePolls = 0;
    g_host.map = CurrentMapName();
    // Shift 44: right after a host LoadGame the clients get the file it loaded (same state, plus the story execs since,
    // replayed as after any sync save): no scripted save, no ~3 s freeze. Joins, recoveries and later syncs still save.
    if (g_host.reason == kReasonTravel && g_hostLoaded.ms && NowMs() - g_hostLoaded.ms < kReuseLoadMs && Cfg().reuseLoadSave) {
        std::vector<uint8_t> data;
        const bool ok = ReadWholeFile(g_hostLoaded.path, data) && data.size() >= 4 && memcmp(data.data(), "RGMH", 4) == 0;
        Log("sync: host loaded '%s' %.1f s ago: %s", Narrow(g_hostLoaded.path.c_str()).c_str(), (NowMs() - g_hostLoaded.ms) / 1000.0,
            ok ? "sending that file (no sync save)" : "cannot read it: saving instead");
        if (ok) {
            g_hostLoaded.ms = 0;
            g_host.storySeq = g_hostLoaded.seq;
            BeginHostSends(data, NowMs(), "loaded save");
            return;
        }
    }
    g_hostLoaded.ms = 0;
    Log("sync: saving host game on '%s' for %s (%s)", g_host.map.c_str(),
        g_host.targets.count(kToAll) ? "all players" : "requesting players", ReasonName(g_host.reason));
    // The sync save goes to joiners: keep remote-player bodies out of it (they would load as
    // AI-less, damage-immune Splicers). The scripted save may complete on a later tick.
    DespawnPuppetsForSave(8000);
    std::wstring cmd = std::wstring(L"SAVEGAMESCRIPTED ") + kSaveName;
    g_host.storySeq = StoryExecSeq();
    ExecConsole(cmd.c_str());
    g_host.state = HostState::Saving;
}

bool ReadWholeFile(const std::wstring& path, std::vector<uint8_t>& out) {
    // Exclusive open: fails while the game still has the file open for writing.
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    bool ok = GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart <= kMaxSaveBytes;
    if (ok) {
        out.resize(static_cast<size_t>(sz.QuadPart));
        DWORD got = 0;
        ok = ReadFile(f, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) && got == out.size();
    }
    CloseHandle(f);
    return ok;
}

void PollHostSave() {
    const uint64_t now = NowMs();
    if (now - g_host.startedMs > kSaveTimeoutMs) {
        Log("sync: host save did not appear at %s within %llu s; giving up (is SAVEGAMESCRIPTED blocked?)",
            Narrow(SyncFile()).c_str(), kSaveTimeoutMs / 1000);
        g_host.state = HostState::Idle;
        return;
    }
    if (now - g_host.lastPollMs < 500) return;
    g_host.lastPollMs = now;
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(SyncFile().c_str(), GetFileExInfoStandard, &fa)) return;
    const int64_t size = (static_cast<int64_t>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
    if (size <= 0 || size != g_host.lastSize) {
        g_host.lastSize = size;
        g_host.stablePolls = 0;
        return;
    }
    if (++g_host.stablePolls < 3) return;  // unchanged for 1.5 s
    std::vector<uint8_t> data;
    if (!ReadWholeFile(SyncFile(), data)) return;  // still open: try again
    if (data.size() < 4 || memcmp(data.data(), "RGMH", 4) != 0)
        Log("sync: warning: save does not start with RGMH (%02X %02X %02X %02X)", data.size() > 0 ? data[0] : 0,
            data.size() > 1 ? data[1] : 0, data.size() > 2 ? data[2] : 0, data.size() > 3 ? data[3] : 0);
    BeginHostSends(data, now, "host save");
}

// The save is in hand (a fresh scripted save, or the file the host just loaded): its header and chunks go out.
void BeginHostSends(std::vector<uint8_t>& data, uint64_t now, const char* what) {
    g_host.data.swap(data);
    g_host.hash = Fnv1a64(g_host.data.data(), g_host.data.size());
    g_host.chunks = static_cast<uint32_t>((g_host.data.size() + kChunkData - 1) / kChunkData);
    static uint32_t xferCounter = 0;
    g_host.xfer = (GetCurrentProcessId() << 16) ^ ++xferCounter;
    g_host.sends.clear();
    Log("sync: %s ready after %.1f s: %u bytes, %u chunks, hash %016llx", what, (now - g_host.startedMs) / 1000.0,
        static_cast<unsigned>(g_host.data.size()), g_host.chunks, g_host.hash);
    if (g_host.targets.count(kToAll)) g_host.targets = {kToAll};
    if (g_host.targets.empty()) {  // !savetest
        g_host.state = HostState::Idle;
        return;
    }
    for (uint8_t to : g_host.targets) {
        SaveBeginMsg b;
        b.xfer = g_host.xfer;
        b.size = static_cast<uint32_t>(g_host.data.size());
        b.chunks = g_host.chunks;
        b.hash = g_host.hash;
        b.reason = g_host.reason;
        strncpy_s(b.map, g_host.map.c_str(), _TRUNCATE);
        b.storySeq = g_host.storySeq;
        SendMsg(kMsgSaveBegin, &b, sizeof(b), to);
        g_host.sends.push_back({to, 0});
    }
    g_host.startedMs = now;
    g_host.state = HostState::Sending;
}

void PumpHostSends() {
    int budget = kChunksPerFrame;
    uint8_t buf[1000];
    for (auto& d : g_host.sends) {
        while (budget > 0 && d.next < g_host.chunks) {
            SaveChunkHdr h{g_host.xfer, d.next};
            const size_t off = static_cast<size_t>(d.next) * kChunkData;
            const size_t n = (std::min)(kChunkData, g_host.data.size() - off);
            memcpy(buf, &h, sizeof(h));
            memcpy(buf + sizeof(h), g_host.data.data() + off, n);
            SendMsg(kMsgSaveChunk, buf, sizeof(h) + n, d.to);
            ++d.next;
            --budget;
        }
        if (budget <= 0) break;
    }
    for (auto& d : g_host.sends)
        if (d.next < g_host.chunks) return;
    Log("sync: transfer %u queued to the network (%u chunks to %u destination(s))", g_host.xfer, g_host.chunks,
        static_cast<unsigned>(g_host.sends.size()));
    g_host.sends.clear();
    g_host.state = HostState::Idle;
}

void HostTravel(const std::string& url, const char* why) {
    uintptr_t li = LevelInfoOf(GLevel());
    if (!li) {
        Log("travel: no LevelInfo; cannot travel to '%s'", url.c_str());
        return;
    }
    const int ps = FunctionParmsSize(reinterpret_cast<void*>(li), L"ServerTravel");
    if (ps < static_cast<int>(sizeof(FStringRaw)) || ps > 64) {
        Log("travel: LevelInfo.ServerTravel has an unexpected parameter size %d", ps);
        return;
    }
    std::wstring w = Widen(url.c_str());
    uint8_t parms[64] = {};
    // ProcessEvent only destroys a function's non-parameter locals, so this caller-owned
    // FString is never freed by the engine. ServerTravel copies it into NextURL.
    FStringRaw s{w.data(), static_cast<int32_t>(w.size() + 1), static_cast<int32_t>(w.size() + 1)};
    memcpy(parms, &s, sizeof(s));
    Log("travel: host travelling to '%s' (%s); clients follow once it has arrived", url.c_str(), why);
    bool ok = CallFunction(reinterpret_cast<void*>(li), L"ServerTravel", parms, ps);
    if (!ok) Log("travel: LevelInfo.ServerTravel call failed");
}

// Only map names, start labels and plain options: letters, digits, - _ . # ? = and spaces.
bool SaneUrl(const char* u) { return SaneTravelUrl(u ? u : ""); }  // wire_policy.h

// ---- Shared New Game intro (user 2026-12-22: "any way for all coop players to see the intro cinematic too?") ----
// Before: guests waited until the host had arrived on 0-Lighthouse and then loaded its save, so they never saw the
// plane film (Gui.ini [PlaneMovie], started by the level's own level-start script) or the crash and swim.
// Now, when the host arrives on 0-Lighthouse from a front-end New Game (SELECTEDNEWGAME seen, no LOADGAME after it,
// within 10 minutes), it sends 71 {map, difficulty} INSTEAD of the travel sync. Each guest sets the same
// PCOptions.DifficultyValue and runs `open 0-lighthouse` itself: its level-start scripts (Local in story.cpp) play
// the film and the crash for its own player. A copy's intro is over when the film is gone, the HUD is shown, the
// level is not paused and level time is past 10 s, for 5 s in a row. A guest then reports 72; once the host's own
// intro is over too, that guest gets the usual travel sync (the host's save, load barrier off). A guest that never
// reports gets the sync 240 s after the host arrived. [Coop] SharedIntro=0 keeps the old behaviour.
constexpr uint64_t kIntroTimeoutMs = 240000, kIntroCalmMs = 5000, kIntroNewGameWindowMs = 600000;
const char kIntroMap[] = "0-Lighthouse";
struct {
    bool active = false, sendDue = false, hostOver = false;
    uint64_t arrivedMs = 0, calmSinceMs = 0;
    std::set<uint8_t> done, synced;
} g_intro;
struct {
    bool openDue = false, watching = false;
    uint64_t openedMs = 0, calmSinceMs = 0, allowTravelUntilMs = 0;
} g_cintro;
bool ClientIntroTravelAllowed(const std::string& url);

// This copy has control after the intro: true once the conditions above held for kIntroCalmMs.
bool IntroCalm(uint64_t& since) {
    const uint64_t now = NowMs();
    LocalPlayer p = ReadLocalPlayer();
    bool calm = p.pawn && p.controller && PawnHealth(p.pawn) > 0.f && _stricmp(CurrentMapName().c_str(), kIntroMap) == 0 &&
                !NamedMoviePlaying(L"PlaneMovie");
    if (calm) {
        void* hud = GetObjectProp(p.controller, "myHUD");
        if (hud && GetBoolProp(hud, "bHideHUD") == 1) calm = false;
    }
    if (calm) {
        void* level = GetObjectProp(p.pawn, "Level");
        if (!level || GetObjectProp(level, "Pauser")) calm = false;
        const int off = level ? FindPropertyOffset(level, "TimeSeconds") : -1;
        if (off >= 0 && *reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(level) + off) < 10.f) calm = false;
    }
    if (!calm) {
        since = 0;
        return false;
    }
    if (!since) since = now;
    return now - since >= kIntroCalmMs;
}

// Host: called when its level changed to `map`. True if this is a fresh New Game with guests: no travel sync now.
bool HostIntroBegin(const std::string& map) {
    if (!Cfg().sharedIntro || _stricmp(map.c_str(), kIntroMap) != 0 || GetNetStatus().peers == 0) return false;
    const uint64_t ng = FrontEndNewGameAtMs(), ld = FrontEndLoadGameAtMs(), now = GetTickCount64();
    if (!ng || now - ng > kIntroNewGameWindowMs || ld > ng) {
        Log("intro: host on '%s' but not from a fresh New Game (new game %s, load after it %d): usual travel sync", map.c_str(),
            ng ? "seen" : "not seen", ld > ng);
        return false;
    }
    g_intro.active = true;
    g_intro.sendDue = true;
    g_intro.hostOver = false;
    g_intro.arrivedMs = NowMs();
    g_intro.calmSinceMs = 0;
    g_intro.done.clear();
    g_intro.synced.clear();
    // Test 17:27: a guest's join request from the main menu (re-asked every 45 s) was still waiting and got the host
    // save 7 s into its own intro. Waiting requests are dropped; each guest is synced after its intro (HostIntroFrame).
    if (!g_host.pending.empty())
        Log("intro: dropped %u waiting sync request(s): synced after their intro", static_cast<unsigned>(g_host.pending.size()));
    g_host.pending.clear();
    g_host.pendingReason = 0;
    Log("intro: host started a New Game (%u guest(s)): guests start their own and see the intro; travel sync after it",
        GetNetStatus().peers);
    return true;
}

void HostIntroFrame() {
    if (!g_intro.active) return;
    const uint64_t now = NowMs();
    if (_stricmp(CurrentMapName().c_str(), kIntroMap) != 0) {
        Log("intro: host left '%s'; shared intro over (the level change syncs everyone)", kIntroMap);
        g_intro.active = false;
        return;
    }
    LocalPlayer p = ReadLocalPlayer();
    if (g_intro.sendDue && p.controller) {
        g_intro.sendDue = false;
        NewGameIntroMsg m;
        strncpy_s(m.map, kIntroMap, _TRUNCATE);
        m.difficulty = ReadDifficulty();
        SendMsg(kMsgNewGameIntro, &m, sizeof(m), kToAll);
        Log("intro: sent New Game to the guests (difficulty %d)", m.difficulty);
    }
    if (!g_intro.hostOver && IntroCalm(g_intro.calmSinceMs)) {
        g_intro.hostOver = true;
        Log("intro: host intro over after %.0f s (film gone, HUD shown, has control)", (now - g_intro.arrivedMs) / 1000.f);
    }
    std::string why;
    bool ready = HostReady(&why);
    // 2026-12-26 (0-Lighthouse, 3 copies): "intro over" came while the host was still carried up from the wreck
    // (PHYS_None, z -1300); the save taken then loaded both guests deep under water with no ascent running, and
    // they died at once. The travel sync waits until the host's own physics runs (swimming or walking).
    if (ready && g_intro.hostOver && p.pawn && p.physics == 0) {
        static uint64_t saidAt = 0;
        if (now - saidAt > 5000) saidAt = now, Log("intro: host still carried by the intro (physics none): travel sync waits");
        ready = false;
    }
    for (uint8_t id : g_intro.done)
        if (!g_intro.synced.count(id) && g_intro.hostOver && ready) {
            g_intro.synced.insert(id);
            QueueSync(id, kReasonTravel);
            Log("intro: player %u and the host are past the intro: travel sync for player %u", id, id);
        }
    if (now - g_intro.arrivedMs > kIntroTimeoutMs && ready) {
        for (auto& r : RemotePlayers())
            if (!g_intro.synced.count(r.id)) {
                g_intro.synced.insert(r.id);
                QueueSync(r.id, kReasonTravel);
                Log("intro: player %u: no intro report within %llu s: travel sync now", r.id,
                    static_cast<unsigned long long>(kIntroTimeoutMs / 1000));
            }
        g_intro.active = false;
        return;
    }
    if (!g_intro.synced.empty() && g_intro.synced.size() >= GetNetStatus().peers) {
        Log("intro: every guest synced after the intro");
        g_intro.active = false;
    }
}

void OnNewGameIntro(uint8_t from, const uint8_t* payload, size_t len) {
    if (!IsJoin() || from != 0 || len < sizeof(NewGameIntroMsg)) return;
    NewGameIntroMsg m;
    memcpy(&m, payload, sizeof(m));
    m.map[sizeof(m.map) - 1] = 0;
    const int before = ReadDifficulty();
    const bool set = m.difficulty >= 0 && m.difficulty <= 3 && WriteDifficulty(m.difficulty);
    Log("intro: host started a New Game on '%s': difficulty %d -> %d (%s); starting our own New Game", m.map, before,
        m.difficulty, set ? "set" : "not set");
    g_cintro.openDue = true;
}

void OnIntroDone(uint8_t from, const uint8_t* payload, size_t len) {
    if (IsJoin() || len < sizeof(ClientLoadedMsg)) return;
    ClientLoadedMsg m;
    memcpy(&m, payload, sizeof(m));
    m.map[sizeof(m.map) - 1] = 0;
    Log("intro: player %u reports its intro over on '%s'", from, m.map);
    if (g_intro.active) {
        g_intro.done.insert(from);
    } else if (!g_intro.synced.count(from) && _stricmp(m.map, CurrentMapName().c_str()) == 0) {
        g_intro.synced.insert(from);
        QueueSync(from, kReasonTravel);
        Log("intro: shared intro already over here: travel sync for player %u", from);
    }
}

std::string MapOfUrl(const std::string& url) {
    const size_t e = url.find_first_of("?#");
    return e == std::string::npos ? url : url.substr(0, e);
}
// TravelSync=snapshot: the host's player state to one client, in chunks of 900 bytes or less.
void SendSnapshot(uint8_t to) {
    LocalPlayer p = ReadLocalPlayer();
    const std::string text = LoadoutSerialize(p.pawn);
    const size_t kPiece = 900;
    const uint16_t count = static_cast<uint16_t>((text.size() + kPiece - 1) / kPiece);
    const uint32_t xfer = ++g_host.snapXfer;
    for (uint16_t i = 0; i < count; ++i) {
        uint8_t buf[sizeof(SnapChunkHdr) + kPiece];
        SnapChunkHdr h;
        h.xfer = xfer;
        h.idx = i;
        h.count = count;
        h.storySeq = StoryExecSeq();
        strncpy_s(h.map, CurrentMapName().c_str(), _TRUNCATE);
        const size_t n = std::min(kPiece, text.size() - i * kPiece);
        memcpy(buf, &h, sizeof(h));
        memcpy(buf + sizeof(h), text.data() + i * kPiece, n);
        SendMsg(kMsgSnapChunk, buf, sizeof(h) + n, to);
    }
    Log("travel: player state snapshot #%u to player %u on '%s': %u bytes in %u chunk(s), story seq %u (no save)", xfer, to,
        CurrentMapName().c_str(), static_cast<unsigned>(text.size()), count, StoryExecSeq());
}
void OnSnapRequest(uint8_t from, const uint8_t* payload, size_t len) {
    if (IsJoin() || len < sizeof(ClientLoadedMsg)) return;
    ClientLoadedMsg m;
    memcpy(&m, payload, sizeof(m));
    m.map[sizeof(m.map) - 1] = 0;
    for (auto& w : g_host.snapWaiting)
        if (w.from == from) {
            w.map = m.map;
            return;
        }
    g_host.snapWaiting.push_back({from, m.map, NowMs()});
    Log("travel: player %u is on '%s' and asks for the player state", from, m.map);
}
void SyncThrottleFrame();
void SnapHostFrame() {
    SyncThrottleFrame();
    for (size_t i = 0; i < g_host.snapWaiting.size();) {
        auto& w = g_host.snapWaiting[i];
        const bool here = _stricmp(w.map.c_str(), CurrentMapName().c_str()) == 0;
        if (here && HostReady(nullptr)) {
            SendSnapshot(w.from);
            g_host.snapWaiting.erase(g_host.snapWaiting.begin() + i);
            continue;
        }
        if (NowMs() - w.since > 90000) {
            Log("travel: player %u waited 90 s on '%s' for the snapshot (host on '%s'): falling back to a sync save", w.from,
                w.map.c_str(), CurrentMapName().c_str());
            QueueSync(w.from, kReasonTravel);
            g_host.snapWaiting.erase(g_host.snapWaiting.begin() + i);
            continue;
        }
        ++i;
    }
}

void HostFrame() {
    // Host level changes (travel, its own loads): resync everyone once it has arrived.
    const uintptr_t lvl = GLevel();
    if (lvl != g_host.lastLevel) {
        g_host.lastLevel = lvl;
        g_host.levelChangedMs = NowMs();
        const std::string map = CurrentMapName();
        g_host.levelSyncDue = !map.empty() && _stricmp(map.c_str(), "Entry") != 0;
        if (g_host.levelSyncDue && HostIntroBegin(map)) g_host.levelSyncDue = false;
        if (g_host.levelSyncDue && Cfg().travelSnapshot && g_host.snapTravelMs && NowMs() - g_host.snapTravelMs < 120000) {
            g_host.levelSyncDue = false;
            Log("travel: host is now on '%s' after a snapshot travel: no sync save (clients travel themselves)", map.c_str());
        }
        g_host.snapTravelMs = 0;
        if (g_host.levelSyncDue) Log("travel: host is now on '%s'; clients will be synced after arrival", map.c_str());
    }
    HostIntroFrame();
    SnapHostFrame();
    if (g_host.levelSyncDue && NowMs() - g_host.levelChangedMs >= kHostArriveDelayMs && HostReady(nullptr)) {
        g_host.levelSyncDue = false;
        if (GetNetStatus().peers > 0) {
            QueueSync(kToAll, kReasonTravel);
            g_bar.armed = true;
            g_bar.loaded.clear();
        }
    }
    switch (g_host.state) {
        case HostState::Idle:
            if (!g_host.pending.empty()) {
                std::string why;
                if (HostReady(&why)) {
                    StartHostSave();
                } else {
                    static uint64_t lastLog = 0;
                    if (NowMs() - lastLog > 5000) {
                        lastLog = NowMs();
                        Log("sync: %u sync request(s) waiting: host %s", static_cast<unsigned>(g_host.pending.size()),
                            why.c_str());
                    }
                }
            }
            break;
        case HostState::Saving: PollHostSave(); break;
        case HostState::Sending: PumpHostSends(); break;
    }
}

// ---- Client: receive, verify, load ------------------------------------------------------------------
struct ClientRx {
    bool active = false;
    uint32_t xfer = 0, size = 0, chunks = 0, received = 0;
    uint64_t hash = 0;
    uint8_t reason = 0;
    std::string map;
    std::vector<uint8_t> buf;
    std::vector<uint8_t> have;
    uint64_t beganMs = 0;
} g_rx;

struct ClientState {
    bool wasConnected = false;
    uint64_t lastRequestMs = 0;
    bool loadDue = false;
    bool loadIssued = false;
    uintptr_t levelAtLoad = 0;
    uint64_t loadIssuedMs = 0;
    bool nudgeDue = false;
    uint64_t nudgeAtMs = 0;
    uint64_t deadSinceMs = 0;
    std::string lastMap;
    bool travelRequested = false;
    uint64_t travelRequestedMs = 0;
    // TravelSync=snapshot
    std::string allowUrl, awaitMap;
    uint64_t allowMs = 0, awaitSinceMs = 0, askedMs = 0;
    uint32_t snapSeq = 0, snapXfer = 0;
    std::vector<std::string> snapParts;
    std::vector<bool> snapHave;
    // KeepOwnPlayerState (2026-12-24): this player's own state, taken just before a travel or a host save reload,
    // put back afterwards instead of the host's (each player keeps his own tonics, plasmids, ADAM, EVE, money...).
    std::string own;
    std::string ownGifts;  // Tenenbaum's gift globals (sisters.cpp): the host's save carries the host's
    std::string ownWhy;
    uint64_t ownMs = 0;
    uint64_t ownApplyAtMs = 0;  // after a sync load: when to put it back (the loaded pawn needs a moment)
    // User 2026-12-27 ("story kit + own progress"): no own state of this level (a first join, dead at a travel) ->
    // the host's story kit + this guest's progress saved with this host (guestkit.h), not a copy of the host's state.
    bool composeNext = false;
    bool ownReady = false;      // this pawn holds this player's own state (it may be saved as its progress)
    std::string lastSaved;      // last progress text written
    uint64_t lastSaveMs = 0;
} g_cl;

bool LoadoutApplyQuiet(const std::string& text, std::string& report) {
    StoryStateApplyBegin();
    const bool ok = LoadoutApplySerialized(text, report);
    StoryStateApplyEnd();
    return ok;
}
// ---- guest progress with a host (per profile and host) -----------------------------------------------------------
std::wstring SafeFileName(const std::string& n) {
    std::wstring w = Widen(n.empty() ? "unknown" : n.c_str());
    for (auto& c : w)
        if (!(iswalnum(c) || c == L'-' || c == L'_')) c = L'_';
    return w;
}
// The host this progress belongs to: its SteamID (Steam) or the address and port joined (ENet). Not the host's display
// name, which any host can choose.
std::string HostKey() {
    if (Cfg().transport == NetTransport::Steam && Cfg().steamHost) return "steam-" + std::to_string(Cfg().steamHost);
    return Cfg().address + "-" + std::to_string(Cfg().port);
}
std::wstring GuestStateDir() {
    wchar_t local[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) return L"";
    return std::wstring(local) + L"\\BioShockCoop\\profiles\\" + SafeFileName(Cfg().profile.empty() ? Cfg().playerName : Cfg().profile) +
           L"\\GuestState\\";
}
std::wstring GuestStatePath() {
    const std::wstring dir = GuestStateDir();
    return dir.empty() ? dir : dir + SafeFileName(HostKey()) + L".txt";
}
std::string ReadGuestProgress() {
    std::wstring path = GuestStatePath();
    // Progress saved before 0.1.3 is named after the host's display name: read it once if there is none under the new
    // key yet (the next save writes the new file).
    if (!path.empty() && GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
        for (auto& r : RemotePlayers())
            if (r.id == 0 && !r.name.empty()) {
                const std::wstring old = GuestStateDir() + SafeFileName(r.name) + L".txt";
                if (GetFileAttributesW(old.c_str()) != INVALID_FILE_ATTRIBUTES) path = old;
            }
    std::string out;
    HANDLE f = path.empty() ? INVALID_HANDLE_VALUE : CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return out;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(f, buf, sizeof(buf), &got, nullptr) && got && out.size() < 65536) out.append(buf, got);
    CloseHandle(f);
    return out;
}
// Saves this guest's own state as its progress with this host (only while it is its own: not the host's copy
// between a join load and the kit, not a PvP loadout, alive, on a campaign level).
void SaveGuestProgress(const char* why, bool force) {
    if (IsHost() || !Cfg().keepOwnState || !g_cl.ownReady || LoadoutGrantedNow()) return;
    LocalPlayer p = ReadLocalPlayer();
    const std::string map = CurrentMapName();
    if (!p.pawn || map.empty() || _strnicmp(map.c_str(), "Entry", 5) == 0) return;
    const int off = FindPropertyOffset(p.pawn, "Health");
    if (off < 0 || *reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(p.pawn) + off) <= 0.f) return;
    const std::string text = LoadoutSerialize(p.pawn);
    if (text.empty() || (!force && text == g_cl.lastSaved)) return;
    const std::wstring path = GuestStatePath();
    if (path.empty()) return;
    MakeDirs(path.substr(0, path.find_last_of(L'\\')));
    const std::wstring tmp = path + L".part";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD put = 0;
    const bool ok = WriteFile(f, text.data(), static_cast<DWORD>(text.size()), &put, nullptr) && put == text.size();
    CloseHandle(f);
    if (ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        if (g_cl.lastSaved.empty() || force) Log("player state: progress with host '%s' saved (%s, %u bytes)", HostKey().c_str(), why,
                                                 static_cast<unsigned>(text.size()));
        g_cl.lastSaved = text;
    }
}
// The story kit from `hostText` (the host's state; empty = this pawn, just loaded from the host's save) plus this
// guest's saved progress.
bool ApplyComposedState(const char* when, const std::string& hostTextIn) {
    g_cl.composeNext = false;
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn) return false;
    const std::string hostText = hostTextIn.empty() ? LoadoutSerialize(p.pawn) : hostTextIn;
    const std::string own = ReadGuestProgress();
    std::string report, applied;
    const std::string text = ComposeGuestState(hostText, own, CurrentMapName(), [](const std::string& cls) {
        if (GuestItemLooksConsumable(cls)) return true;
        void* c = FindLoadedClass(cls.c_str());
        return c && (ClassIsChildOf(c, "Credits") || ClassIsChildOf(c, "AutoHack"));
    }, report);
    const bool ok = LoadoutApplyQuiet(text, applied);
    g_cl.ownReady = ok;
    Log("player state: %s on '%s' (host '%s'): %s -> %d %s", when, CurrentMapName().c_str(), HostKey().c_str(), report.c_str(), ok,
        applied.c_str());
    return ok;
}

void CaptureOwnState(const char* why) {
    g_cl.own.clear();
    g_cl.ownGifts.clear();
    g_cl.ownApplyAtMs = 0;
    if (!Cfg().keepOwnState) return;
    LocalPlayer p = ReadLocalPlayer();
    const std::string map = CurrentMapName();
    if (!p.pawn || map.empty() || _stricmp(map.c_str(), "Entry") == 0) {
        Log("player state: no own state to keep before %s (no pawn or in the menu): the host's state is used", why);
        return;
    }
    const int off = FindPropertyOffset(p.pawn, "Health");
    float hp = 0.f;
    if (off >= 0) hp = *reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(p.pawn) + off);
    if (hp <= 0.f && !ArenaCoopWaiting()) {
        g_cl.composeNext = true;
        g_cl.ownReady = false;
        Log("player state: dead before %s: the story kit + this player's saved progress are used", why);
        return;
    }
    // Co-op wait: a player down on a level with no Vita-Chamber comes back on the level change with its own state.
    if (hp <= 0.f) Log("player state: down (co-op wait) before %s: its own state is kept all the same", why);
    SaveGuestProgress(why, true);
    g_cl.own = LoadoutSerialize(p.pawn);
    g_cl.ownGifts = SisterGiftCapture();
    g_cl.ownReady = false;
    g_cl.ownWhy = why;
    g_cl.ownMs = NowMs();
    Log("player state: own state kept before %s on '%s' (%u bytes)", why, map.c_str(), static_cast<unsigned>(g_cl.own.size()));
}
// Applies the kept own state (once). False if there is none (or it is older than 10 minutes).
bool ApplyOwnState(const char* when) {
    if (g_cl.own.empty()) {
        g_cl.ownApplyAtMs = 0;
        return g_cl.composeNext && ApplyComposedState(when, "");
    }
    std::string text;
    text.swap(g_cl.own);
    g_cl.ownApplyAtMs = 0;
    if (NowMs() - g_cl.ownMs > 600000) {
        Log("player state: own state from %s is %llu s old: dropped", g_cl.ownWhy.c_str(), (NowMs() - g_cl.ownMs) / 1000ull);
        return false;
    }
    std::string report;
    const bool ok = LoadoutApplyQuiet(text, report);
    g_cl.ownReady = ok;
    Log("player state: own state (kept before %s) put back %s on '%s': %d %s", g_cl.ownWhy.c_str(), when, CurrentMapName().c_str(), ok,
        report.c_str());
    // Tenenbaum's gifts follow the rescuer (user 2026-12-25): own gift globals, then this copy's own present.
    SisterGiftApply(g_cl.ownGifts, when);
    g_cl.ownGifts.clear();
    return ok;
}

void RequestSync(uint8_t reason, bool force) {
    const uint64_t now = NowMs();
    if (!force && now - g_cl.lastRequestMs < kClientRequestGapMs) return;
    g_cl.lastRequestMs = now;
    SyncRequestMsg m;
    m.reason = reason;
    SendMsg(kMsgSyncRequest, &m, sizeof(m), kToHost);
    Log("sync: asked the host for its game (%s)", ReasonName(reason));
}

void SendTravelRequest(const std::string& url) {
    const uint64_t now = NowMs();
    if (g_cl.travelRequested && now - g_cl.travelRequestedMs < 5000) return;
    g_cl.travelRequested = true;
    g_cl.travelRequestedMs = now;
    TravelRequestMsg m;
    strncpy_s(m.url, url.c_str(), _TRUNCATE);
    SendMsg(kMsgTravelRequest, &m, sizeof(m), kToHost);
    Log("travel: client travel to '%s' blocked; asked the host to travel (everyone follows)", url.c_str());
}

bool WriteSyncFile(const std::vector<uint8_t>& data) {
    MakeDirs(g_syncDir);
    // Stale unpacked files from an older sync could be copied into MEMORY by LoadGame: remove them.
    DeleteTree(g_syncDir + L"\\" + kSaveName);
    const std::wstring tmp = SyncFile() + L".part";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    bool ok = WriteFile(f, data.data(), static_cast<DWORD>(data.size()), &put, nullptr) && put == data.size();
    CloseHandle(f);
    return ok && MoveFileExW(tmp.c_str(), SyncFile().c_str(), MOVEFILE_REPLACE_EXISTING);
}

void FinishRx() {
    g_rx.active = false;
    const uint64_t h = Fnv1a64(g_rx.buf.data(), g_rx.buf.size());
    SaveAckMsg ack;
    ack.xfer = g_rx.xfer;
    if (h != g_rx.hash) {
        Log("sync: transfer %u hash mismatch (%016llx, expected %016llx); asking again", g_rx.xfer, h, g_rx.hash);
        SendMsg(kMsgSaveAck, &ack, sizeof(ack), kToHost);
        RequestSync(kReasonRecover, true);
        return;
    }
    if (!LooksLikeSaveFile(g_rx.buf.data(), g_rx.buf.size(), kMaxSaveBytes)) {
        Log("sync: transfer %u is not a save file; ignored", g_rx.xfer);
        g_rx.buf.clear();
        g_rx.buf.shrink_to_fit();
        SendMsg(kMsgSaveAck, &ack, sizeof(ack), kToHost);
        return;
    }
    if (!WriteSyncFile(g_rx.buf)) {
        Log("sync: could not write %s (error %lu)", Narrow(SyncFile()).c_str(), GetLastError());
        SendMsg(kMsgSaveAck, &ack, sizeof(ack), kToHost);
        return;
    }
    ack.ok = 1;
    SendMsg(kMsgSaveAck, &ack, sizeof(ack), kToHost);
    Log("sync: received host game for '%s' (%u bytes, %.1f s, hash ok, %s); loading it", g_rx.map.c_str(), g_rx.size,
        (NowMs() - g_rx.beganMs) / 1000.0, ReasonName(g_rx.reason));
    g_rx.buf.clear();
    g_rx.buf.shrink_to_fit();
    g_cl.loadDue = true;
}

void IssueSyncLoad() {
    g_cl.loadDue = false;
    // A first join takes the host's state; a host reload, a recovery or a sync travel keeps this player's own.
    if (g_rx.reason != kReasonJoin) {
        CaptureOwnState(ReasonName(g_rx.reason));
    } else {
        g_cl.own.clear();
        g_cl.ownReady = false;
        g_cl.composeNext = Cfg().keepOwnState;  // the host's save carries the host's state: the kit + own progress after
    }
    g_cl.levelAtLoad = GLevel();
    g_cl.loadIssued = true;
    g_cl.loadIssuedMs = NowMs();
    g_cl.travelRequested = false;
    std::wstring cmd = std::wstring(L"LOADGAME ") + kSaveName;
    const bool handled = ExecConsole(cmd.c_str());
    Log("sync: LOADGAME %s issued (handled=%d)", Narrow(kSaveName).c_str(), handled);
}

bool OrBits(uintptr_t addr, uint32_t bits) {
    __try {
        *reinterpret_cast<uint32_t*>(addr) |= bits;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Station fallback for clients: if no Vita-Chamber is usable, switch on the nearest one so the
// death goes to a chamber, not to the death screen or Entry.
void EnsureUsableStation(void* pawn) {
    LocalPlayer p = ReadLocalPlayer();
    if (pawn != p.pawn) return;
    auto stations = FindNearestActors("BaseResurrectionStation", p.location, 64);
    if (stations.empty()) {
        Log("respawn: no Vita-Chamber in this level");
        return;
    }
    const int offAct = FindPropertyOffset(stations.front().second, "bIsActivated");
    const int offAvail = FindPropertyOffset(stations.front().second, "bIsAvailable");
    if (offAct != static_cast<int>(kStationBitsOff) || offAvail != static_cast<int>(kStationBitsOff)) {
        Log("respawn: station flag offsets %#x/%#x differ from %#x; not touching them", offAct, offAvail,
            static_cast<unsigned>(kStationBitsOff));
        return;
    }
    void* pick = nullptr;
    for (auto& [d, s] : stations) {
        uint32_t bits = 0;
        if (!Rd(reinterpret_cast<uintptr_t>(s) + kStationBitsOff, bits)) continue;
        if ((bits & 3) == 3) return;           // a usable one exists: vanilla choice
        if (!pick && (bits & 2)) pick = s;     // nearest available one
    }
    if (!pick) pick = stations.front().second;
    if (!OrBits(reinterpret_cast<uintptr_t>(pick) + kStationBitsOff, 3)) return;
    Log("respawn: no usable Vita-Chamber; switched on %s", ObjectPath(pick).c_str());
}

void* g_fnServerTravel = nullptr;
void* g_fnPrepareToDie = nullptr;

bool OnServerTravel(void* /*self*/, void* /*func*/, void* parms) {
    FStringRaw s{};
    wchar_t buf[512] = {};
    if (parms && Rd(reinterpret_cast<uintptr_t>(parms), s) && s.data) CopyWide(s.data, buf, 512);
    const std::string url = Narrow(buf);
    // A travel to map 'None' (SelectBathysphereDestination with a bad argument) kills the game, and a
    // client's request made the host do it too.
    if (url.empty() || _strnicmp(url.c_str(), "None", 4) == 0 && (url.size() == 4 || url[4] == '?' || url[4] == '#')) {
        Log("travel: ServerTravel('%s') has no map; blocked", url.c_str());
        return true;
    }
    if (!IsJoin()) {
        Log("travel: host ServerTravel('%s')", url.c_str());
        if (Cfg().travelSnapshot && IsNetActive() && GetNetStatus().peers > 0 && SaneUrl(url.c_str()) && !MapOfUrl(url).empty() &&
            _stricmp(MapOfUrl(url).c_str(), "None") != 0) {
            TravelNowMsg m;
            strncpy_s(m.url, url.c_str(), _TRUNCATE);
            m.storySeq = StoryExecSeq();
            SendMsg(kMsgTravelNow, &m, sizeof(m), kToAll);
            g_host.snapTravelMs = NowMs();
            Log("travel: snapshot travel: told %u client(s) to run ServerTravel('%s') themselves (story seq %u)", GetNetStatus().peers,
                url.c_str(), m.storySeq);
        }
        return false;
    }
    if (!g_cl.allowUrl.empty() && NowMs() - g_cl.allowMs < 30000 && _stricmp(url.c_str(), g_cl.allowUrl.c_str()) == 0) {
        Log("travel: client ServerTravel('%s') allowed: following the host (snapshot travel)", url.c_str());
        return false;
    }
    if (!IsNetActive()) {
        Log("travel: client not connected; allowing ServerTravel('%s')", url.c_str());
        return false;
    }
    if (ClientIntroTravelAllowed(url)) {
        Log("travel: client ServerTravel('%s') allowed: our own New Game for the shared intro", url.c_str());
        return false;
    }
    SendTravelRequest(url);
    return true;  // block: the client never travels on its own
}

bool OnPrepareToDie(void* self, void* /*func*/, void* /*parms*/) {
    Log("respawn: local player is dying");
    // The host too (2026-12-25): with teammates connected, a host death never takes the game-over branch on a level that
    // has chambers but none switched on.
    if (IsNetActive() && (IsJoin() || GetNetStatus().peers > 0)) EnsureUsableStation(self);
    return false;
}

void EnsureScriptHooks() {
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn || !EnsureScriptHook()) return;
    if (!g_fnServerTravel) {
        uintptr_t li = 0;
        Rd(reinterpret_cast<uintptr_t>(p.pawn) + kActLevel, li);
        if (li && (g_fnServerTravel = FindFunctionObject(reinterpret_cast<void*>(li), L"ServerTravel")) != nullptr) {
            HookScriptFunction(g_fnServerTravel, &OnServerTravel);
            Log("travel: watching LevelInfo.ServerTravel (%p)", g_fnServerTravel);
        }
    }
    if (!g_fnPrepareToDie && (g_fnPrepareToDie = FindFunctionObject(p.pawn, L"PrepareToDie")) != nullptr) {
        HookScriptFunction(g_fnPrepareToDie, &OnPrepareToDie);
        Log("respawn: watching ShockPlayer.PrepareToDie (%p)", g_fnPrepareToDie);
    }
}

// Client: start our own New Game when the host said so, then report when our intro is over.
void ClientIntroFrame() {
    const uint64_t now = NowMs();
    if (g_cintro.openDue && !g_rx.active && !g_cl.loadIssued) {
        g_cintro.openDue = false;
        g_cintro.allowTravelUntilMs = now + 60000;
        const bool ok = ExecConsole(L"open 0-lighthouse");
        g_cintro.openedMs = now;
        g_cintro.calmSinceMs = 0;
        g_cintro.watching = true;
        Log("intro: console 'open 0-lighthouse' -> %d", ok);
    }
    if (!g_cintro.watching) return;
    const bool over = IntroCalm(g_cintro.calmSinceMs);
    const bool timeout = now - g_cintro.openedMs > kIntroTimeoutMs;
    if (over || timeout) {
        g_cintro.watching = false;
        ClientLoadedMsg m;
        strncpy_s(m.map, CurrentMapName().c_str(), _TRUNCATE);
        SendMsg(kMsgIntroDone, &m, sizeof(m), kToHost);
        Log("intro: our intro is %s after %.0f s on '%s': told the host", over ? "over" : "taking too long (timeout)",
            (now - g_cintro.openedMs) / 1000.f, m.map);
    }
}
bool ClientIntroTravelAllowed(const std::string& url) {
    return IsJoin() && NowMs() < g_cintro.allowTravelUntilMs && _strnicmp(url.c_str(), "0-lighthouse", 12) == 0;
}

void ClientTravelCall(const std::string& url) {
    uintptr_t li = LevelInfoOf(GLevel());
    const int ps = li ? FunctionParmsSize(reinterpret_cast<void*>(li), L"ServerTravel") : -1;
    if (ps < static_cast<int>(sizeof(FStringRaw)) || ps > 64) {
        Log("travel: snapshot travel: no LevelInfo.ServerTravel here (%d); asking for a sync save", ps);
        RequestSync(kReasonTravel, true);
        return;
    }
    std::wstring w = Widen(url.c_str());
    uint8_t parms[64] = {};
    FStringRaw fs{w.data(), static_cast<int32_t>(w.size() + 1), static_cast<int32_t>(w.size() + 1)};
    memcpy(parms, &fs, sizeof(fs));
    const bool ok = CallFunction(reinterpret_cast<void*>(li), L"ServerTravel", parms, ps);
    Log("travel: snapshot travel: client ServerTravel('%s') -> %d", url.c_str(), ok);
}
void OnTravelNow(uint8_t from, const uint8_t* payload, size_t len) {
    if (!IsJoin() || from != 0 || len < sizeof(TravelNowMsg)) return;
    TravelNowMsg m;
    memcpy(&m, payload, sizeof(m));
    m.url[sizeof(m.url) - 1] = 0;
    const std::string dest = MapOfUrl(m.url);
    if (!SaneUrl(m.url) || dest.empty() || _stricmp(dest.c_str(), "None") == 0) {
        Log("travel: snapshot travel to '%s' ignored: no map", m.url);
        return;
    }
    g_cl.allowUrl = m.url;
    g_cl.allowMs = NowMs();
    g_cl.awaitMap = MapOfUrl(m.url);
    g_cl.awaitSinceMs = NowMs();
    g_cl.askedMs = 0;
    g_cl.snapSeq = m.storySeq;
    StoryExpectSave(g_cl.awaitMap.c_str(), m.storySeq);
    Log("travel: host travels to '%s' (story seq %u): travelling with it, no save", m.url, m.storySeq);
    // 21:27 (2-Fisheries): the guest crashed 1 s into its own travel (ucrtbase read 0x10, then the engine on another
    // thread). The remote bodies go first, with no respawn for 20 s, as for a host save.
    DespawnPuppetsForSave(20000);
    // 2026-12-25 (4-Recreation -> 5-Hephaestus, guest crash exe+0x6ee204 0.24 s after this ServerTravel, a grenade
    // mirror alive): the level-change gate (its hooks drop grenade mirrors; the mod's sync stands still until the new map runs).
    BeginLevelChange("snapshot travel");
    CaptureOwnState("the travel");
    ClientTravelCall(m.url);
}
void OnSnapChunk(uint8_t from, const uint8_t* payload, size_t len) {
    if (!IsJoin() || from != 0 || len < sizeof(SnapChunkHdr)) return;
    SnapChunkHdr h;
    memcpy(&h, payload, sizeof(h));
    h.map[sizeof(h.map) - 1] = 0;
    // A player state is a few KB (LoadoutSerialize); 256 chunks of 900 bytes is far more than any real one.
    if (h.count == 0 || h.count > 256 || len - sizeof(h) > 900) return;
    if (h.xfer != g_cl.snapXfer) {
        g_cl.snapXfer = h.xfer;
        g_cl.snapParts.assign(h.count, std::string());
        g_cl.snapHave.assign(h.count, false);
    }
    if (h.idx >= g_cl.snapParts.size()) return;
    g_cl.snapParts[h.idx].assign(reinterpret_cast<const char*>(payload + sizeof(h)), len - sizeof(h));
    g_cl.snapHave[h.idx] = true;
    for (bool b : g_cl.snapHave)
        if (!b) return;
    std::string text;
    for (auto& part : g_cl.snapParts) text += part;
    g_cl.snapParts.clear();
    g_cl.snapHave.clear();
    if (_stricmp(h.map, CurrentMapName().c_str()) != 0) {
        Log("travel: snapshot #%u is for '%s' but this copy is on '%s': ignored", h.xfer, h.map, CurrentMapName().c_str());
        return;
    }
    std::string report;
    const uint64_t t0 = NowMs();
    if (g_cl.composeNext && g_cl.own.empty()) {
        ApplyComposedState("story kit + progress after the travel", text);
        Log("travel: host player state snapshot #%u on '%s' (%u bytes): only its story kit was used", h.xfer, h.map,
            static_cast<unsigned>(text.size()));
    } else if (ApplyOwnState("after the travel")) {
        Log("travel: host player state snapshot #%u on '%s' (%u bytes, %llu ms after arrival request): not applied, this player "
            "kept its own state", h.xfer, h.map, static_cast<unsigned>(text.size()), g_cl.awaitSinceMs ? t0 - g_cl.awaitSinceMs : 0ull);
    } else {
        const bool ok = LoadoutApplyQuiet(text, report);
        g_cl.ownReady = ok;
        Log("travel: host player state snapshot #%u applied on '%s' (%u bytes, %llu ms after arrival request): %d %s", h.xfer, h.map,
            static_cast<unsigned>(text.size()), g_cl.awaitSinceMs ? t0 - g_cl.awaitSinceMs : 0ull, ok, report.c_str());
    }
    g_cl.awaitMap.clear();
    StorySaveLoaded(CurrentMapName());
    ClientLoadedMsg lm;
    strncpy_s(lm.map, CurrentMapName().c_str(), _TRUNCATE);
    SendMsg(kMsgClientLoaded, &lm, sizeof(lm), kToHost);
}
void SnapClientFrame(const LocalPlayer& p, const std::string& map) {
    if (g_cl.awaitMap.empty()) return;
    if (NowMs() - g_cl.awaitSinceMs > 120000) {
        Log("travel: no snapshot for '%s' within 120 s; asking for a sync save", g_cl.awaitMap.c_str());
        g_cl.awaitMap.clear();
        RequestSync(kReasonTravel, true);
        return;
    }
    if (!p.pawn || _stricmp(map.c_str(), g_cl.awaitMap.c_str()) != 0) return;
    if (g_cl.askedMs && NowMs() - g_cl.askedMs < 5000) return;
    g_cl.askedMs = NowMs();
    ClientLoadedMsg m;
    strncpy_s(m.map, map.c_str(), _TRUNCATE);
    SendMsg(kMsgSnapRequest, &m, sizeof(m), kToHost);
    Log("travel: on '%s' after the host's travel: asked for its player state", map.c_str());
}

void ClientFrame() {
    const uint64_t now = NowMs();
    const bool connected = IsNetActive();
    LocalPlayer p = ReadLocalPlayer();
    const std::string map = CurrentMapName();

    static uint64_t joinAskedMs = 0;
    if (connected && !g_cl.wasConnected) {
        RequestSync(kReasonJoin, true);
        joinAskedMs = now;
    }
    // Still in the main menu 45 s after asking, with nothing coming in (13:24: the request went to a
    // host copy that was then stopped): ask again.
    if (connected && joinAskedMs && !g_rx.active && !g_cl.loadIssued && (map.empty() || _stricmp(map.c_str(), "Entry") == 0) &&
        now - joinAskedMs > 45000) {
        Log("sync: no host game 45 s after asking; asking again");
        RequestSync(kReasonJoin, true);
        joinAskedMs = now;
    }
    if (!connected) joinAskedMs = 0;
    if (g_cl.wasConnected && !connected) SaveGuestProgress("left the host", true);
    if (connected && now - g_cl.lastSaveMs > 30000) {
        g_cl.lastSaveMs = now;
        SaveGuestProgress("every 30 s", false);
    }
    g_cl.wasConnected = connected;

    if (g_rx.active && now - g_rx.beganMs > 120000) {
        Log("sync: transfer %u stalled (%u/%u chunks); asking again", g_rx.xfer, g_rx.received, g_rx.chunks);
        g_rx.active = false;
        if (connected) RequestSync(kReasonRecover, true);
    }
    if (g_cl.loadDue) IssueSyncLoad();
    if (connected) SnapClientFrame(p, map);

    // After a sync load: step aside from the host's spot (the save puts us exactly where it stood).
    if (g_cl.loadIssued && GLevel() != g_cl.levelAtLoad && p.pawn) {
        g_cl.loadIssued = false;
        g_cl.nudgeDue = true;
        g_cl.nudgeAtMs = now + 1500;
        Log("sync: host game loaded on '%s'", map.c_str());
        if (!g_cl.own.empty() || g_cl.composeNext) g_cl.ownApplyAtMs = now + 2500;
        else g_cl.ownReady = true;
        StorySaveLoaded(map);
        g_clock.active = g_catchUpRate > 1.f;
        g_clock.startedMs = now;
        ClientLoadedMsg lm;
        strncpy_s(lm.map, map.c_str(), _TRUNCATE);
        SendMsg(kMsgClientLoaded, &lm, sizeof(lm), kToHost);
        // The host's save carries its cheat state; joiners must not inherit god mode.
        // Controller.bGodMode: classdump 0x45C bit 0x2 (+0xC at runtime) — only touched if
        // reflection agrees on the offset.
        if (p.controller) {
            const int off = FindPropertyOffset(p.controller, "bGodMode");
            if (off == 0x468) {
                uint32_t* flags = reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(p.controller) + off);
                if (*flags & 0x2) {
                    *flags &= ~0x2u;
                    Log("sync: cleared god mode inherited from the host's save");
                }
            } else {
                Log("sync: bGodMode at 0x%x (expected 0x468); not touching it", off);
            }
        }
    } else if (g_cl.loadIssued && now > g_cl.loadIssuedMs && now - g_cl.loadIssuedMs > 60000) {
        // 2026-12-25: `now` is read at the top of this frame and IssueSyncLoad (above, same frame) stamps loadIssuedMs
        // later; when a millisecond passed in between, the unsigned difference wrapped and this fired at once. The
        // "host game loaded" branch then never ran: the guest kept the host's state (no own state put back), the
        // host's god mode, and the host never got ClientLoaded.
        g_cl.loadIssued = false;
        Log("sync: level did not change within 60 s of LOADGAME");
    }
    if (g_cl.ownApplyAtMs && now >= g_cl.ownApplyAtMs && p.pawn) ApplyOwnState("after the host's save");
    if (g_cl.nudgeDue && now >= g_cl.nudgeAtMs && p.pawn) {
        g_cl.nudgeDue = false;
        // Each player tries its own directions first (8 around the host, starting at an id-based
        // offset), first at 120 uu then at 220 uu, so several joiners don't stack on one spot.
        static const float dirs[8][2] = {{1, 0}, {0.707f, 0.707f}, {0, 1}, {-0.707f, 0.707f},
                                         {-1, 0}, {-0.707f, -0.707f}, {0, -1}, {0.707f, -0.707f}};
        const int start = (LocalPlayerId() * 3) % 8;
        bool moved = false;
        for (float dist : {120.f, 220.f}) {
            for (int k = 0; k < 8 && !moved; ++k) {
                const float* d = dirs[(start + k) % 8];
                FVector to{p.location.X + d[0] * dist, p.location.Y + d[1] * dist, p.location.Z};
                if (MoveActorTo(p.pawn, to, false)) {
                    Log("sync: moved aside from the host's position by (%.0f, %.0f)", d[0] * dist, d[1] * dist);
                    moved = true;
                }
            }
            if (moved) break;
        }
    }

    if (!connected) {
        g_cl.lastMap = map;
        g_cl.deadSinceMs = 0;
        return;
    }
    // Kicked back to the main menu (game over, failed load...): get the host's game again.
    if (map != g_cl.lastMap) {
        if (!g_cl.lastMap.empty() && _stricmp(g_cl.lastMap.c_str(), "Entry") != 0 && _stricmp(map.c_str(), "Entry") == 0) {
            Log("sync: client went back to the main menu while connected; asking the host for its game");
            RequestSync(kReasonRecover, true);
        }
        g_cl.lastMap = map;
    }
    // Still dead long after a normal Vita-Chamber respawn would have happened.
    // The game does not advance the death sequence while its window is in the background, so the
    // timer only runs while this copy has focus (LAN test: tabbing out after dying triggered a reload).
    DWORD fgPid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &fgPid);
    const bool focused = fgPid == GetCurrentProcessId();
    // Horde (13:09:02): a player down until the wave is cleared was "still dead after 45 s" and reloaded the host's
    // game mid-match. Down in Horde is on purpose; any arena mode handles its own deaths.
    // Co-op wait (2026-12-25): a player down on a level with no Vita-Chamber waits for a teammate on purpose.
    if (p.pawn && PawnHealth(p.pawn) <= 0.f && (ArenaHordeDown() || ArenaCoopWaiting() || PvpModesAnyMode())) {
        g_cl.deadSinceMs = 0;
    } else if (p.pawn && PawnHealth(p.pawn) <= 0.f && !focused) {
        if (g_cl.deadSinceMs) g_cl.deadSinceMs = now;  // hold the timer
    } else if (p.pawn && PawnHealth(p.pawn) <= 0.f) {
        if (!g_cl.deadSinceMs) g_cl.deadSinceMs = now;
        if (now - g_cl.deadSinceMs > kDeadResyncMs) {
            Log("respawn: still dead after %llu s (no Vita-Chamber?); reloading the host's game",
                kDeadResyncMs / 1000);
            g_cl.deadSinceMs = now;
            RequestSync(kReasonRespawn, false);
        }
    } else {
        g_cl.deadSinceMs = 0;
    }
    // Fallback travel guard: a NextURL that got past the ServerTravel hook is cleared here, before
    // this frame's engine tick can act on it.
    wchar_t* data = nullptr;
    const std::wstring next = ReadNextUrl(LevelInfoOf(GLevel()), &data);
    if (!next.empty() && !g_cl.allowUrl.empty() && NowMs() - g_cl.allowMs < 30000 && _stricmp(Narrow(next).c_str(), g_cl.allowUrl.c_str()) == 0) {
        // following the host (snapshot travel)
    } else if (!next.empty() && ClientIntroTravelAllowed(Narrow(next))) {
        static uint64_t said = 0;
        if (NowMs() - said > 5000) {
            said = NowMs();
            Log("travel: client NextURL '%s' kept: our own New Game for the shared intro", Narrow(next).c_str());
        }
    } else if (!next.empty() && data && ClearFirstChar(data)) {
        Log("travel: cleared client NextURL '%s'", Narrow(next).c_str());
        SendTravelRequest(Narrow(next));
    }
}

// ---- Message handlers (game thread) ------------------------------------------------------------------
uint64_t g_syncServedMs[256] = {};
uint8_t g_syncDeferred[256] = {};  // reason of a request waiting for its 30 s (0 = none)
void SyncThrottleFrame() {
    const uint64_t now = NowMs();
    for (int id = 1; id < 255; ++id) {
        if (!g_syncDeferred[id] || now - g_syncServedMs[id] < 30000) continue;
        const uint8_t reason = g_syncDeferred[id];
        g_syncDeferred[id] = 0;
        g_syncServedMs[id] = now;
        if (!g_intro.active || g_intro.synced.count(static_cast<uint8_t>(id))) QueueSync(static_cast<uint8_t>(id), reason);
    }
}
void OnSyncRequest(uint8_t from, const uint8_t* payload, size_t len) {
    if (IsJoin()) return;
    const uint8_t reason = len >= 1 ? payload[0] : kReasonJoin;
    // A guest asks at most every 8 s (kClientRequestGapMs); a host save costs seconds, so one request per player per
    // 30 s is served now and a later one waits for the rest of the 30 s (SyncThrottleFrame).
    const uint64_t now = NowMs();
    if (g_syncServedMs[from] && now - g_syncServedMs[from] < 30000) {
        if (!g_syncDeferred[from]) Log("sync: player %u asked again within 30 s: served when the 30 s are over", from);
        g_syncDeferred[from] = reason ? reason : kReasonJoin;
        return;
    }
    g_syncServedMs[from] = now;
    Log("sync: player %u asks for the host game (%s)", from, ReasonName(reason));
    if (g_intro.active && !g_intro.synced.count(from)) {
        Log("intro: player %u is in its own intro: its sync waits for the end of the intro", from);
        return;
    }
    QueueSync(from, reason);
}

void OnSaveBegin(uint8_t from, const uint8_t* payload, size_t len) {
    if (!IsJoin() || from != 0 || len < sizeof(SaveBeginMsg)) return;
    SaveBeginMsg b;
    memcpy(&b, payload, sizeof(b));
    b.map[sizeof(b.map) - 1] = 0;
    if (b.size == 0 || b.size > kMaxSaveBytes || b.chunks != (b.size + kChunkData - 1) / kChunkData) {
        Log("sync: bad transfer header (size %u, chunks %u)", b.size, b.chunks);
        return;
    }
    g_rx = ClientRx{};
    g_rx.active = true;
    g_rx.xfer = b.xfer;
    g_rx.size = b.size;
    g_rx.chunks = b.chunks;
    g_rx.hash = b.hash;
    g_rx.reason = b.reason;
    g_rx.map = b.map;
    StoryExpectSave(b.map, b.storySeq);
    g_rx.buf.assign(b.size, 0);
    g_rx.have.assign(b.chunks, 0);
    g_rx.beganMs = NowMs();
    Log("sync: receiving host game for '%s' (%u bytes in %u chunks, %s)", b.map, b.size, b.chunks,
        ReasonName(b.reason));
}

void OnSaveChunk(uint8_t from, const uint8_t* payload, size_t len) {
    if (!IsJoin() || from != 0 || !g_rx.active || len <= sizeof(SaveChunkHdr)) return;
    SaveChunkHdr h;
    memcpy(&h, payload, sizeof(h));
    if (h.xfer != g_rx.xfer || h.index >= g_rx.chunks || g_rx.have[h.index]) return;
    const size_t off = static_cast<size_t>(h.index) * kChunkData;
    const size_t n = len - sizeof(h);
    if (off + n > g_rx.size || (h.index + 1 < g_rx.chunks && n != kChunkData)) return;
    memcpy(g_rx.buf.data() + off, payload + sizeof(h), n);
    g_rx.have[h.index] = 1;
    if (++g_rx.received == g_rx.chunks) FinishRx();
}

void OnSaveAck(uint8_t from, const uint8_t* payload, size_t len) {
    if (IsJoin() || len < sizeof(SaveAckMsg)) return;
    SaveAckMsg a;
    memcpy(&a, payload, sizeof(a));
    Log("sync: player %u %s transfer %u", from, a.ok ? "received" : "FAILED", a.xfer);
}

void OnTravelRequest(uint8_t from, const uint8_t* payload, size_t len) {
    if (IsJoin() || len < sizeof(TravelRequestMsg)) return;
    TravelRequestMsg m;
    memcpy(&m, payload, sizeof(m));
    m.url[sizeof(m.url) - 1] = 0;
    if (!SaneUrl(m.url)) {
        Log("travel: ignored travel request from player %u: '%s'", from, m.url);
        return;
    }
    if (!g_host.followClientTravel) {
        Log("travel: player %u wants to travel to '%s' (policy deny: ignored; !travel %s to go)", from, m.url, m.url);
        return;
    }
    wchar_t* d = nullptr;
    if (!ReadNextUrl(LevelInfoOf(GLevel()), &d).empty()) {
        Log("travel: player %u travel request '%s' ignored, host already travelling", from, m.url);
        return;
    }
    char why[48];
    sprintf_s(why, "requested by player %u", from);
    HostTravel(m.url, why);
}

// Net mode can change at runtime (main-menu host/join), so it is read every frame.
// Cutscene sync after a join. The joiner loads the host's save and both copies run on from the same
// level time, but the joiner starts later (transfer + load), so a running cutscene plays behind the
// host's. Catch up by game time: run the level faster (LevelInfo.TimeDilation) until its TimeSeconds
// reaches the host's. Everything scripted moves along with it.

float* LevelFloat(const char* name) {
    const uintptr_t li = LevelInfoOf(GLevel());
    if (!li) return nullptr;
    const int off = FindPropertyOffset(reinterpret_cast<void*>(li), name);
    return off > 0 ? reinterpret_cast<float*>(li + off) : nullptr;
}

// Freezes or thaws the local game (LevelInfo.TimeDilation near zero: scripts, physics and AI stop,
// rendering and the network keep running).
void SetFrozen(bool on) {
    if (on == g_selfFrozen) return;
    float* d = LevelFloat("TimeDilation");
    if (!d) return;
    if (on) {
        g_savedDilation = *d > 0.05f ? *d : 1.f;
        *d = 0.0001f;
    } else {
        *d = g_savedDilation;
    }
    g_selfFrozen = on;
    Log("sync: load barrier: game %s", on ? "frozen" : "running");
}

void OnHostClock(uint8_t from, const uint8_t* payload, size_t len) {
    if (!IsJoin() || from != 0 || len < sizeof(HostClockMsg)) return;
    HostClockMsg m;
    memcpy(&m, payload, sizeof(m));
    m.map[sizeof(m.map) - 1] = 0;
    g_clock.hostTime = m.timeSeconds;
    g_clock.hostTimeAtMs = NowMs();
    g_clock.hostMap = m.map;
    g_clock.hostHolding = m.holding != 0;
}

void OnClientLoaded(uint8_t from, const uint8_t* payload, size_t len) {
    if (IsJoin() || len < sizeof(ClientLoadedMsg)) return;
    ClientLoadedMsg m;
    memcpy(&m, payload, sizeof(m));
    m.map[sizeof(m.map) - 1] = 0;
    Log("sync: load barrier: player %u loaded '%s'", from, m.map);
    if (_stricmp(m.map, CurrentMapName().c_str()) == 0) g_bar.loaded.insert(from);
}

void BarrierHostFrame() {
    if (g_bar.armed && g_host.state == HostState::Sending) {
        g_bar.armed = false;
        g_bar.active = Cfg().loadBarrier && GetNetStatus().peers > 0;
        g_bar.startedMs = NowMs();
        g_bar.map = CurrentMapName();
        if (g_bar.active) Log("sync: load barrier: waiting for %u player(s) to load '%s'", GetNetStatus().peers, g_bar.map.c_str());
    }
    if (!g_bar.active) {
        SetFrozen(false);
        return;
    }
    SetFrozen(true);
    const bool all = g_bar.loaded.size() >= GetNetStatus().peers;
    const bool timeout = NowMs() - g_bar.startedMs > 90000;
    if (all || timeout || _stricmp(g_bar.map.c_str(), CurrentMapName().c_str()) != 0) {
        Log("sync: load barrier released (%s, %u/%u loaded, %.1f s)", all ? "everyone loaded" : timeout ? "timed out" : "map changed",
            static_cast<unsigned>(g_bar.loaded.size()), GetNetStatus().peers, (NowMs() - g_bar.startedMs) / 1000.f);
        g_bar.active = false;
        SetFrozen(false);
    }
}

void BarrierClientFrame() {
    // Loaded before the others: hold until the host lets everyone go (its clock says so).
    const bool hold = g_clock.hostHolding && g_clock.hostTimeAtMs && NowMs() - g_clock.hostTimeAtMs < 3000 &&
                      _stricmp(g_clock.hostMap.c_str(), CurrentMapName().c_str()) == 0 && !g_cl.loadIssued &&
                      !g_rx.active && !g_cl.loadDue;
    SetFrozen(hold);
    if (hold) g_clock.startedMs = NowMs();  // catch-up timeout counts from the release
}

void HostClockFrame() {
    static uint64_t last = 0;
    if (NowMs() - last < 500) return;
    last = NowMs();
    float* t = LevelFloat("TimeSeconds");
    if (!t) return;
    HostClockMsg m;
    strncpy_s(m.map, CurrentMapName().c_str(), _TRUNCATE);
    m.timeSeconds = *t;
    m.holding = g_bar.active ? 1 : 0;
    SendMsg(kMsgHostClock, &m, sizeof(m), kToAll);
}

void StopCatchUp(const char* why) {
    if (float* d = LevelFloat("TimeDilation")) *d = 1.f;
    g_clock.active = false;
    Log("sync: cutscene catch-up done (%s)", why);
}

void CatchUpFrame() {
    if (!g_clock.active || g_selfFrozen) return;
    float* t = LevelFloat("TimeSeconds");
    float* dil = LevelFloat("TimeDilation");
    if (!t || !dil) return StopCatchUp("no LevelInfo time");
    if (!g_clock.hostTimeAtMs || _stricmp(g_clock.hostMap.c_str(), CurrentMapName().c_str()) != 0) {
        if (NowMs() - g_clock.startedMs > 10000) StopCatchUp("no host clock for this map");
        return;
    }
    const float host = g_clock.hostTime + (NowMs() - g_clock.hostTimeAtMs) / 1000.f;
    const float gap = host - *t;
    if (NowMs() - g_clock.lastLogMs > 1000) {
        g_clock.lastLogMs = NowMs();
        Log("sync: catch-up: local %.1f host %.1f gap %.2f s dilation %.1f", *t, host, gap, *dil);
    }
    if (gap > 120.f) return StopCatchUp("clocks too far apart; the save did not keep level time");
    if (gap < 0.1f) return StopCatchUp("in step with the host");
    if (NowMs() - g_clock.startedMs > 60000) return StopCatchUp("timed out");
    *dil = gap > 2.f ? g_catchUpRate : 1.f + gap;
}

void SyncFrame(float /*dt*/) {
    PERF_SCOPE("gamesync");
    static bool first = true;
    if (first) {
        first = false;
        CleanupOldSyncDirs();
        MakeDirs(g_syncDir);
    }
    if (!NetOn()) {
        g_cl.wasConnected = false;
        return;
    }
    // Once; the hooks themselves check the mode live. The host needs the SaveGame hook too: it
    // takes the remote-player bodies out of every save (3-Arcadia 12:45: the host's progress saves
    // and Continue brought back the guest's old body as an AI-less Splicer on both copies).
    InstallClientHooks();
    EnsureScriptHooks();
    // Any ServerTravel (the host's own, a script's, an allowed client travel) leaves LevelInfo.NextURL set until the
    // level switches: the level-change gate starts here. The client guard (ClientFrame) clears a refused one first.
    struct ProbeNextUrl {
        ~ProbeNextUrl() {
            wchar_t* d = nullptr;
            const std::wstring next = ReadNextUrl(LevelInfoOf(GLevel()), &d);
            if (!next.empty()) {
                char b[160];
                snprintf(b, sizeof(b), "NextURL '%.120s'", Narrow(next).c_str());
                BeginLevelChange(b);
            }
        }
    } probe;
    if (IsJoin()) {
        ClientFrame();
        ClientIntroFrame();
        BarrierClientFrame();
        CatchUpFrame();
    } else {
        HostFrame();
        BarrierHostFrame();
        HostClockFrame();
    }
}
}  // namespace

bool GameSyncSelfFrozen() { return g_selfFrozen; }

void DrawBarrier(bool) {
    if (!g_selfFrozen) return;
    const char* text = "Waiting for players to load...";
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const ImVec2 sz = ImGui::CalcTextSize(text);
    const ImVec2 c(ImGui::GetIO().DisplaySize.x * 0.5f, ImGui::GetIO().DisplaySize.y * 0.4f);
    dl->AddRectFilled(ImVec2(c.x - sz.x * 0.5f - 16, c.y - 12), ImVec2(c.x + sz.x * 0.5f + 16, c.y + sz.y + 12), IM_COL32(0, 0, 0, 190), 6.f);
    dl->AddText(ImVec2(c.x - sz.x * 0.5f, c.y), IM_COL32(255, 230, 160, 255), text);
}

void InitGameSync() {
    // Always installed: net mode can be switched on later from the main menu. The redirect only
    // affects paths with a BSCoopSync component.
    InstallFileRedirect();
    if (g_syncDir.empty()) return;
    RegisterMsgHandler(kMsgSyncRequest, &OnSyncRequest);
    RegisterMsgHandler(kMsgSaveBegin, &OnSaveBegin);
    RegisterMsgHandler(kMsgSaveChunk, &OnSaveChunk);
    RegisterMsgHandler(kMsgSaveAck, &OnSaveAck);
    RegisterMsgHandler(kMsgTravelRequest, &OnTravelRequest);
    RegisterMsgHandler(kMsgHostClock, &OnHostClock);
    RegisterMsgHandler(kMsgClientLoaded, &OnClientLoaded);
    RegisterMsgHandler(kMsgNewGameIntro, &OnNewGameIntro);
    RegisterMsgHandler(kMsgIntroDone, &OnIntroDone);
    RegisterMsgHandler(kMsgTravelNow, &OnTravelNow);
    RegisterMsgHandler(kMsgSnapRequest, &OnSnapRequest);
    RegisterMsgHandler(kMsgSnapChunk, &OnSnapChunk);
    AddOverlayDrawCallback(&DrawBarrier);
    AddFrameCallback(&SyncFrame);
}

void GuestProgressFlush(const char* why) {
    if (IsNetActive() || g_cl.wasConnected) SaveGuestProgress(why, true);
}

bool HandleGameSyncCommand(const char* line) {
    auto is = [&](const char* c) {
        const size_t n = strlen(c);
        return strncmp(line, c, n) == 0 && (line[n] == 0 || line[n] == ' ');
    };
    const char* arg = strchr(line, ' ');
    arg = arg ? arg + 1 : "";
    if (is("sync") || is("sendsave")) {
        if (g_syncDir.empty()) {
            Log("sync: not active (net off)");
        } else if (IsJoin()) {
            RequestSync(kReasonManual, true);
        } else {
            const uint8_t to = arg[0] ? static_cast<uint8_t>(atoi(arg)) : kToAll;
            Log("sync: manual sync to %s", to == kToAll ? "all players" : arg);
            QueueSync(to, kReasonManual);
        }
        return true;
    }
    if (is("savetest")) {  // host: save into the sync folder without sending (checks the redirect)
        if (IsJoin() || g_syncDir.empty() || g_host.state != HostState::Idle) {
            Log("sync: savetest is for an idle host");
        } else {
            g_host.pending.clear();
            StartHostSave();
        }
        return true;
    }
    if (is("loadsync")) {  // client: load the last received host game again
        if (IsJoin()) {
            DWORD a = GetFileAttributesW(SyncFile().c_str());
            if (a == INVALID_FILE_ATTRIBUTES) Log("sync: no received game at %s", Narrow(SyncFile()).c_str());
            else IssueSyncLoad();
        }
        return true;
    }
    if (is("travel")) {
        if (!arg[0]) {
            Log("travel: usage !travel <map[#label][?TRAVEL]>");
        } else if (IsJoin()) {
            g_cl.travelRequested = false;
            SendTravelRequest(arg);
        } else {
            HostTravel(arg, "debug command");
        }
        return true;
    }
    if (is("travelpolicy")) {
        if (!strcmp(arg, "follow")) g_host.followClientTravel = true;
        else if (!strcmp(arg, "deny")) g_host.followClientTravel = false;
        Log("travel: client travel requests -> %s", g_host.followClientTravel ? "host travels (follow)" : "ignored (deny)");
        return true;
    }
    if (is("syncstatus")) {
        static const char* hs[] = {"idle", "saving", "sending"};
        Log("sync: role=%s dir=%s hostState=%s pending=%u xfer=%u size=%u blockedClientSaves=%d saveHook=%d loadHook=%d "
            "rx=%s %u/%u map='%s' level=%p",
            IsJoin() ? "client" : "host", Narrow(g_syncDir).c_str(), hs[static_cast<int>(g_host.state)],
            static_cast<unsigned>(g_host.pending.size()), g_host.xfer, static_cast<unsigned>(g_host.data.size()),
            g_blockedSaves, g_origSaveGame != nullptr, g_origLoadGame != nullptr, g_rx.active ? "active" : "idle",
            g_rx.received, g_rx.chunks, CurrentMapName().c_str(), reinterpret_cast<void*>(GLevel()));
        return true;
    }
    return false;
}
}  // namespace coop
