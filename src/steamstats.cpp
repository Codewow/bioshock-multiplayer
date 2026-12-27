// Achievement and stat guard (2026-12-24; coordinator, after a test cheat ran 4-Recreation IronyScript, whose
// ActionAwardAchievement 'Irony' reached the real Steam account).
//
// While testing ([Testing] keys on, [Testing] BlockAchievements=1, the autopilot switched on, a debug command
// file used, or any logged CHEAT), no achievement or stat is written to Steam. Players with [Testing] off who
// never use a cheat keep achievements.
//
// How: the game gets ISteamUserStats from steam_api.dll's SteamInternal_FindOrCreateUserInterface (its import).
// That import is hooked in this process (steam_api.dll itself is not touched); for the user-stats interface the
// object gets a private copy of its vtable in which SetStat (both overloads), UpdateAvgRateStat, SetAchievement,
// StoreStats and IndicateAchievementProgress check the guard first: blocked calls are logged and report success.
// Every path that ends in Steam (scripts' ActionAwardAchievement, the AwardAchievementsManager, PlayerStatsManager)
// goes through these methods, so the engine's own award path is covered at the last step.
#include "steamstats.h"

#include <windows.h>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "config.h"
#include "iat_hook.h"
#include "log.h"

namespace coop {
namespace {
using FindIface_t = void*(__cdecl*)(int hUser, const char* version);
FindIface_t g_origFind = nullptr;
volatile LONG g_testing = 0;
const char* volatile g_testingWhy = nullptr;
// Up to 4 wrapped objects (one per interface version the game or this file asks for), each with its own vtable copy.
struct Wrapped {
    void* obj = nullptr;
    void** orig = nullptr;
    void* copy[64] = {};
};
Wrapped g_w[4];
int g_wn = 0;
void* g_statsObj = nullptr;  // the first wrapped object (for the list command)
void** g_vtOrig = nullptr;
void** OrigOf(void* self) {
    for (int i = 0; i < g_wn; ++i)
        if (g_w[i].obj == self) return g_w[i].orig;
    return g_vtOrig;
}
volatile LONG g_blockedCount = 0;

// ISteamUserStats (versions 007-012) vtable slots, MSVC order (overloads reversed in their group).
constexpr int kSetStatA = 3, kSetStatB = 4, kUpdateAvgRate = 5, kSetAchievement = 7, kStoreStats = 10, kIndicateProgress = 13;

bool Blocked() { return g_testing != 0 || Cfg().blockAchievements; }
void NoteBlocked(const char* what, const char* name) {
    const LONG n = InterlockedIncrement(&g_blockedCount);
    if (n <= 200 || n % 100 == 0)
        Log("achievements: BLOCKED %s('%s') (testing: %s) #%ld", what, name ? name : "", g_testingWhy ? g_testingWhy : "[Testing]", n);
}

using Str_t = bool(__thiscall*)(void*, const char*);
using Stat_t = bool(__thiscall*)(void*, const char*, int);
using Avg_t = bool(__thiscall*)(void*, const char*, float, double);
using Store_t = bool(__thiscall*)(void*);
using Prog_t = bool(__thiscall*)(void*, const char*, unsigned, unsigned);

bool __fastcall SetStatA(void* self, void*, const char* name, int v) {
    if (Blocked()) return NoteBlocked("SetStat", name), true;
    return reinterpret_cast<Stat_t>(OrigOf(self)[kSetStatA])(self, name, v);
}
bool __fastcall SetStatB(void* self, void*, const char* name, int v) {
    if (Blocked()) return NoteBlocked("SetStat", name), true;
    return reinterpret_cast<Stat_t>(OrigOf(self)[kSetStatB])(self, name, v);
}
bool __fastcall UpdateAvgRate(void* self, void*, const char* name, float c, double s) {
    if (Blocked()) return NoteBlocked("UpdateAvgRateStat", name), true;
    return reinterpret_cast<Avg_t>(OrigOf(self)[kUpdateAvgRate])(self, name, c, s);
}
bool __fastcall SetAchievement(void* self, void*, const char* name) {
    if (Blocked()) return NoteBlocked("SetAchievement", name), true;
    Log("achievements: SetAchievement('%s') passed to Steam (not testing)", name ? name : "");
    return reinterpret_cast<Str_t>(OrigOf(self)[kSetAchievement])(self, name);
}
bool __fastcall StoreStats(void* self, void*) {
    if (Blocked()) return NoteBlocked("StoreStats", nullptr), true;
    return reinterpret_cast<Store_t>(OrigOf(self)[kStoreStats])(self);
}
bool __fastcall IndicateProgress(void* self, void*, const char* name, unsigned cur, unsigned max) {
    if (Blocked()) return NoteBlocked("IndicateAchievementProgress", name), true;
    return reinterpret_cast<Prog_t>(OrigOf(self)[kIndicateProgress])(self, name, cur, max);
}

void WrapStats(void* obj, int version) {
    if (!obj) return;
    for (int i = 0; i < g_wn; ++i)
        if (g_w[i].obj == obj) return;
    if (g_wn >= 4) return;
    auto vt = *reinterpret_cast<void***>(obj);
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(vt, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return;
    Wrapped& w = g_w[g_wn];
    for (int i = 0; i < 64; ++i) w.copy[i] = vt[i];  // slots past the interface are never called
    w.orig = vt;
    w.obj = obj;
    w.copy[kSetStatA] = reinterpret_cast<void*>(&SetStatA);
    w.copy[kSetStatB] = reinterpret_cast<void*>(&SetStatB);
    w.copy[kUpdateAvgRate] = reinterpret_cast<void*>(&UpdateAvgRate);
    w.copy[kSetAchievement] = reinterpret_cast<void*>(&SetAchievement);
    w.copy[kStoreStats] = reinterpret_cast<void*>(&StoreStats);
    w.copy[kIndicateProgress] = reinterpret_cast<void*>(&IndicateProgress);
    ++g_wn;
    *reinterpret_cast<void***>(obj) = w.copy;
    if (!g_statsObj) g_statsObj = obj, g_vtOrig = vt;
    Log("achievements: ISteamUserStats v%03d (%p) wrapped in-process (blocked while testing; now %s)", version, obj,
        Blocked() ? "blocking" : "passing");
}

void* __cdecl HookFind(int hUser, const char* version) {
    void* r = g_origFind ? g_origFind(hUser, version) : nullptr;
    static int logged = 0;
    if (logged < 40) {
        ++logged;
        Log("achievements: interface request '%s' -> %p", version ? version : "(null)", r);
    }
    static int ownTries = 0;
    if (g_wn == 0 && g_origFind && ownTries < 8) {  // Steam is up; wrap the stats object ourselves (retried per request)
        ++ownTries;
        for (const char* v : {"STEAMUSERSTATS_INTERFACE_VERSION012", "STEAMUSERSTATS_INTERFACE_VERSION011", "STEAMUSERSTATS_INTERFACE_VERSION010"}) {
            void* o = g_origFind(hUser, v);
            Log("achievements: own request '%s' (user %d, after '%s') -> %p", v, hUser, version ? version : "", o);
            if (o) {
                WrapStats(o, atoi(v + 32));
                break;
            }
        }
    }
    const char* pre = "STEAMUSERSTATS_INTERFACE_VERSION";
    if (r && version && strncmp(version, pre, strlen(pre)) == 0) {
        const int v = atoi(version + strlen(pre));
        if (v >= 7 && v <= 12) WrapStats(r, v);
        else Log("achievements: %s not wrapped (unknown layout): achievements are NOT blocked", version);
    }
    return r;
}
}  // namespace

void InstallSteamStatsGuard() {
    const Config& c = Cfg();
    if (c.allowMultipleInstances || c.backgroundInput || c.separateProfile) SteamStatsNoteTesting("[Testing] keys on");
    g_origFind = reinterpret_cast<FindIface_t>(HookIat(GetModuleHandleW(nullptr), "steam_api.dll", "SteamInternal_FindOrCreateUserInterface",
                                                       reinterpret_cast<void*>(&HookFind)));
}

// Debug "achlist": every achievement the account has, with its unlock time (UTC), read through the wrapped interface
// (slots 14 GetNumAchievements, 15 GetAchievementName, 9 GetAchievementAndUnlockTime in versions 010-012).
void SteamStatsListAchievements() {
    if (!g_statsObj || !g_vtOrig) {
        Log("achievements: list: interface not wrapped yet");
        return;
    }
    using Num_t = unsigned(__thiscall*)(void*);
    using Name_t = const char*(__thiscall*)(void*, unsigned);
    using Time_t = bool(__thiscall*)(void*, const char*, bool*, unsigned*);
    const unsigned n = reinterpret_cast<Num_t>(g_vtOrig[14])(g_statsObj);
    int got = 0;
    for (unsigned i = 0; i < n && i < 200; ++i) {
        const char* name = reinterpret_cast<Name_t>(g_vtOrig[15])(g_statsObj, i);
        bool ach = false;
        unsigned t = 0;
        if (!name || !reinterpret_cast<Time_t>(g_vtOrig[9])(g_statsObj, name, &ach, &t) || !ach) continue;
        ++got;
        const time_t tt = static_cast<time_t>(t);
        tm g{};
        gmtime_s(&g, &tt);
        char when[32];
        strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &g);
        Log("achievements: list: '%s' unlocked %s UTC", name, when);
    }
    Log("achievements: list: %d of %u unlocked", got, n);
}

void SteamStatsNoteTesting(const char* why) {
    if (InterlockedExchange(&g_testing, 1) == 0) {
        g_testingWhy = why;
        Log("achievements: testing from now on (%s): achievement and stat writes are blocked for this run", why);
    }
}
}  // namespace coop
