#include <algorithm>
#include <climits>
#include <cmath>
// Engine access layer. Offsets/signatures from re/engine_core.md, verified in re/runtime_verified.md
// (build ChangeNumber 29852).
#include "engine.h"

#include <windows.h>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_map>
#include <string>
#include <vector>
#include "steamstats.h"
#include "config.h"
#include "pvp.h"
#include "pvpmodes.h"
#include "log.h"
#include "perf.h"
#include "sigscan.h"
#include "wire_policy.h"

namespace coop {
namespace {
// --- Signatures (re/engine/signatures.json) ---------------------------------------------------
constexpr char kSigGEngine[] = "89 35 ?? ?? ?? ?? 8B 16 FF 75 08 8B CE";            // abs32 @ +2
constexpr char kSigGNames[] = "A1 ?? ?? ?? ?? 8B 76 04 8B 3C 90 A1 ?? ?? ?? ??";      // abs32 @ +1
constexpr char kSigGameEngineTick[] =
    "55 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 81 EC 8C 01 00 00";
constexpr char kSigGObjects[] = "A1 ?? ?? ?? ?? 8B CF 89 3C B0 8B C6 99 89 47 04 89 57 08 E8 ?? ?? ?? ?? 8B 4D F4";  // abs32 @ +1
constexpr char kSigSpawnActor[] = "55 8B EC 83 E4 F8 83 EC 14 53 56 57 8B F9 E8 ?? ?? ?? ??";
constexpr char kSigFarMoveActor[] =
    "53 8B DC 83 EC 08 83 E4 F0 83 C4 04 55 8B 6B 04 89 6C 24 04 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 53 81 EC 38 01 00 00";
constexpr char kSigFindFunction[] =
    "55 8B EC 83 E4 F8 8B 45 08 83 EC 08 8B D4 FF 75 10 89 02 8B 45 0C 89 42 04 E8 ?? ?? ?? ?? 85 C0";
constexpr char kSigFNameLocked[] =
    "55 8B EC 6A FF 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 64 89 25 00 00 00 00 51 A1 ?? ?? ?? ?? 56 89 45 F0 8B F1 83 C0 04 50 FF 15 ?? ?? ?? ?? C7 45 FC 00 00 00 00 8B CE FF 75 10";
constexpr char kSigSetCollision[] = "55 8B EC 83 E4 F8 83 EC 14 53 56 57 8B F9 8B 07";
constexpr char kSigSetPhysics[] = "55 8B EC 83 E4 F8 83 EC 14 53 8A 5D 08";
constexpr char kSigViewportExec[] = "55 8B EC 6A FF 64 A1 00 00 00 00 68 ?? ?? ?? ?? 50 B8 28 18 00 00";

// --- Offsets ------------------------------------------------------------------------------------
constexpr int kTickVtblSlot = 58;             // UGameEngine::Tick
constexpr uintptr_t kEngClient = 0x4C;        // UEngine::Client
constexpr uintptr_t kEngGLevel = 0x118;       // UGameEngine::GLevel
constexpr uintptr_t kCliViewports = 0x44;     // UClient::Viewports.Data (Num @ +0x48)
constexpr uintptr_t kVpExec = 0x44;           // FExec subobject of UViewport
constexpr uintptr_t kPlayerActor = 0x48;      // UPlayer::Actor (APlayerController*)
constexpr uintptr_t kPcPawn = 0x450;          // AController::Pawn
constexpr uintptr_t kPcCheatManager = 0x85C;  // runtime-verified
constexpr uintptr_t kActPhysics = 0x90;
constexpr uintptr_t kActLocation = 0x1D8;
constexpr uintptr_t kActRotation = 0x1E4;
constexpr uintptr_t kActXLevel = 0xFC;
constexpr uintptr_t kLevelVtblSpawnActor = 0x144;
constexpr uintptr_t kLevelVtblFarMoveActor = 0x12C;
// UObject / UField / UStruct / UProperty
constexpr uintptr_t kObjOuter = 0x1C;
constexpr uintptr_t kObjName = 0x28;
constexpr uintptr_t kObjClass = 0x30;
constexpr uintptr_t kStructSuper = 0x40;
constexpr uintptr_t kFieldNext = 0x44;
constexpr uintptr_t kStructChildren = 0x5C;
constexpr uintptr_t kPropOffset = 0x74;

using Tick_t = void(__thiscall*)(void* self, float dt);
using Exec_t = int(__thiscall*)(void* exec, const wchar_t* cmd, void* outputDevice);

uintptr_t* g_pGEngine = nullptr;
uintptr_t g_gnames = 0;
Tick_t g_origTick = nullptr;
uintptr_t g_viewportExecFn = 0;
uintptr_t g_gobjects = 0;
uintptr_t g_spawnActorFn = 0;
uintptr_t g_farMoveActorFn = 0;
uintptr_t g_findFunctionFn = 0, g_fnameLockedFn = 0, g_setCollisionFn = 0, g_setPhysicsFn = 0;

struct FNameRaw { int32_t Index, Number; };
using SpawnActor_t = void*(__thiscall*)(void* level, void* cls, FNameRaw name, FVector loc, FRotator rot, void* tmpl,
                                         int bNoCollisionFail, int bRemoteOwned, void* owner, void* instigator,
                                         int extra0, int extra1);
using FindFunction_t = void*(__thiscall*)(void* obj, FNameRaw name, int global);
using FNameLocked_t = void*(__thiscall*)(FNameRaw* self, const wchar_t* name, int findType, int split);
using ProcessEvent_t = void(__thiscall*)(void* obj, void* func, void* parms, void* result);
using SetCollision_t = void(__thiscall*)(void* actor, int collideActors, int blockActors, int blockPlayers);  // ret 0xC
using SetPhysics_t = void(__thiscall*)(void* actor, int physics, void* movingBase, FVector floorNormal);
using FarMoveActor_t = int(__thiscall*)(void* level, void* actor, FVector dest, int test, int noCheck,
                                         int attachedMove, int exactTest);
std::vector<FrameCallback> g_callbacks;
CommandHandler g_cmdHandler = nullptr;
CRITICAL_SECTION g_cbLock;

// FOutputDevice with the engine's vtable layout: [0] dtor [1] Serialize [2] Flush [3] TearDown [4] ?
struct LogOutputDevice {
    virtual ~LogOutputDevice() = default;
    virtual void Serialize(const wchar_t* text, int /*eventName*/) {
        if (!text) return;
        char utf8[1024];
        int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8, sizeof(utf8), nullptr, nullptr);
        if (n > 0) Log("  console> %s", utf8);
    }
    virtual void Flush() {}
    virtual void TearDown() {}
    virtual int Unknown4(void*, void*) { return 0; }
};
LogOutputDevice g_out;

template <typename T>
bool SafeRead(uintptr_t addr, T& out) {
    __try {
        out = *reinterpret_cast<T*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uintptr_t Ptr(uintptr_t addr) {
    uintptr_t v = 0;
    return (addr >= 0x10000 && SafeRead(addr, v)) ? v : 0;
}

std::string NameFromIndex(int32_t idx) {
    int32_t num = 0;
    if (!g_gnames || idx < 0 || !SafeRead(g_gnames + 4, num) || idx >= num) return "?";
    uintptr_t entry = Ptr(Ptr(g_gnames) + idx * 4);
    if (!entry) return "?";
    char out[128];
    int i = 0;
    for (; i < 127; ++i) {
        wchar_t c = 0;
        if (!SafeRead(entry + 0x10 + i * 2, c) || !c) break;
        out[i] = c < 128 ? static_cast<char>(c) : '?';
    }
    out[i] = 0;
    return out;
}

std::string NameOfAddr(uintptr_t obj) {
    int32_t idx = -1, number = 0;
    if (obj < 0x10000 || !SafeRead(obj + kObjName, idx)) return "?";
    SafeRead(obj + kObjName + 4, number);
    std::string s = NameFromIndex(idx);
    if (number > 0) s += std::to_string(number - 1);  // engine prints Number-1 appended, no separator
    return s;
}

uintptr_t Viewport0() {
    uintptr_t eng = g_pGEngine ? Ptr(reinterpret_cast<uintptr_t>(g_pGEngine)) : 0;
    uintptr_t client = eng ? Ptr(eng + kEngClient) : 0;
    int num = 0;
    if (!client || !SafeRead(client + kCliViewports + 4, num) || num < 1) return 0;
    return Ptr(Ptr(client + kCliViewports));
}

// --- Per-frame work --------------------------------------------------------------------------------
struct Hotkey {
    int vk;
    const wchar_t* cmd;
    bool down = false;
};
Hotkey g_hotkeys[] = {
    {VK_F1, L"fly"}, {VK_F2, L"ghost"}, {VK_F3, L"walk"}, {VK_F4, L"god"},
};

bool GameHasFocus() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

// Cheat hotkeys (testing aid): only with [Testing] CheatHotkeys=1, never while PvP or a match mode (FFA, TDM, Horde)
// is on, and a use marks the run as a test run (achievement and stat writes blocked, steamstats.cpp).
void PollHotkeys() {
    if (!Cfg().cheatHotkeys) return;
    const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool focus = GameHasFocus();
    for (auto& h : g_hotkeys) {
        const bool now = focus && ctrl && (GetAsyncKeyState(h.vk) & 0x8000);
        if (now && !h.down) {
            char narrow[32];
            WideCharToMultiByte(CP_UTF8, 0, h.cmd, -1, narrow, sizeof(narrow), nullptr, nullptr);
            if (PvpEnabled() || PvpModesAnyMode()) {
                Log("hotkey Ctrl+F%d -> '%s' ignored (PvP or a match mode is on)", h.vk - VK_F1 + 1, narrow);
            } else {
                SteamStatsNoteTesting("cheat hotkey");
                Log("hotkey Ctrl+F%d -> '%s'", h.vk - VK_F1 + 1, narrow);
                ExecConsole(h.cmd);
            }
        }
        h.down = now;
    }
}

// Testing aid: each line of <game dir>\coop_cmd_<pid>.txt (this instance only) or coop_cmd.txt (any
// instance) is run as a console command, then the file is deleted. Read only on test setups ([Testing]
// CommandFile=1 or another test flag, see CommandFileAllowed); every use marks the run as a test run.
void PollCommandFileAt(const std::wstring& path);
void PollCommandFile() {
    if (!CommandFileAllowed()) return;  // test setups only (config.h)
    static std::wstring dir;
    if (dir.empty()) {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        dir = exe;
        dir = dir.substr(0, dir.find_last_of(L"\\/"));
    }
    PollCommandFileAt(dir + L"\\coop_cmd_" + std::to_wstring(GetCurrentProcessId()) + L".txt");
    PollCommandFileAt(dir + L"\\coop_cmd.txt");
}

void PollCommandFileAt(const std::wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    char buf[4096] = {};
    DWORD got = 0;
    ReadFile(f, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(f);
    DeleteFileW(path.c_str());
    char* ctx = nullptr;
    for (char* line = strtok_s(buf, "\r\n", &ctx); line; line = strtok_s(nullptr, "\r\n", &ctx)) {
        if (!*line) continue;
        wchar_t wide[512];
        if (!MultiByteToWideChar(CP_UTF8, 0, line, -1, wide, 512)) continue;
        Log("cmdfile -> '%s'", line);
        SteamStatsNoteTesting("debug command file");
        if (line[0] == '!') {
            if (g_cmdHandler) g_cmdHandler(line + 1);
            continue;
        }
        // Shift 39: a typed bathysphere pick runs through the autopilot's metro aid (it sets up the manager the screen's
        // script would; see autopilot.cpp MetroTravel), else it travelled to 'None'.
        if (_strnicmp(line, "SelectBathysphereDestination ", 29) == 0 && g_cmdHandler) {
            char cmd[128];
            snprintf(cmd, sizeof(cmd), "autopilot metro %s", line + 29);
            g_cmdHandler(cmd);
            continue;
        }
        ExecConsole(wide);
        // Shift 39: a console `god` (a toggle) is the tester's choice: the autopilot's god-mode upkeep follows it, so a
        // guest's `god` (off) is no longer switched back on ("!autopilot god off" was needed before).
        if (_stricmp(line, "god") == 0 && g_cmdHandler) {
            const LocalPlayer lp = ReadLocalPlayer();
            const int god = lp.controller ? GetBoolProp(lp.controller, "bGodMode") : -1;
            if (god == 0 || god == 1) {
                char cmd[32];
                snprintf(cmd, sizeof(cmd), "autopilot god %s", god ? "on" : "off");
                Log("cmdfile: console 'god' left god mode %s: autopilot upkeep follows ('%s')", god ? "on" : "off", cmd);
                g_cmdHandler(cmd);
            }
        }
    }
}

void LogIdentityOnce(const LocalPlayer& p) {
    static void* describedPawn = nullptr;
    if (!p.pawn || p.pawn == describedPawn) return;
    describedPawn = p.pawn;
    Log("identify: map=%s pc=%s pawn=%s cheatMgr=%s", CurrentMapName().c_str(), ClassName(p.controller).c_str(),
        ClassName(p.pawn).c_str(), ClassName(p.cheatManager).c_str());
    // Cross-check hard-coded offsets against reflection.
    Log("identify: reflect Location=%#x (hard 0x1D8) Rotation=%#x (hard 0x1E4) Physics=%#x (hard 0x90) "
        "Pawn=%#x (hard 0x450) CheatManager=%#x (hard 0x85C) FOVAngle=%#x EyeHeight=%#x BaseEyeHeight=%#x",
        FindPropertyOffset(p.pawn, "Location"), FindPropertyOffset(p.pawn, "Rotation"),
        FindPropertyOffset(p.pawn, "Physics"), FindPropertyOffset(p.controller, "Pawn"),
        FindPropertyOffset(p.controller, "CheatManager"), FindPropertyOffset(p.controller, "FOVAngle"),
        FindPropertyOffset(p.pawn, "EyeHeight"), FindPropertyOffset(p.pawn, "BaseEyeHeight"));
}

void OnFrame(float dt) {
    static bool firstFrameLogged = false;
    static float sinceCmd = 0.f, sinceLog = 0.f;
    if (!firstFrameLogged) {
        Log("first engine tick received");
        firstFrameLogged = true;
    }
    ScanSnapshotFrame();  // object snapshot for the scans (one step a frame)
    sinceCmd += dt;
    if (sinceCmd >= 0.25f) {
        sinceCmd = 0.f;
        PollCommandFile();
    }
    PollHotkeys();

    sinceLog += dt;
    if (sinceLog >= 5.f) {
        sinceLog = 0.f;
        LocalPlayer p = ReadLocalPlayer();
        LogIdentityOnce(p);
        if (p.pawn)
            Log("player loc=(%.1f, %.1f, %.1f) yaw=%d physics=%u", p.location.X, p.location.Y, p.location.Z,
                p.rotation.Yaw, p.physics);
    }

    EnterCriticalSection(&g_cbLock);
    auto cbs = g_callbacks;
    LeaveCriticalSection(&g_cbLock);
    for (auto cb : cbs) cb(dt);
}

void __fastcall HookTick(void* self, void* /*edx*/, float dt) {
    perf::FrameBegin();  // frame time, hitches, the 10 s perf lines
    __try {
        OnFrame(dt);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        perf::ResetScopes();
        static int reported = 0;
        if (reported++ < 20) Log("exception in OnFrame (code %08lx) - continuing", GetExceptionCode());
    }
    perf::ModEnd();
    g_origTick(self, dt);
    perf::FrameEnd();
}

bool InstallTickHook(uintptr_t engine) {
    auto vtbl = *reinterpret_cast<uintptr_t**>(engine);
    uintptr_t expected = FindPattern(kSigGameEngineTick);
    uintptr_t current = vtbl[kTickVtblSlot];
    if (!expected || current != expected) {
        Log("tick hook ABORTED: vtable slot %d = %p, signature = %p (build mismatch?)", kTickVtblSlot,
            reinterpret_cast<void*>(current), reinterpret_cast<void*>(expected));
        return false;
    }
    g_origTick = reinterpret_cast<Tick_t>(current);
    DWORD old;
    VirtualProtect(&vtbl[kTickVtblSlot], sizeof(uintptr_t), PAGE_READWRITE, &old);
    vtbl[kTickVtblSlot] = reinterpret_cast<uintptr_t>(&HookTick);
    VirtualProtect(&vtbl[kTickVtblSlot], sizeof(uintptr_t), old, &old);
    Log("tick hook installed (UGameEngine::Tick %p)", reinterpret_cast<void*>(current));
    return true;
}

DWORD WINAPI BootstrapThread(LPVOID) {
    uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    int n = 0;
    uintptr_t m = FindPattern(kSigGEngine, &n);
    Log("sig GEngine: %d match(es)", n);
    if (n != 1) return 0;
    g_pGEngine = *reinterpret_cast<uintptr_t**>(m + 2);
    g_gnames = ResolveAbs32(kSigGNames, 1);
    g_gobjects = ResolveAbs32(kSigGObjects, 1);
    g_spawnActorFn = FindPattern(kSigSpawnActor, &n);
    Log("sig ULevel::SpawnActor: %d match(es)", n);
    if (n != 1) g_spawnActorFn = 0;
    g_farMoveActorFn = FindPattern(kSigFarMoveActor, &n);
    Log("sig ULevel::FarMoveActor: %d match(es)", n);
    if (n != 1) g_farMoveActorFn = 0;
    auto unique = [&](const char* pat, const char* label) -> uintptr_t {
        int c = 0;
        uintptr_t a = FindPattern(pat, &c);
        Log("sig %s: %d match(es)", label, c);
        return c == 1 ? a : 0;
    };
    g_findFunctionFn = unique(kSigFindFunction, "UObject::FindFunction");
    g_fnameLockedFn = unique(kSigFNameLocked, "FName::FName_Locked");
    g_setCollisionFn = unique(kSigSetCollision, "AActor::SetCollision");
    g_setPhysicsFn = unique(kSigSetPhysics, "AActor::setPhysics");
    g_viewportExecFn = FindPattern(kSigViewportExec, &n);
    Log("GNames %p, UViewport::Exec rva %#x (%d match)", reinterpret_cast<void*>(g_gnames),
        static_cast<unsigned>(g_viewportExecFn - base), n);

    for (int i = 0; i < 1200; ++i) {  // wait up to 2 min for the engine object
        uintptr_t eng = *g_pGEngine;
        if (eng && *reinterpret_cast<uintptr_t*>(eng)) {
            Sleep(500);  // let Init() finish
            InstallTickHook(eng);
            return 0;
        }
        Sleep(100);
    }
    Log("GEngine never appeared; tick hook not installed");
    return 0;
}
}  // namespace

std::string NameText(int32_t idx) { return NameFromIndex(idx); }

void StartEngineBootstrap() {
    InitializeCriticalSection(&g_cbLock);
    HANDLE t = CreateThread(nullptr, 0, BootstrapThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

void SetCommandHandler(CommandHandler h) { g_cmdHandler = h; }

namespace {
ULONGLONG g_viewLockUntil = 0;
bool WriteViewRotation(const FRotator& r) {
    LocalPlayer p = ReadLocalPlayer();
    if (!p.controller) return false;
    __try {
        *reinterpret_cast<FRotator*>(reinterpret_cast<uintptr_t>(p.controller) + kActRotation) = r;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
}  // namespace

bool SetViewRotationLocked(const FRotator& r, unsigned ms) {
    g_viewLockUntil = GetTickCount64() + ms;
    return WriteViewRotation(r);
}

bool SetViewRotation(const FRotator& r) {
    if (GetTickCount64() < g_viewLockUntil) return false;  // a locked aim (grenade catch click) is pending
    LocalPlayer p = ReadLocalPlayer();
    if (!p.controller) return false;
    __try {
        *reinterpret_cast<FRotator*>(reinterpret_cast<uintptr_t>(p.controller) + kActRotation) = r;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

namespace {
bool g_freezeOn = false;
std::string g_freezeFrom, g_freezeWhy;
void* g_freezePawn = nullptr;
DWORD g_freezeAt = 0, g_freezeNewAt = 0;
std::vector<void (*)()> g_levelChangeHooks;
}  // namespace
void AddLevelChangeHook(void (*fn)()) { g_levelChangeHooks.push_back(fn); }
void BeginLevelChange(const char* why) {
    if (g_freezeOn) return;  // one change at a time; the first reason is logged
    g_freezeOn = true;
    g_freezeFrom = CurrentMapName();
    g_freezePawn = ReadLocalPlayer().pawn;
    g_freezeWhy = why;
    g_freezeAt = GetTickCount();
    g_freezeNewAt = 0;
    Log("level change: begins (%s) on '%s': mod sync stands still until the new level runs", why, g_freezeFrom.c_str());
    for (auto fn : g_levelChangeHooks) fn();
}
void EndLevelChange(const char* why) {
    if (!g_freezeOn) return;
    g_freezeOn = false;
    Log("level change: called off (%s) after %.1f s", why, (GetTickCount() - g_freezeAt) / 1000.f);
}
bool TravelFrozen() {
    if (!g_freezeOn) return false;
    const DWORD now = GetTickCount();
    if (now - g_freezeAt > 45000) {
        g_freezeOn = false;
        Log("level change: gate off after 45 s (timeout, map '%s', %s)", CurrentMapName().c_str(), g_freezeWhy.c_str());
        return false;
    }
    // A new level: another map, or the same map reloaded (a new local pawn).
    const std::string m = CurrentMapName();
    void* pawn = ReadLocalPlayer().pawn;
    const bool changed = pawn && !m.empty() && (_stricmp(m.c_str(), g_freezeFrom.c_str()) != 0 || pawn != g_freezePawn);
    if (!changed) g_freezeNewAt = 0;
    else {
        if (!g_freezeNewAt) g_freezeNewAt = now;
        if (now - g_freezeNewAt > 1000) {
            g_freezeOn = false;
            Log("level change: gate off on '%s' after %.1f s (%s)", m.c_str(), (now - g_freezeAt) / 1000.f, g_freezeWhy.c_str());
            return false;
        }
    }
    return true;
}

void AddFrameCallback(FrameCallback cb) {
    EnterCriticalSection(&g_cbLock);
    g_callbacks.push_back(cb);
    LeaveCriticalSection(&g_cbLock);
}

std::string ObjectName(const void* obj) { return obj ? NameOfAddr(reinterpret_cast<uintptr_t>(obj)) : "null"; }

std::string ClassName(const void* obj) {
    if (!obj) return "null";
    return NameOfAddr(Ptr(reinterpret_cast<uintptr_t>(obj) + kObjClass));
}

int FindPropertyOffset(const void* obj, const char* propertyName) {
    static std::map<std::pair<uintptr_t, std::string>, int> cache;
    uintptr_t cls = obj ? Ptr(reinterpret_cast<uintptr_t>(obj) + kObjClass) : 0;
    if (!cls) return -1;
    // Shift 15 (perf: autopilot scan 60-150 ms): a front cache keyed by (class, caller's string pointer),
    // checked with strcmp, so the common call (a literal name) builds no std::string and does no ordered
    // string-map lookup. Per thread: the slow map below is only touched by the game thread's misses.
    struct Fast {
        const char* ptr;
        std::string text;
        int off;
    };
    struct FastHash {
        size_t operator()(const std::pair<uintptr_t, const char*>& k) const {
            return std::hash<uintptr_t>()(k.first * 31u ^ reinterpret_cast<uintptr_t>(k.second));
        }
    };
    thread_local std::unordered_map<std::pair<uintptr_t, const char*>, Fast, FastHash> fast;
    const auto fk = std::make_pair(cls, propertyName);
    auto fit = fast.find(fk);
    if (fit != fast.end() && fit->second.text == propertyName) return fit->second.off;
    if (fast.size() > 16384) fast.clear();
    auto key = std::make_pair(cls, std::string(propertyName));
    {
        auto it = cache.find(key);
        if (it != cache.end()) {
            fast[fk] = Fast{propertyName, key.second, it->second};
            return it->second;
        }
    }

    int result = -1;
    // Depth guard: a stale actor (memory reused) gave a cyclic super chain and the game thread spun here forever
    // (PvP test 2026-12-22, doors UpdateProximity after a same-map restart).
    int depth = 0;
    for (uintptr_t s = cls; s && result < 0 && depth < 64; s = Ptr(s + kStructSuper), ++depth) {
        int guard = 0;
        for (uintptr_t f = Ptr(s + kStructChildren); f && guard < 4000; f = Ptr(f + kFieldNext), ++guard) {
            if (NameOfAddr(f) != propertyName) continue;
            std::string fc = NameOfAddr(Ptr(f + kObjClass));
            if (fc.size() < 8 || fc.compare(fc.size() - 8, 8, "Property") != 0) continue;
            int off = -1;
            if (SafeRead(f + kPropOffset, off)) result = off;
            break;
        }
    }
    if (result < 0) CapMap(cache, 50000);  // names a peer sent may miss: keep the cache bounded
    cache[key] = result;
    fast[fk] = Fast{propertyName, key.second, result};
    return result;
}

// Every Float/Int/Byte/Bool property of obj whose name contains one of the '|'-separated parts (case-insensitive):
// "Name=value" joined by spaces (test aid: "!pvpmodes stats").
// Research: every ObjectProperty / BoolProperty / NameProperty of obj with its value, plus float/int ones.
std::string DumpAllProps(const void* obj, int maxDepth) {
    std::string out;
    uintptr_t cls = obj ? Ptr(reinterpret_cast<uintptr_t>(obj) + kObjClass) : 0;
    int depth = 0;
    for (uintptr_t sc = cls; sc && depth < maxDepth; sc = Ptr(sc + kStructSuper), ++depth) {
        out += "[" + NameOfAddr(sc) + "] ";
        int guard = 0;
        for (uintptr_t f = Ptr(sc + kStructChildren); f && guard < 4000; f = Ptr(f + kFieldNext), ++guard) {
            const std::string fc = NameOfAddr(Ptr(f + kObjClass));
            int off = -1;
            if (fc.find("Property") == std::string::npos) continue;
            if (!SafeRead(f + kPropOffset, off) || off < 0 || off > 0x4000) continue;
            const uintptr_t at = reinterpret_cast<uintptr_t>(obj) + off;
            const std::string nm = NameOfAddr(f);
            char b[160];
            if (fc == "ObjectProperty" || fc == "ClassProperty") {
                uintptr_t v = 0;
                if (!SafeRead(at, v)) continue;
                snprintf(b, sizeof(b), "%s=%s ", nm.c_str(), v ? NameOfAddr(v).c_str() : "None");
            } else if (fc == "FloatProperty") {
                float v = 0.f;
                if (!SafeRead(at, v)) continue;
                snprintf(b, sizeof(b), "%s=%.1f ", nm.c_str(), v);
            } else if (fc == "IntProperty" || fc == "BoolProperty") {
                int v = 0;
                if (!SafeRead(at, v)) continue;
                snprintf(b, sizeof(b), "%s=%s%d ", nm.c_str(), fc == "BoolProperty" ? "b" : "", v);
            } else if (fc == "ByteProperty") {
                uint8_t v = 0;
                if (!SafeRead(at, v)) continue;
                snprintf(b, sizeof(b), "%s=%u ", nm.c_str(), v);
            } else {
                continue;
            }
            out += b;
        }
    }
    return out;
}

std::string DumpProps(const void* obj, const char* parts) {
    std::string out;
    uintptr_t cls = obj ? Ptr(reinterpret_cast<uintptr_t>(obj) + kObjClass) : 0;
    std::vector<std::string> want;
    for (const char* q = parts; *q;) {
        const char* e = strchr(q, '|');
        std::string w = e ? std::string(q, e) : std::string(q);
        for (auto& c : w) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        want.push_back(w);
        if (!e) break;
        q = e + 1;
    }
    int depth = 0;
    for (uintptr_t sc = cls; sc && depth < 64; sc = Ptr(sc + kStructSuper), ++depth) {
        int guard = 0;
        for (uintptr_t f = Ptr(sc + kStructChildren); f && guard < 4000; f = Ptr(f + kFieldNext), ++guard) {
            const std::string fc = NameOfAddr(Ptr(f + kObjClass));
            if (fc != "FloatProperty" && fc != "IntProperty" && fc != "ByteProperty") continue;
            std::string nm = NameOfAddr(f), low = nm;
            for (auto& c : low) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
            bool hit = false;
            for (auto& w : want) hit |= low.find(w) != std::string::npos;
            if (!hit) continue;
            int off = -1;
            if (!SafeRead(f + kPropOffset, off) || off < 0 || off > 0x4000) continue;
            const uintptr_t at = reinterpret_cast<uintptr_t>(obj) + off;
            char b[96];
            if (fc == "FloatProperty") {
                float v = 0.f;
                if (!SafeRead(at, v)) continue;
                snprintf(b, sizeof(b), "%s=%.1f ", nm.c_str(), v);
            } else if (fc == "IntProperty") {
                int v = 0;
                if (!SafeRead(at, v)) continue;
                snprintf(b, sizeof(b), "%s=%d ", nm.c_str(), v);
            } else {
                uint8_t v = 0;
                if (!SafeRead(at, v)) continue;
                snprintf(b, sizeof(b), "%s=%u ", nm.c_str(), v);
            }
            out += b;
        }
    }
    return out;
}

struct NameKey {
    int32_t index = -1, number = 0;
};
NameKey NameIndexOf(const char* name);
bool NameIndexIs(uintptr_t obj, NameKey k);

namespace {
// Object scan snapshot (defined after IsA below).
bool SnapUsable();
void* FindObjectByPathFast(const std::string& path, const std::string& leaf);
struct WalkTimer {
    const char* what;
    LARGE_INTEGER a;
    explicit WalkTimer(const char* w);
    ~WalkTimer();
};
bool ContainsI(const std::string& hay, const char* needle) {
    std::string a = hay, b = needle;
    for (auto& c : a) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    for (auto& c : b) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return a.find(b) != std::string::npos;
}

template <typename F>
void ForEachClass(F&& fn) {
    if (!g_gobjects) return;
    const NameKey classIdx = NameIndexOf("Class");
    if (classIdx.index < 0) return;
    uintptr_t data = Ptr(g_gobjects);
    int32_t num = 0;
    if (!data || !SafeRead(g_gobjects + 4, num)) return;
    for (int32_t i = 0; i < num; ++i) {
        uintptr_t obj = Ptr(data + i * 4);
        if (!obj) continue;
        if (!NameIndexIs(Ptr(obj + kObjClass), classIdx)) continue;
        if (!fn(obj)) return;
    }
}

// Validates that the level's vtable slot points at the signature-located function.
uintptr_t LevelFn(uintptr_t level, uintptr_t slotOffset, uintptr_t expected) {
    if (!level || !expected) return 0;
    uintptr_t vtbl = Ptr(level);
    uintptr_t fn = vtbl ? Ptr(vtbl + slotOffset) : 0;
    if (fn != expected) {
        Log("level vtable slot %#x = %p, expected %p; refusing", static_cast<unsigned>(slotOffset),
            reinterpret_cast<void*>(fn), reinterpret_cast<void*>(expected));
        return 0;
    }
    return fn;
}

uintptr_t LocalLevel() {
    LocalPlayer p = ReadLocalPlayer();
    return p.pawn ? Ptr(reinterpret_cast<uintptr_t>(p.pawn) + kActXLevel) : 0;
}
}  // namespace

std::string ObjectPath(const void* obj) {
    std::string path;
    uintptr_t o = reinterpret_cast<uintptr_t>(obj);
    for (int depth = 0; o && depth < 8; ++depth) {
        std::string n = NameOfAddr(o);
        path = path.empty() ? n : n + "." + path;
        o = Ptr(o + kObjOuter);
    }
    return path;
}

void* FindObjectByPath(const std::string& path) {
    if (!g_gobjects || path.empty()) return nullptr;
    const uint8_t peer = g_lookupPeer;
    const uint32_t now = peer == 0xFF ? 0 : GetTickCount();
    if (peer != 0xFF && LookupMissBudget().Over(peer, now)) {
        static RejectLog said;
        uint32_t n = 0;
        if (said.Note(peer, now, n)) Log("net: player %u: %u object lookups skipped (too many unknown paths this second)", peer, n);
        return nullptr;
    }
    // Match the object's own name first (cheap), then the full path.
    const size_t dot = path.find_last_of('.');
    const std::string leaf = dot == std::string::npos ? path : path.substr(dot + 1);
    // Audit 2026-12-27: NameOfAddr built a name string for every object (20-50 ms a call, on every remote use, hack,
    // knock and grenade message): the snapshot and a per-FName prefix test now skip the objects whose name cannot be
    // the leaf (same result).
    void* found = FindObjectByPathFast(path, leaf);
    if (!found && peer != 0xFF) LookupMissBudget().Charge(peer, now);
    return found;
}

namespace {
bool SlotsHoldSlow(uintptr_t data, int32_t num, uintptr_t o) {
    for (int32_t i = 0; i < num; ++i)
        if (Ptr(data + i * 4) == o) return true;
    return false;
}
// GObjects slot array holds o (any slot). One guarded pass; a fault anywhere falls back to the per-slot reads.
bool SlotsHold(uintptr_t data, int32_t num, uintptr_t o) {
    if (data < 0x10000) return SlotsHoldSlow(data, num, o);
    __try {
        const uintptr_t* p = reinterpret_cast<const uintptr_t*>(data);
        for (int32_t i = 0; i < num; ++i)
            if (p[i] == o) return true;
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return SlotsHoldSlow(data, num, o);
    }
}
}  // namespace

// A cached pointer is still a live object of this level (4-Recreation -> 5-Hephaestus 16:06: a puppet
// pointer from the old level now held a shader; Destroy/TakeSimpleDamage/SetHidden on it crashed the host).
bool ObjectInGObjects(const void* obj) {
    if (!obj || !g_gobjects) return false;
    uintptr_t data = Ptr(g_gobjects);
    int32_t num = 0;
    if (!data || !SafeRead(g_gobjects + 4, num) || num <= 0) return false;
    const uintptr_t o = reinterpret_cast<uintptr_t>(obj);
    int32_t idx = -1;
    if (SafeRead(o + 4, idx) && idx >= 0 && idx < num && Ptr(data + idx * 4) == o) return true;  // UObject::Index
    // A freed object (its Index slot no longer holds it): every slot compared in one guarded pass (one SEH frame per
    // slot was ~1 ms per stale pointer checked).
    return SlotsHold(data, num, o);
}
ObjStamp StampOf(const void* obj) {
    ObjStamp s;
    const uintptr_t o = reinterpret_cast<uintptr_t>(obj);
    if (!ObjectInGObjects(obj)) return s;
    SafeRead(o + 4, s.index);
    SafeRead(o + kObjName, s.name);
    SafeRead(o + kObjName + 4, s.number);
    SafeRead(o + kObjClass, s.cls);
    return s;
}
bool StampMatches(const void* obj, const ObjStamp& s) {
    if (!obj || s.index < 0 || !g_gobjects) return false;
    const uintptr_t o = reinterpret_cast<uintptr_t>(obj);
    const uintptr_t data = Ptr(g_gobjects);
    int32_t num = 0, idx = -1, name = -1, number = 0;
    uintptr_t cls = 0;
    if (!data || !SafeRead(g_gobjects + 4, num) || s.index >= num) return false;
    if (Ptr(data + s.index * 4) != o) return false;  // the slot was freed or reused
    return SafeRead(o + 4, idx) && idx == s.index && SafeRead(o + kObjName, name) && name == s.name &&
           SafeRead(o + kObjName + 4, number) && number == s.number && SafeRead(o + kObjClass, cls) && cls == s.cls;
}
bool ActorLive(const void* actor) {
    if (!ObjectInGObjects(actor) || !IsA(actor, "Actor")) return false;
    const uintptr_t lvl = LocalLevel();
    if (lvl && Ptr(reinterpret_cast<uintptr_t>(actor) + kActXLevel) != lvl) return false;
    const int offDel = FindPropertyOffset(actor, "bDeleteMe");
    uint32_t bits = 0;
    if (offDel >= 0 && SafeRead(reinterpret_cast<uintptr_t>(actor) + offDel, bits) && (bits & 0x200)) return false;
    return true;
}
// FName index of `name` (case-insensitive, as the engine compares names), cached by the caller's
// string pointer (checked with strcmp). -1: not in the name table (re-checked after 2 s: a package
// loaded later can add it). Comparing indices instead of building strings made the full object scans
// (level clear, unlock-all, bot classes) about an order of magnitude cheaper: they took 50-600 ms on
// the laptop with NameOfAddr per class level.
NameKey NameIndexOf(const char* name) {
    struct Entry {
        std::string text;
        NameKey key;
        DWORD tick;
    };
    static std::mutex lock;
    static std::unordered_map<const char*, Entry> cache;
    std::lock_guard<std::mutex> lk(lock);
    auto it = cache.find(name);
    const DWORD now = GetTickCount();
    // 2026-12-25 (6-Slums, LOADGAME of the level already running): FindObjectsOfClass("ElevatorButton") found 0 objects
    // after the load while the level had 3, so the bathysphere lift picker never saw the ride button 140 uu away. A cached
    // index is checked against the name table again every 2 s (names can be dropped and re-added at another index).
    if (it != cache.end() && it->second.text == name && it->second.key.index >= 0 && now - it->second.tick >= 2000) {
        if (_stricmp(NameFromIndex(it->second.key.index).c_str(), name) == 0) {
            it->second.tick = now;
            return it->second.key;
        }
        static int said = 0;
        if (said++ < 50) Log("names: cached index %d for '%s' now names '%s': looked up again", it->second.key.index, name,
                             NameFromIndex(it->second.key.index).c_str());
    } else if (it != cache.end() && it->second.text == name && (it->second.key.index >= 0 || now - it->second.tick < 2000)) {
        return it->second.key;
    }
    if (cache.size() > 2048) cache.clear();
    wchar_t w[128];
    int i = 0;
    for (; name[i] && i < 127; ++i) w[i] = static_cast<unsigned char>(name[i]);
    w[i] = 0;
    FNameValue v;
    NameKey k;
    if (LookupName(w, v)) {
        k.index = v.index;
        k.number = v.number;
    }
    cache[name] = Entry{name, k, now};
    return k;
}
// Object's FName is exactly this name (index and Number).
bool NameIndexIs(uintptr_t obj, NameKey k) {
    int32_t i = -1, number = 0;
    return obj >= 0x10000 && SafeRead(obj + kObjName, i) && i == k.index && SafeRead(obj + kObjName + 4, number) &&
           number == k.number;
}

bool IsA(const void* obj, const char* className) {
    uintptr_t cls = obj ? Ptr(reinterpret_cast<uintptr_t>(obj) + kObjClass) : 0;
    if (!cls) return false;
    const NameKey want = NameIndexOf(className);
    if (want.index < 0) return false;  // no such name: no class has it
    // Shift 15 (perf): the answer per (class, wanted name), per thread, forgotten every 10 s (a class
    // object freed on a level change and its address reused).
    thread_local std::unordered_map<uint64_t, bool> memo;
    thread_local DWORD memoAt = 0;
    const DWORD now = GetTickCount();
    if (now - memoAt > 10000 || memo.size() > 65536) {
        memo.clear();
        memoAt = now;
    }
    const bool memoOk = want.number >= 0 && want.number < 256 && want.index < (1 << 24);
    const uint64_t mk = (static_cast<uint64_t>(cls) << 32) | (static_cast<uint32_t>(want.index) << 8) | static_cast<uint32_t>(want.number);
    if (memoOk) {
        auto it = memo.find(mk);
        if (it != memo.end()) return it->second;
    }
    bool res = false;
    for (int depth = 0; cls && depth < 32; ++depth) {
        if (NameIndexIs(cls, want)) {
            res = true;
            break;
        }
        cls = Ptr(cls + kStructSuper);
    }
    if (memoOk) memo[mk] = res;
    return res;
}

// ---- object scan snapshot (performance audit 2026-12-27) -----------------------------------------------------------
// A walk of GObjects (~110,000 objects) costs ~5-7 ms (a cache miss per object for its class), FindNearestActors
// ~15-20 ms (an IsA per object), FindObjectByPath 20-50 ms (a name string per object). Real play ran them often: the
// host's grenade watch 20 times a second (perf: grenades max ~18 ms per call, ~1 ms per frame on average), the sister,
// Telekinesis, world, story and door polls every 0.1-30 s, FindObjectByPath / FindLoadedClass on every remote use,
// hack, knock, grenade or enemy adoption message.
// The game thread keeps a snapshot of GObjects (object and FName per slot, slots per class), built in 8192-slot steps
// (one per frame, ~0.5 ms) every 2 s while queries came in the last 10 s, and dropped on a level or local pawn change.
// Answers stay those of a walk:
//   - every slot taken from the snapshot is read again (the object there now and its class);
//   - for a class whose loaded subclasses all derive from Actor, the level's Actors array is walked too (SpawnActor
//     adds every new actor there at once), so an actor spawned since the snapshot is found; for other classes the
//     plain walk runs, unless the caller asked for the snapshot (FindObjectsOfClassCached, polls every few seconds;
//     a snapshot at most 6 s old);
//   - FindObjectByPath and FindLoadedClass walk GObjects when the snapshot finds nothing.
namespace {
constexpr uintptr_t kLevelActors = 0x44;  // ULevel::Actors.Data, ArrayNum at +4 (gamesync.cpp, perf.cpp)
constexpr int kSnapStep = 8192;
DWORD g_gameTid = 0;
struct SnapClass {
    std::vector<int> slots;        // slots of objects of exactly this class, ascending
    std::vector<uint64_t> chain;   // FName (index, number) of the class and each superclass, as NameIndexIs reads them
};
struct ScanSnap {
    std::vector<uintptr_t> objs;  // slot -> object at the time of the build (0: empty)
    std::vector<int32_t> names;   // slot -> its FName index then
    std::unordered_map<uintptr_t, SnapClass> byClass;
    // FName (index, number) of each class object -> those class objects: a class with no object at the time of the
    // build is still known to be an Actor class (Shift 44: the host's grenade watch, 20 calls a second, walked
    // GObjects whenever no projectile was in flight; the sister polls likewise without a sister out)
    std::unordered_map<uint64_t, std::vector<uintptr_t>> classObjs;
    uintptr_t level = 0;
    void* pawn = nullptr;
};
ScanSnap g_snap, g_snapNext;
bool g_snapReady = false;
int g_snapPos = -1;  // next slot of the build in progress (-1: none)
DWORD g_snapAt = 0, g_snapUsedAt = 0;
struct ClassQuery {
    bool actor = false;          // every matching class in the snapshot derives from Actor
    std::vector<int> slots;      // snapshot slots of matching classes, ascending
    std::unordered_map<uintptr_t, bool> memo;  // class -> has the wanted name in its chain
};
std::unordered_map<uint64_t, ClassQuery> g_snapQueries;  // per snapshot, by wanted FName
struct ScanStats {
    uint32_t walks = 0, snapHits = 0, builds = 0;
    double walkMs = 0, walkMax = 0, buildMs = 0, buildMax = 0;
    char walkMaxWhat[48] = "";  // a copy: callers pass temporary strings
};
ScanStats g_scanStats;
double QpcMsPerTick() {
    static double r = 0;
    if (r == 0) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        r = 1000.0 / static_cast<double>(f.QuadPart);
    }
    return r;
}
bool OnGameThread() { return g_gameTid && GetCurrentThreadId() == g_gameTid; }
bool ChainHasName(uintptr_t cls, NameKey want) {
    for (int depth = 0; cls && depth < 32; ++depth) {
        if (NameIndexIs(cls, want)) return true;
        cls = Ptr(cls + kStructSuper);
    }
    return false;
}
uint64_t KeyOf(NameKey k) { return (static_cast<uint64_t>(static_cast<uint32_t>(k.index)) << 32) | static_cast<uint32_t>(k.number); }
// The chain ChainHasName walks, read once per class per snapshot (an unreadable name: index -1, which no query has).
std::vector<uint64_t> ChainKeys(uintptr_t cls) {
    std::vector<uint64_t> out;
    for (int depth = 0; cls && depth < 32; ++depth) {
        int32_t i = -1, number = 0;
        const bool ok = cls >= 0x10000 && SafeRead(cls + kObjName, i) && SafeRead(cls + kObjName + 4, number);
        out.push_back(ok ? KeyOf(NameKey{i, number}) : KeyOf(NameKey{-1, 0}));
        cls = Ptr(cls + kStructSuper);
    }
    return out;
}
bool ChainKeysHave(const std::vector<uint64_t>& chain, NameKey want) {
    const uint64_t k = KeyOf(want);
    for (uint64_t c : chain)
        if (c == k) return true;
    return false;
}
}  // namespace

WalkTimer::WalkTimer(const char* w) : what(w) { QueryPerformanceCounter(&a); }
WalkTimer::~WalkTimer() {
    if (!OnGameThread()) return;
    LARGE_INTEGER b;
    QueryPerformanceCounter(&b);
    const double ms = static_cast<double>(b.QuadPart - a.QuadPart) * QpcMsPerTick();
    ++g_scanStats.walks;
    g_scanStats.walkMs += ms;
    if (ms > g_scanStats.walkMax) {
        g_scanStats.walkMax = ms;
        strncpy_s(g_scanStats.walkMaxWhat, what ? what : "?", _TRUNCATE);
    }
}

namespace {
bool SnapUsable() {
    if (!OnGameThread()) return false;
    g_snapUsedAt = GetTickCount();
    if (!g_snapReady) return false;
    const LocalPlayer p = ReadLocalPlayer();
    return p.pawn && p.pawn == g_snap.pawn && Ptr(reinterpret_cast<uintptr_t>(p.pawn) + kActXLevel) == g_snap.level;
}

ClassQuery& QueryFor(NameKey want) {
    const uint64_t key = KeyOf(want);
    auto it = g_snapQueries.find(key);
    if (it != g_snapQueries.end()) return it->second;
    ClassQuery& q = g_snapQueries[key];
    const NameKey actorKey = NameIndexOf("Actor");
    bool any = false, allActor = actorKey.index >= 0;
    q.memo.reserve(g_snap.byClass.size());
    for (auto& kv : g_snap.byClass) {
        const bool m = ChainKeysHave(kv.second.chain, want);
        q.memo[kv.first] = m;
        if (!m) continue;
        any = true;
        if (allActor && !ChainKeysHave(kv.second.chain, actorKey)) allActor = false;
        q.slots.insert(q.slots.end(), kv.second.slots.begin(), kv.second.slots.end());
    }
    q.actor = any && allActor;
    if (!any && allActor) {
        // No object of the class (or a subclass) at the build: every one now was made since. For an Actor class that
        // is the level's Actors array (SpawnActor adds there at once), which SnapCandidates walks.
        auto c = g_snap.classObjs.find(key);
        if (c != g_snap.classObjs.end() && !c->second.empty()) {
            bool all = true;
            for (uintptr_t co : c->second)
                if (!ChainHasName(co, actorKey)) all = false;
            q.actor = all;
        }
    }
    std::sort(q.slots.begin(), q.slots.end());
    return q;
}

// The objects of class `want` (or a subclass) now in GObjects, ascending by slot, from the snapshot (and for Actor
// classes the level's Actors array). False: the caller walks GObjects (no usable snapshot, or with actorOnly a class
// that is not an Actor class).
bool SnapCandidates(NameKey want, bool actorOnly, std::vector<std::pair<int, uintptr_t>>& out) {
    if (want.index < 0 || !SnapUsable()) return false;
    ClassQuery& q = QueryFor(want);
    if (actorOnly && !q.actor) return false;
    // a non-Actor class answered from the snapshot alone: only from a recent one
    if (!q.actor && GetTickCount() - g_snapAt > 6000) return false;
    const uintptr_t data = Ptr(g_gobjects);
    int32_t num = 0;
    if (!data || !SafeRead(g_gobjects + 4, num) || num <= 0) return false;
    auto match = [&](uintptr_t cls) {
        auto m = q.memo.find(cls);
        if (m != q.memo.end()) return m->second;
        const bool r = ChainHasName(cls, want);
        q.memo[cls] = r;
        return r;
    };
    for (int slot : q.slots) {
        if (slot >= num) continue;
        const uintptr_t o = Ptr(data + static_cast<uintptr_t>(slot) * 4);
        if (!o) continue;
        const uintptr_t cls = Ptr(o + kObjClass);
        if (cls && match(cls)) out.push_back({slot, o});
    }
    if (q.actor) {
        // actors spawned since the snapshot (and any slot it holds under another class now)
        const uintptr_t level = g_snap.level;
        const uintptr_t adata = Ptr(level + kLevelActors);
        int32_t anum = 0;
        if (adata && SafeRead(level + kLevelActors + 4, anum) && anum > 0 && anum < 1000000) {
            for (int32_t i = 0; i < anum; ++i) {
                const uintptr_t a = Ptr(adata + static_cast<uintptr_t>(i) * 4);
                if (!a) continue;
                int32_t idx = -1;
                if (!SafeRead(a + 4, idx) || idx < 0 || idx >= num || Ptr(data + static_cast<uintptr_t>(idx) * 4) != a) continue;
                const uintptr_t cls = Ptr(a + kObjClass);
                if (cls && match(cls)) out.push_back({idx, a});
            }
        }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
    }
    ++g_scanStats.snapHits;
    return true;
}

// NameFromIndex(idx) (as NameOfAddr builds it) is a prefix of leaf; ci: compared case-insensitively. No string built.
bool NamePrefixOf(int32_t idx, const char* leaf, size_t leafLen, bool ci) {
    auto same = [ci](char a, char b) {
        return ci ? tolower(static_cast<unsigned char>(a)) == tolower(static_cast<unsigned char>(b)) : a == b;
    };
    int32_t num = 0;
    const uintptr_t entry = (!g_gnames || idx < 0 || !SafeRead(g_gnames + 4, num) || idx >= num) ? 0 : Ptr(Ptr(g_gnames) + idx * 4);
    if (!entry) return leafLen >= 1 && same(leaf[0], '?');  // NameFromIndex gives "?"
    for (size_t i = 0; i < 127; ++i) {
        wchar_t c = 0;
        if (!SafeRead(entry + 0x10 + i * 2, c) || !c) return true;
        const char ch = c < 128 ? static_cast<char>(c) : '?';
        if (i >= leafLen || !same(leaf[i], ch)) return false;
    }
    return true;
}
// NamePrefixOf memoized per FName index for one leaf.
struct PrefixMemo {
    const std::string& leaf;
    bool ci;
    std::vector<int8_t> memo;
    PrefixMemo(const std::string& l, bool caseInsensitive) : leaf(l), ci(caseInsensitive) {
        int32_t n = 0;
        if (g_gnames && SafeRead(g_gnames + 4, n) && n > 0 && n < 4000000) memo.assign(static_cast<size_t>(n), -1);
    }
    bool ok(int32_t idx) {
        if (idx >= 0 && static_cast<size_t>(idx) < memo.size()) {
            int8_t& m = memo[static_cast<size_t>(idx)];
            if (m < 0) m = NamePrefixOf(idx, leaf.c_str(), leaf.size(), ci) ? 1 : 0;
            return m == 1;
        }
        return NamePrefixOf(idx, leaf.c_str(), leaf.size(), ci);
    }
};
// The object's name contains sub (case-insensitive), as ContainsI(NameOfAddr(obj), sub); memoized per FName index
// for names without a number.
struct NameSubMemo {
    const char* sub;
    std::unordered_map<int32_t, bool> memo;
    explicit NameSubMemo(const char* s) : sub(s && *s ? s : nullptr) {}
    bool ok(uintptr_t obj) {
        if (!sub) return true;
        int32_t idx = -1, number = 0;
        if (obj >= 0x10000 && SafeRead(obj + kObjName, idx) && SafeRead(obj + kObjName + 4, number) && number == 0) {
            auto it = memo.find(idx);
            if (it != memo.end()) return it->second;
            const bool r = ContainsI(NameFromIndex(idx), sub);
            memo[idx] = r;
            return r;
        }
        return ContainsI(NameOfAddr(obj), sub);
    }
};

void* FindObjectByPathFast(const std::string& path, const std::string& leaf) {
    const uintptr_t data = Ptr(g_gobjects);
    int32_t num = 0;
    if (!data || !SafeRead(g_gobjects + 4, num)) return nullptr;
    PrefixMemo pm(leaf, false);
    auto exact = [&](uintptr_t obj) {
        return NameOfAddr(obj) == leaf && ObjectPath(reinterpret_cast<void*>(obj)) == path;
    };
    if (SnapUsable()) {
        int best = INT_MAX;
        uintptr_t bestObj = 0;
        const int n = (std::min)(num, static_cast<int32_t>(g_snap.objs.size()));
        for (int i = 0; i < n; ++i) {
            const uintptr_t o = g_snap.objs[static_cast<size_t>(i)];
            if (!o || !pm.ok(g_snap.names[static_cast<size_t>(i)]) || Ptr(data + static_cast<uintptr_t>(i) * 4) != o) continue;
            if (exact(o)) {
                best = i, bestObj = o;
                break;
            }
        }
        // an actor spawned since the snapshot
        const uintptr_t level = g_snap.level;
        const uintptr_t adata = Ptr(level + kLevelActors);
        int32_t anum = 0;
        if (adata && SafeRead(level + kLevelActors + 4, anum) && anum > 0 && anum < 1000000) {
            for (int32_t i = 0; i < anum; ++i) {
                const uintptr_t a = Ptr(adata + static_cast<uintptr_t>(i) * 4);
                int32_t idx = -1, nm = -1;
                if (!a || !SafeRead(a + 4, idx) || idx < 0 || idx >= best || idx >= num) continue;
                if (!SafeRead(a + kObjName, nm) || !pm.ok(nm) || Ptr(data + static_cast<uintptr_t>(idx) * 4) != a) continue;
                if (exact(a)) best = idx, bestObj = a;
            }
        }
        if (bestObj) return reinterpret_cast<void*>(bestObj);
    }
    WalkTimer t("FindObjectByPath");
    for (int32_t i = 0; i < num; ++i) {
        const uintptr_t obj = Ptr(data + i * 4);
        if (!obj) continue;
        int32_t nm = -1;
        if (obj >= 0x10000 && SafeRead(obj + kObjName, nm) && !pm.ok(nm)) continue;  // its name cannot be the leaf
        if (exact(obj)) return reinterpret_cast<void*>(obj);
    }
    return nullptr;
}
}  // namespace

// One step of the snapshot build (game thread, every frame).
void ScanSnapshotFrame() {
    if (!g_gameTid) g_gameTid = GetCurrentThreadId();
    const DWORD now = GetTickCount();
    const LocalPlayer p = ReadLocalPlayer();
    const uintptr_t lvl = p.pawn ? Ptr(reinterpret_cast<uintptr_t>(p.pawn) + kActXLevel) : 0;
    if (g_snapReady && (p.pawn != g_snap.pawn || lvl != g_snap.level)) {
        g_snapReady = false;  // another level or pawn: queries walk until the new snapshot is built
        g_snapQueries.clear();
    }
    if (g_snapPos >= 0 && (p.pawn != g_snapNext.pawn || lvl != g_snapNext.level)) g_snapPos = -1;
    if (!lvl || !g_gobjects || now - g_snapUsedAt > 10000) return;  // nothing asked for 10 s: no build
    if (g_snapPos < 0) {
        if (g_snapReady && now - g_snapAt < 2000) return;
        g_snapPos = 0;
        g_snapNext.level = lvl;
        g_snapNext.pawn = p.pawn;
        g_snapNext.objs.clear();
        g_snapNext.names.clear();
        g_snapNext.byClass.clear();
        g_snapNext.classObjs.clear();
    }
    PERF_SCOPE("scan-snapshot");
    LARGE_INTEGER a, b;
    QueryPerformanceCounter(&a);
    const uintptr_t data = Ptr(g_gobjects);
    int32_t num = 0;
    if (!data || !SafeRead(g_gobjects + 4, num) || num < 0 || num > 4000000) {
        g_snapPos = -1;
        return;
    }
    const int end = (std::min)(num, g_snapPos + kSnapStep);
    g_snapNext.objs.resize(static_cast<size_t>((std::max)(end, 0)));
    g_snapNext.names.resize(static_cast<size_t>((std::max)(end, 0)));
    uintptr_t lastCls = 0;
    std::vector<int>* lastV = nullptr;
    bool lastIsClass = false;
    const NameKey classKey = NameIndexOf("Class");
    for (int i = g_snapPos; i < end; ++i) {
        const uintptr_t o = Ptr(data + static_cast<uintptr_t>(i) * 4);
        g_snapNext.objs[static_cast<size_t>(i)] = o;
        int32_t nm = -1;
        if (o) SafeRead(o + kObjName, nm);
        g_snapNext.names[static_cast<size_t>(i)] = nm;
        const uintptr_t cls = o ? Ptr(o + kObjClass) : 0;
        if (!cls) continue;
        if (cls != lastCls || !lastV) {
            lastCls = cls;
            auto ins = g_snapNext.byClass.try_emplace(cls);
            if (ins.second) ins.first->second.chain = ChainKeys(cls);
            lastV = &ins.first->second.slots;
            lastIsClass = classKey.index >= 0 && NameIndexIs(cls, classKey);
        }
        lastV->push_back(i);
        int32_t number = 0;
        if (lastIsClass && nm >= 0 && SafeRead(o + kObjName + 4, number))
            g_snapNext.classObjs[KeyOf(NameKey{nm, number})].push_back(o);
    }
    g_snapPos = end;
    if (g_snapPos >= num) {
        std::swap(g_snap, g_snapNext);
        g_snapReady = true;
        g_snapAt = now;
        g_snapPos = -1;
        g_snapQueries.clear();
        ++g_scanStats.builds;
    }
    QueryPerformanceCounter(&b);
    const double ms = static_cast<double>(b.QuadPart - a.QuadPart) * QpcMsPerTick();
    g_scanStats.buildMs += ms;
    if (ms > g_scanStats.buildMax) g_scanStats.buildMax = ms;
}

std::string ScanStatsLine(bool reset) {
    char b[256];
    snprintf(b, sizeof(b), "GObjects walks %u (%.0f ms, slowest %.1f ms %s), snapshot answers %u, snapshot builds %u (%.0f ms, "
             "slowest step %.1f ms)",
             g_scanStats.walks, g_scanStats.walkMs, g_scanStats.walkMax, g_scanStats.walkMaxWhat, g_scanStats.snapHits,
             g_scanStats.builds, g_scanStats.buildMs, g_scanStats.buildMax);
    if (reset) g_scanStats = ScanStats{};
    return b;
}

void* FindFunctionObject(void* obj, const wchar_t* name) {
    if (!obj || !g_findFunctionFn) return nullptr;
    FNameValue n;
    if (!LookupName(name, n)) return nullptr;
    __try {
        return reinterpret_cast<FindFunction_t>(g_findFunctionFn)(obj, FNameRaw{n.index, n.number}, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

std::vector<std::pair<float, void*>> FindNearestActors(const char* className, const FVector& from, size_t max) {
    std::vector<std::pair<float, void*>> out;
    if (!g_gobjects) return out;
    uintptr_t data = Ptr(g_gobjects);
    int32_t num = 0;
    if (!data || !SafeRead(g_gobjects + 4, num)) return out;
    const NameKey want = NameIndexOf(className);
    if (want.index < 0) return out;  // no such name: no class has it (as IsA)
    const NameKey classKey = NameIndexOf("Class"), actorKey = NameIndexOf("Actor");
    auto add = [&](uintptr_t obj) {
        FVector loc{};
        if (!SafeRead(obj + 0x1D8, loc)) return;  // Actor.Location
        const float dx = loc.X - from.X, dy = loc.Y - from.Y, dz = loc.Z - from.Z;
        out.push_back({sqrtf(dx * dx + dy * dy + dz * dz), reinterpret_cast<void*>(obj)});
    };
    // Audit 2026-12-27: an IsA per object (~15-20 ms a call; the host's grenade watch made 20 calls a second). The
    // snapshot gives the same objects in the same order; else one class-chain answer per class in the walk.
    std::vector<std::pair<int, uintptr_t>> cand;
    if (SnapCandidates(want, true, cand)) {
        for (auto& c : cand) {
            const uintptr_t cls = Ptr(c.second + kObjClass);
            if (NameIndexIs(cls, classKey) || !ChainHasName(cls, actorKey)) continue;  // the class object itself; Actors only
            add(c.second);
        }
    } else {
        WalkTimer t(className);
        std::unordered_map<uintptr_t, bool> memo;
        memo.reserve(2048);
        uintptr_t lastCls = 0;
        bool lastRes = false;
        for (int32_t i = 0; i < num; ++i) {
            uintptr_t obj = Ptr(data + i * 4);
            if (!obj) continue;
            const uintptr_t cls = Ptr(obj + kObjClass);
            if (!cls) continue;  // IsA is false without a class
            if (cls != lastCls) {
                auto it = memo.find(cls);
                if (it != memo.end()) {
                    lastRes = it->second;
                } else {
                    lastRes = ChainHasName(cls, want) && !NameIndexIs(cls, classKey) && ChainHasName(cls, actorKey);
                    memo[cls] = lastRes;
                }
                lastCls = cls;
            }
            if (lastRes) add(obj);
        }
    }
    std::sort(out.begin(), out.end(), [](auto& a, auto& b) { return a.first < b.first; });
    if (out.size() > max) out.resize(max);
    return out;
}

uintptr_t ExeBase() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }

uintptr_t ViewportExecAddress() { return g_viewportExecFn; }

std::vector<std::string> FindLoadedClasses(const char* substr, size_t maxResults) {
    std::vector<std::string> out;
    ForEachClass([&](uintptr_t cls) {
        std::string name = NameOfAddr(cls);
        if (ContainsI(name, substr)) out.push_back(NameOfAddr(Ptr(cls + kObjOuter)) + "." + name);
        return out.size() < maxResults;
    });
    return out;
}

void* FindLoadedClass(const char* name) {
    // Audit 2026-12-27: a name string per class object (thousands) per call; callers ask on enemy adoption, grenade
    // mirrors, Horde rounds. Names that cannot be it are skipped by FName first; the snapshot answers first.
    if (!g_gobjects) return nullptr;
    const NameKey classIdx = NameIndexOf("Class");
    if (classIdx.index < 0) return nullptr;
    const std::string want(name);
    PrefixMemo pm(want, true);
    const uintptr_t data = Ptr(g_gobjects);
    int32_t num = 0;
    if (!data || !SafeRead(g_gobjects + 4, num)) return nullptr;
    if (SnapUsable()) {
        const int n = (std::min)(num, static_cast<int32_t>(g_snap.objs.size()));
        for (int i = 0; i < n; ++i) {
            const uintptr_t o = g_snap.objs[static_cast<size_t>(i)];
            if (!o || !pm.ok(g_snap.names[static_cast<size_t>(i)]) || Ptr(data + static_cast<uintptr_t>(i) * 4) != o) continue;
            if (NameIndexIs(Ptr(o + kObjClass), classIdx) && _stricmp(NameOfAddr(o).c_str(), name) == 0) return reinterpret_cast<void*>(o);
        }
    }
    WalkTimer t("FindLoadedClass");
    uintptr_t found = 0;
    ForEachClass([&](uintptr_t cls) {
        int32_t nm = -1;
        if (SafeRead(cls + kObjName, nm) && !pm.ok(nm)) return true;  // its name cannot be it
        if (_stricmp(NameOfAddr(cls).c_str(), name) == 0) {
            found = cls;
            return false;
        }
        return true;
    });
    return reinterpret_cast<void*>(found);
}

void* SpawnActorOfClass(void* cls, const FVector& loc, const FRotator& rot) {
    uintptr_t level = LocalLevel();
    auto fn = reinterpret_cast<SpawnActor_t>(LevelFn(level, kLevelVtblSpawnActor, g_spawnActorFn));
    if (!fn || !cls) return nullptr;
    void* actor = nullptr;
    __try {
        actor = fn(reinterpret_cast<void*>(level), cls, FNameRaw{0, 0}, loc, rot, nullptr, 1, 0, nullptr, nullptr, 0, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("SpawnActor: exception %08lx", GetExceptionCode());
        return nullptr;
    }
    return actor;
}

bool MoveActorTo(void* actor, const FVector& loc, bool noCheck) {
    uintptr_t level = actor ? Ptr(reinterpret_cast<uintptr_t>(actor) + kActXLevel) : 0;
    auto fn = reinterpret_cast<FarMoveActor_t>(LevelFn(level, kLevelVtblFarMoveActor, g_farMoveActorFn));
    if (!fn) return false;
    __try {
        return fn(reinterpret_cast<void*>(level), actor, loc, 0, noCheck ? 1 : 0, 0, 1) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("FarMoveActor: exception %08lx", GetExceptionCode());
        return false;
    }
}

bool SetActorRotation(void* actor, const FRotator& rot) {
    if (!actor) return false;
    __try {
        *reinterpret_cast<FRotator*>(reinterpret_cast<uintptr_t>(actor) + kActRotation) = rot;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static int CallFunctionFilter(EXCEPTION_POINTERS* ep, void** at) {
    *at = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionAddress : nullptr;
    return EXCEPTION_EXECUTE_HANDLER;
}

unsigned g_callFunctionFaults = 0;
unsigned CallFunctionFaults() { return g_callFunctionFaults; }
bool CallFunction(void* obj, const wchar_t* name, void* parms, size_t parmsSize) {
    if (!obj || !g_findFunctionFn || !g_fnameLockedFn) return false;
    void* excAt = nullptr;
    __try {
        FNameRaw fname{0, 0};
        // findType 0 = FNAME_Find: never adds names; an unknown name means no such function.
        reinterpret_cast<FNameLocked_t>(g_fnameLockedFn)(&fname, name, 0, 1);
        if (fname.Index == 0) return false;
        void* func = reinterpret_cast<FindFunction_t>(g_findFunctionFn)(obj, fname, 0);
        if (!func) return false;
        const uint16_t need = *reinterpret_cast<uint16_t*>(reinterpret_cast<uintptr_t>(func) + 0xBA);
        uint8_t local[64] = {};
        void* buf = parms;
        if (!buf) {
            if (need > sizeof(local)) return false;
            buf = local;
        } else if (need > parmsSize) {
            Log("CallFunction %ls: needs %u parm bytes, got %u", name, need, static_cast<unsigned>(parmsSize));
            return false;
        }
        auto vtbl = *reinterpret_cast<uintptr_t**>(obj);
        g_lastCallObj = obj;
        g_lastCallFunc = func;
        reinterpret_cast<ProcessEvent_t>(vtbl[3])(obj, func, buf, nullptr);
        return true;
    } __except (CallFunctionFilter(GetExceptionInformation(), &excAt)) {
        ++g_callFunctionFaults;
        Log("CallFunction %ls on %p: exception %08lx at %p (exe+0x%x)", name, obj, GetExceptionCode(), excAt,
            static_cast<unsigned>(reinterpret_cast<uintptr_t>(excAt) - ExeBase()));
        return false;
    }
}

bool LookupName(const wchar_t* text, FNameValue& out) {
    if (!g_fnameLockedFn || !text) return false;
    __try {
        FNameRaw n{0, 0};
        reinterpret_cast<FNameLocked_t>(g_fnameLockedFn)(&n, text, 0, 1);
        out.index = n.Index;
        out.number = n.Number;
        return n.Index != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The FName table entry at idx (0 if none). An entry is dropped and its slot reused on a LOADGAME (6-Slums 2026-12-25), so a
// cache keyed by index must compare this address too.
uintptr_t NameEntryAddr(int32_t idx) {
    int32_t num = 0;
    if (!g_gnames || idx < 0 || !SafeRead(g_gnames + 4, num) || idx >= num) return 0;
    return Ptr(Ptr(g_gnames) + idx * 4);
}
std::string NameEntryText(const FNameValue& n) {
    if (n.index <= 0) return std::string();
    std::string s = NameFromIndex(n.index);
    return s == "?" ? std::string() : s;
}

int FunctionParmsSize(void* obj, const wchar_t* name) {
    if (!obj || !g_findFunctionFn) return -1;
    FNameValue n;
    if (!LookupName(name, n)) return -1;
    __try {
        void* func = reinterpret_cast<FindFunction_t>(g_findFunctionFn)(obj, FNameRaw{n.index, n.number}, 0);
        return func ? *reinterpret_cast<uint16_t*>(reinterpret_cast<uintptr_t>(func) + 0xBA) : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

bool ActorSetPhysics(void* actor, uint8_t physics) {
    if (!actor || !g_setPhysicsFn) return false;
    __try {
        reinterpret_cast<SetPhysics_t>(g_setPhysicsFn)(actor, physics, nullptr, FVector{0, 0, 1});
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("setPhysics: exception %08lx", GetExceptionCode());
        return false;
    }
}

bool ActorSetCollision(void* actor, bool collideActors, bool blockActors) {
    if (!actor || !g_setCollisionFn) return false;
    __try {
        reinterpret_cast<SetCollision_t>(g_setCollisionFn)(actor, collideActors ? 1 : 0, blockActors ? 1 : 0, blockActors ? 1 : 0);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("SetCollision: exception %08lx", GetExceptionCode());
        return false;
    }
}

std::string CurrentMapName() {
    uintptr_t eng = g_pGEngine ? Ptr(reinterpret_cast<uintptr_t>(g_pGEngine)) : 0;
    uintptr_t level = eng ? Ptr(eng + kEngGLevel) : 0;
    uintptr_t pkg = level ? Ptr(level + kObjOuter) : 0;
    return pkg ? NameOfAddr(pkg) : "";
}

LocalPlayer ReadLocalPlayer() {
    LocalPlayer p;
    uintptr_t vp = Viewport0();
    uintptr_t pc = vp ? Ptr(vp + kPlayerActor) : 0;
    if (!pc) return p;
    uintptr_t pawn = Ptr(pc + kPcPawn);
    p.controller = reinterpret_cast<void*>(pc);
    p.pawn = reinterpret_cast<void*>(pawn);
    p.cheatManager = reinterpret_cast<void*>(Ptr(pc + kPcCheatManager));
    if (pawn) {
        SafeRead(pawn + kActLocation, p.location);
        SafeRead(pawn + kActRotation, p.rotation);
        SafeRead(pawn + kActPhysics, p.physics);
    }
    p.valid = true;
    return p;
}

CameraView ReadCamera() {
    CameraView v;
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn) return v;
    auto pc = reinterpret_cast<uintptr_t>(p.controller);
    auto pawn = reinterpret_cast<uintptr_t>(p.pawn);
    v.location = p.location;
    // Controller rotation is the view rotation in UE2.
    SafeRead(pc + kActRotation, v.rotation);
    int eyeOff = FindPropertyOffset(p.pawn, "EyeHeight");
    float eye = 0.f;
    if (eyeOff > 0 && SafeRead(pawn + eyeOff, eye) && eye > 0.f && eye < 200.f) v.location.Z += eye;
    int fovOff = FindPropertyOffset(p.controller, "FOVAngle");
    float fov = 0.f;
    if (fovOff > 0 && SafeRead(pc + fovOff, fov) && fov > 10.f && fov < 170.f) v.fovDegrees = fov;
    v.valid = true;
    return v;
}

bool ExecConsole(const wchar_t* cmd) {
    if (cmd) {
        // open / start / travel / servertravel / loadgame change the level: the gate goes first (BeginLevelChange)
        static const wchar_t* kChange[] = {L"open ", L"start ", L"travel ", L"servertravel ", L"loadgame "};
        for (const wchar_t* k : kChange)
            if (_wcsnicmp(cmd, k, wcslen(k)) == 0) {
                char b[96];
                snprintf(b, sizeof(b), "console '%.80ls'", cmd);
                BeginLevelChange(b);
                break;
            }
    }
    uintptr_t vp = Viewport0();
    if (!vp) {
        Log("ExecConsole: no viewport");
        return false;
    }
    void* exec = reinterpret_cast<void*>(vp + kVpExec);
    // FExec slot 0 is Exec. The live viewport is a subclass (UWindowsViewport) whose Exec override
    // calls UViewport::Exec first. Accept slot 0 only if it IS UViewport::Exec or directly calls it
    // within its first 0x60 bytes; otherwise refuse rather than call an unknown function.
    auto vtbl = *reinterpret_cast<Exec_t**>(exec);
    Exec_t fn = vtbl[0];
    auto start = reinterpret_cast<const uint8_t*>(fn);
    bool ok = reinterpret_cast<uintptr_t>(fn) == g_viewportExecFn;
    for (int i = 0; !ok && i < 0x60 - 5; ++i) {
        if (start[i] == 0xE8) {
            uintptr_t target =
                reinterpret_cast<uintptr_t>(start + i + 5) + *reinterpret_cast<const int32_t*>(start + i + 1);
            ok = target == g_viewportExecFn;
        }
    }
    if (!ok) {
        Log("ExecConsole: FExec slot 0 (%p) is not (and does not call) UViewport::Exec; refusing", fn);
        return false;
    }
    int handled = 0;
    __try {
        handled = fn(exec, cmd, &g_out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("ExecConsole: exception %08lx", GetExceptionCode());
        return false;
    }
    Log("  exec handled=%d", handled);
    return handled != 0;
}
// ---- class / property introspection, runtime loading ------------------------------------------------
namespace {
uintptr_t FindClassAddr(const char* name) { return reinterpret_cast<uintptr_t>(FindLoadedClass(name)); }

int g_classFlagsOff = -2;  // -2 not searched, -1 not found
int ClassFlagsOffset() {
    if (g_classFlagsOff != -2) return g_classFlagsOff;
    const char* const kAbstract[] = {"Actor", "Pawn", "Info", "Controller"};
    const char* const kConcrete[] = {"AIController", "PlayerStart", "PathNode", "Emitter"};
    std::vector<uintptr_t> abs, con;
    for (auto* n : kAbstract)
        if (uintptr_t c = FindClassAddr(n)) abs.push_back(c);
    for (auto* n : kConcrete)
        if (uintptr_t c = FindClassAddr(n)) con.push_back(c);
    if (abs.size() < 3 || con.size() < 3) {
        static int s_logs = 0;
        if (s_logs++ < 3) Log("class flags: reference classes missing (%u abstract, %u concrete); will retry",
            static_cast<unsigned>(abs.size()), static_cast<unsigned>(con.size()));
        return -1;  // not cached: retry once more classes are loaded
    }
    int found = -1, matches = 0;
    for (int o = 0x60; o < 0x400; o += 4) {
        bool ok = true;
        for (uintptr_t c : abs) {
            uint32_t v = 0;
            if (!SafeRead(c + o, v) || !(v & 1) || v >= 0x10000000u) { ok = false; break; }
        }
        for (uintptr_t c : con) {
            uint32_t v = 0;
            if (!ok || !SafeRead(c + o, v) || (v & 1) || v == 0 || v >= 0x10000000u) { ok = false; break; }
        }
        if (ok) {
            if (found < 0) found = o;
            ++matches;
        }
    }
    uint32_t a = 0, c = 0;
    if (found >= 0) {
        SafeRead(abs[0] + found, a);
        SafeRead(con[0] + found, c);
    }
    Log("class flags: offset %#x (%d candidate offsets; Actor %08x, AIController %08x)", found, matches, a, c);
    g_classFlagsOff = found;
    return found;
}

int g_boolMaskOff = -2;
int BoolMaskOffset() {
    if (g_boolMaskOff != -2) return g_boolMaskOff;
    // A live pawn has both reference bools: Actor.bDeleteMe (0x200) and ShockPawn.bDoNotTakeAnyDamage (0x2).
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn) return -1;
    uintptr_t del = reinterpret_cast<uintptr_t>(FindPropertyObject(lp.pawn, "bDeleteMe"));
    uintptr_t dmg = reinterpret_cast<uintptr_t>(FindPropertyObject(lp.pawn, "bDoNotTakeAnyDamage"));
    if (!del || !dmg) {
        Log("bool props: reference properties not found (%p %p)", reinterpret_cast<void*>(del), reinterpret_cast<void*>(dmg));
        g_boolMaskOff = -1;
        return -1;
    }
    int found = -1;
    for (int o = static_cast<int>(kPropOffset) + 4; o < 0xC0; o += 4) {
        uint32_t a = 0, b = 0;
        if (SafeRead(del + o, a) && SafeRead(dmg + o, b) && a == 0x200 && b == 0x2) {
            found = o;
            break;
        }
    }
    Log("bool props: BitMask offset %#x", found);
    g_boolMaskOff = found;
    return found;
}

int ParamOffsetOf(uintptr_t fn, const char* name) {
    for (uintptr_t f = Ptr(fn + kStructChildren), g = 0; f && g < 64; f = Ptr(f + kFieldNext), ++g) {
        if (NameOfAddr(f) != name) continue;
        int off = -1;
        return SafeRead(f + kPropOffset, off) ? off : -1;
    }
    return -1;
}
}  // namespace

std::vector<std::string> DescribeFunctions(const void* obj, const char* filter) {
    std::vector<std::string> out;
    uintptr_t cls = obj ? Ptr(reinterpret_cast<uintptr_t>(obj) + kObjClass) : 0;
    for (uintptr_t s = cls; s; s = Ptr(s + kStructSuper)) {
        const std::string sname = NameOfAddr(s);
        int guard = 0;
        for (uintptr_t f = Ptr(s + kStructChildren); f && guard < 4000; f = Ptr(f + kFieldNext), ++guard) {
            if (NameOfAddr(Ptr(f + kObjClass)) != "Function") continue;
            const std::string fn = NameOfAddr(f);
            if (filter && *filter && !ContainsI(fn, filter)) continue;
            out.push_back(sname + "." + fn);
        }
    }
    return out;
}

std::vector<std::string> DescribeProperties(const void* obj, const char* filter) {
    std::vector<std::string> out;
    uintptr_t o = reinterpret_cast<uintptr_t>(obj);
    uintptr_t cls = obj ? Ptr(o + kObjClass) : 0;
    const int mo = BoolMaskOffset();
    for (uintptr_t s = cls; s; s = Ptr(s + kStructSuper)) {
        const std::string sname = NameOfAddr(s);
        int guard = 0;
        for (uintptr_t f = Ptr(s + kStructChildren); f && guard < 4000; f = Ptr(f + kFieldNext), ++guard) {
            const std::string fc = NameOfAddr(Ptr(f + kObjClass));
            if (fc.size() < 8 || fc.compare(fc.size() - 8, 8, "Property") != 0) continue;
            const std::string pn = NameOfAddr(f);
            if (filter && *filter && !ContainsI(pn, filter) && !ContainsI(sname, filter)) continue;
            int off = -1;
            if (!SafeRead(f + kPropOffset, off) || off < 0) continue;
            const uintptr_t a = o + off;
            char v[640] = "?";
            if (fc == "BoolProperty") {
                uint32_t m = 0, x = 0;
                if (mo >= 0 && SafeRead(f + mo, m) && SafeRead(a, x)) snprintf(v, sizeof(v), "%d (mask %x)", (x & m) ? 1 : 0, m);
            } else if (fc == "IntProperty") {
                int32_t x = 0;
                if (SafeRead(a, x)) snprintf(v, sizeof(v), "%d", x);
            } else if (fc == "FloatProperty") {
                float x = 0;
                if (SafeRead(a, x)) snprintf(v, sizeof(v), "%g", x);
            } else if (fc == "ByteProperty") {
                uint8_t x = 0;
                if (SafeRead(a, x)) snprintf(v, sizeof(v), "%u", x);
            } else if (fc == "ObjectProperty" || fc == "ClassProperty") {
                uintptr_t x = Ptr(a);
                snprintf(v, sizeof(v), "%s (%s)", x ? NameOfAddr(x).c_str() : "None", x ? NameOfAddr(Ptr(x + kObjClass)).c_str() : "-");
            } else if (fc == "NameProperty") {
                int32_t idx = 0, num = 0;
                SafeRead(a, idx);
                SafeRead(a + 4, num);
                std::string t = NameFromIndex(idx);
                if (num > 0) t += std::to_string(num - 1);
                snprintf(v, sizeof(v), "'%s'", t.c_str());
            } else if (fc == "StrProperty") {
                uintptr_t d = Ptr(a);
                int32_t n = 0;
                SafeRead(a + 4, n);
                std::string t;
                for (int i = 0; d && i < n && i < 160; ++i) {
                    wchar_t c = 0;
                    if (!SafeRead(d + i * 2, c) || !c) break;
                    t += c < 128 ? static_cast<char>(c) : '?';
                }
                snprintf(v, sizeof(v), "\"%s\"", t.c_str());
            } else if (fc == "ArrayProperty") {
                uintptr_t d = Ptr(a);
                int32_t n = 0;
                SafeRead(a + 4, n);
                std::string t;
                for (int i = 0; d && i < n && i < 16; ++i) {
                    uintptr_t e = Ptr(d + i * 4);
                    t += " ";
                    t += e > 0x10000 ? NameOfAddr(e) : std::to_string(e);
                }
                snprintf(v, sizeof(v), "num %d [%s ]", n, t.c_str());
            } else if (fc == "StructProperty") {
                FVector x{};
                SafeRead(a, x);
                snprintf(v, sizeof(v), "{%g %g %g}", x.X, x.Y, x.Z);
            }
            char line[900];
            snprintf(line, sizeof(line), "%s.%s %s @%#x = %s", sname.c_str(), pn.c_str(), fc.c_str(), off, v);
            out.push_back(line);
        }
    }
    return out;
}

int ClassIsAbstract(const void* cls) {
    if (!cls) return -1;
    const int o = ClassFlagsOffset();
    uint32_t v = 0;
    if (o < 0 || !SafeRead(reinterpret_cast<uintptr_t>(cls) + o, v)) return -1;
    return (v & 1) ? 1 : 0;
}

bool ClassDerives(const void* cls, const char* base) {
    uintptr_t c = reinterpret_cast<uintptr_t>(cls);
    for (int d = 0; c && d < 32; ++d) {
        if (NameOfAddr(c) == base) return true;
        c = Ptr(c + kStructSuper);
    }
    return false;
}

void* FindPropertyObject(const void* obj, const char* propertyName) {
    // Cached per (class, name) like FindPropertyOffset: GetBoolProp is called often (autopilot scans).
    static std::map<std::pair<uintptr_t, std::string>, uintptr_t> cache;
    uintptr_t cls = obj ? Ptr(reinterpret_cast<uintptr_t>(obj) + kObjClass) : 0;
    if (!cls) return nullptr;
    auto key = std::make_pair(cls, std::string(propertyName));
    auto it = cache.find(key);
    if (it != cache.end()) return reinterpret_cast<void*>(it->second);
    uintptr_t found = 0;
    for (uintptr_t s = cls; s && !found; s = Ptr(s + kStructSuper)) {
        int guard = 0;
        for (uintptr_t f = Ptr(s + kStructChildren); f && guard < 4000; f = Ptr(f + kFieldNext), ++guard) {
            if (NameOfAddr(f) != propertyName) continue;
            std::string fc = NameOfAddr(Ptr(f + kObjClass));
            if (fc.size() < 8 || fc.compare(fc.size() - 8, 8, "Property") != 0) continue;
            found = f;
            break;
        }
    }
    if (!found) CapMap(cache, 50000);  // names a peer sent may miss: keep the cache bounded
    cache[key] = found;
    return reinterpret_cast<void*>(found);
}

int GetBoolProp(const void* obj, const char* name) {
    const int mo = BoolMaskOffset();
    void* prop = mo >= 0 ? FindPropertyObject(obj, name) : nullptr;
    int off = -1;
    uint32_t mask = 0, v = 0;
    if (!prop || !SafeRead(reinterpret_cast<uintptr_t>(prop) + kPropOffset, off) || off < 0 ||
        !SafeRead(reinterpret_cast<uintptr_t>(prop) + mo, mask) || !mask ||
        !SafeRead(reinterpret_cast<uintptr_t>(obj) + off, v))
        return -1;
    return (v & mask) ? 1 : 0;
}

bool SetBoolProp(void* obj, const char* name, bool on) {
    const int mo = BoolMaskOffset();
    void* prop = mo >= 0 ? FindPropertyObject(obj, name) : nullptr;
    int off = -1;
    uint32_t mask = 0, v = 0;
    if (!prop || !SafeRead(reinterpret_cast<uintptr_t>(prop) + kPropOffset, off) || off < 0 ||
        !SafeRead(reinterpret_cast<uintptr_t>(prop) + mo, mask) || !mask ||
        !SafeRead(reinterpret_cast<uintptr_t>(obj) + off, v))
        return false;
    v = on ? (v | mask) : (v & ~mask);
    __try {
        *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(obj) + off) = v;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void* GetObjectProp(const void* obj, const char* name) {
    const int off = obj ? FindPropertyOffset(obj, name) : -1;
    return off >= 0 ? reinterpret_cast<void*>(Ptr(reinterpret_cast<uintptr_t>(obj) + off)) : nullptr;
}

bool SetObjectProp(void* obj, const char* name, void* v) {
    const int off = obj ? FindPropertyOffset(obj, name) : -1;
    if (off < 0) return false;
    __try {
        *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(obj) + off) = v;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::string GetNameProp(const void* obj, const char* name) {
    const int off = obj ? FindPropertyOffset(obj, name) : -1;
    int32_t idx = 0;
    if (off < 0 || !SafeRead(reinterpret_cast<uintptr_t>(obj) + off, idx) || idx <= 0) return std::string();
    std::string s = NameFromIndex(idx);
    return s == "?" ? std::string() : s;
}

std::string DescribeParams(void* obj, const wchar_t* fn) {
    void* f = obj ? FindFunctionObject(obj, fn) : nullptr;
    if (!f) return "(no such function)";
    std::string out;
    int g = 0;
    for (uintptr_t p = Ptr(reinterpret_cast<uintptr_t>(f) + kStructChildren); p && g < 64; p = Ptr(p + kFieldNext), ++g) {
        int off = -1;
        SafeRead(p + kPropOffset, off);
        uintptr_t cls = Ptr(p + kObjClass);
        out += " " + NameOfAddr(p) + "@" + std::to_string(off) + "(" + (cls ? NameOfAddr(cls) : "?") + ")";
    }
    return out + " size " + std::to_string(FunctionParmsSize(obj, fn));
}

int FunctionParamOffset(void* obj, const wchar_t* fn, const char* param) {
    void* f = FindFunctionObject(obj, fn);
    return f ? ParamOffsetOf(reinterpret_cast<uintptr_t>(f), param) : -1;
}

void* DynamicLoadByPath(void* anyObj, const wchar_t* path, const char* className) {
    void* cls = FindLoadedClass(className);
    void* fn = anyObj ? FindFunctionObject(anyObj, L"DynamicLoadObject") : nullptr;
    const int size = anyObj ? FunctionParmsSize(anyObj, L"DynamicLoadObject") : -1;
    if (!cls || !fn || size <= 0 || size > 64) return nullptr;
    const uintptr_t f = reinterpret_cast<uintptr_t>(fn);
    const int oName = ParamOffsetOf(f, "ObjectName"), oCls = ParamOffsetOf(f, "ObjectClass"),
              oFail = ParamOffsetOf(f, "MayFail"), oRet = ParamOffsetOf(f, "ReturnValue");
    if (oName < 0 || oCls < 0 || oRet < 0 || oRet + 4 > size) return nullptr;
    struct FStr {
        const wchar_t* data;
        int32_t num, max;
    };
    std::wstring buf(path);  // ProcessEvent does not free parameters: our buffer is safe
    FStr s{buf.c_str(), static_cast<int32_t>(buf.size() + 1), static_cast<int32_t>(buf.size() + 1)};
    uint8_t parms[64] = {};
    memcpy(parms + oName, &s, sizeof(s));
    memcpy(parms + oCls, &cls, 4);
    if (oFail >= 0) parms[oFail] = 1;
    void* result = nullptr;
    if (CallFunction(anyObj, L"DynamicLoadObject", parms, sizeof(parms))) memcpy(&result, parms + oRet, 4);
    return result;
}

namespace {
std::vector<void*> ObjectsOfClass(const char* className, const char* nameSubstr, size_t max, bool snapshotOk) {
    std::vector<void*> out;
    if (!g_gobjects) return out;
    uintptr_t data = Ptr(g_gobjects);
    int32_t num = 0;
    if (!data || !SafeRead(g_gobjects + 4, num)) return out;
    // Shift 16 (perf): the wanted name is resolved once and the answer kept per class object for this walk.
    // IsA per object took the NameIndexOf mutex + cache and the thread memo map for each of ~110,000 objects:
    // 20-40 ms per walk, several walks in PickStoryHolder / PickCombatLoot (100-200 ms ap.choose HITCHes).
    const NameKey want = NameIndexOf(className);
    if (want.index < 0) return out;
    // Audit 2026-12-27: the name filter is answered once per FName (it built and lowered a string per object).
    NameSubMemo sub(nameSubstr);
    std::vector<std::pair<int, uintptr_t>> cand;
    if (SnapCandidates(want, !snapshotOk, cand)) {
        for (auto& c : cand) {
            if (out.size() >= max) break;
            if (sub.ok(c.second)) out.push_back(reinterpret_cast<void*>(c.second));
        }
        return out;
    }
    WalkTimer t(className);
    std::unordered_map<uintptr_t, bool> isMemo;
    isMemo.reserve(2048);
    uintptr_t lastCls = 0;
    bool lastRes = false;
    for (int32_t i = 0; i < num && out.size() < max; ++i) {
        uintptr_t obj = Ptr(data + i * 4);
        if (!obj) continue;
        const uintptr_t cls = Ptr(obj + kObjClass);
        if (!cls) continue;
        bool res;
        if (cls == lastCls) {
            res = lastRes;
        } else {
            auto it = isMemo.find(cls);
            if (it != isMemo.end()) {
                res = it->second;
            } else {
                res = false;
                uintptr_t c = cls;
                for (int depth = 0; c && depth < 32; ++depth) {
                    if (NameIndexIs(c, want)) {
                        res = true;
                        break;
                    }
                    c = Ptr(c + kStructSuper);
                }
                isMemo[cls] = res;
            }
            lastCls = cls;
            lastRes = res;
        }
        if (!res) continue;
        if (!sub.ok(obj)) continue;
        out.push_back(reinterpret_cast<void*>(obj));
    }
    return out;
}
}  // namespace
std::vector<void*> FindObjectsOfClass(const char* className, const char* nameSubstr, size_t max) {
    return ObjectsOfClass(className, nameSubstr, max, false);
}
std::vector<void*> FindObjectsOfClassCached(const char* className, const char* nameSubstr, size_t max) {
    return ObjectsOfClass(className, nameSubstr, max, true);
}
// Number of slots in GObjects (perf counts).
int ObjectCount() {
    int32_t num = -1;
    if (!g_gobjects || !SafeRead(g_gobjects + 4, num)) return -1;
    return num;
}
uintptr_t LocalLevelObject() {
    LocalPlayer p = ReadLocalPlayer();
    return p.pawn ? Ptr(reinterpret_cast<uintptr_t>(p.pawn) + kActXLevel) : 0;
}
bool LevelSwapped(uintptr_t& last) {
    const uintptr_t now = LocalLevelObject();
    if (!now) return false;
    if (!last) {
        last = now;
        return false;
    }
    if (now == last) return false;
    last = now;
    return true;
}
int NativeFastTrace(void* actor, const float end[3], const float start[3]) {
    static int state = -2;  // -2 unchecked, -1 bad prologue, 1 ok
    static uintptr_t fn = 0;
    if (state == -2) {
        fn = ExeBase() + 0x55a8b0;
        static const uint8_t want[] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8, 0x83, 0xEC, 0x4C, 0xD9, 0xE8};
        uint8_t got[sizeof(want)] = {};
        bool ok = true;
        __try {
            memcpy(got, reinterpret_cast<const void*>(fn), sizeof(got));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
        }
        state = ok && memcmp(got, want, sizeof(want)) == 0 ? 1 : -1;
        Log("engine: native AActor::FastTrace at exe+0x55a8b0: %s", state == 1 ? "found" : "prologue differs, not used");
    }
    if (state != 1 || !actor || !Ptr(reinterpret_cast<uintptr_t>(actor) + kActXLevel)) return -1;
    using Fn = uint32_t(__thiscall*)(void*, const float*, const float*);
    uint32_t r = 0;
    __try {
        r = reinterpret_cast<Fn>(fn)(actor, end, start);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
    return (r & 0xFF) ? 1 : 0;
}
int NativeLineCheck(void* actor, const float end[3], const float start[3], uint32_t flags, void** hitActor, float hitLoc[3]) {
    if (hitActor) *hitActor = nullptr;
    if (!actor) return -1;
    const float zero[3] = {0.f, 0.f, 0.f};
    if (NativeFastTrace(actor, zero, zero) < 0) return -1;  // the same prologue check gates this path
    const uintptr_t level = Ptr(reinterpret_cast<uintptr_t>(actor) + kActXLevel);
    if (!level) return -1;
    alignas(16) uint8_t hit[0x80] = {};  // FCheckResult: Next, Actor +4, Location +8, Normal +0x14, ... Time +0x24, Item +0x28
    const float one = 1.f;
    memcpy(hit + 0x24, &one, 4);
    const int32_t item = -1;
    memcpy(hit + 0x28, &item, 4);
    float extent[3] = {0.f, 0.f, 0.f};
    using Fn = uint32_t(__thiscall*)(void*, void*, void*, const float*, const float*, uint32_t, const float*, uint32_t);
    __try {
        auto vtbl = *reinterpret_cast<uintptr_t**>(level);
        reinterpret_cast<Fn>(vtbl[0x168 / 4])(reinterpret_cast<void*>(level), hit, actor, end, start, flags, extent, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
    void* a = nullptr;
    memcpy(&a, hit + 4, 4);
    if (hitActor) *hitActor = a;
    if (hitLoc) memcpy(hitLoc, hit + 8, 12);
    return a ? 0 : 1;
}
}  // namespace coop
