// PvP arena: level clearing, breadcrumb trails, host-chosen spawn points, fast respawn, spawn
// protection. Only for FFA/TDM (pvpmodes.cpp) while the round is in warmup, countdown or match
// ("active"). Horde keeps its AI.
//
// 1. Clearing (every machine, its own copy; enemies are not shared in PvP): every 2 s while active
//    - Script.onMessage is blocked (shared script hook) so triggers, scripted sequences, cinematics
//      and ActionSpawnAI encounters do not start. Already-running latent scripts are not stopped.
//    - every live ShockAI pawn (Splicers, Big Daddies, Little Sisters, turrets, security cameras and
//      bots: all derive from ShockAI) that is not a puppet body or an enemy replica is Destroyed.
//      Destroy often fails silently on pawns (see RemovePuppet in puppets.cpp): if bDeleteMe (0x200)
//      is not set afterwards the pawn is "retired": AI LOD 0, vision off, hidden, no collision,
//      PHYS_None, no damage, moved 60000 uu below its spot.
//    - every SpawnZoneInfo of Level.SpawningManager gets DesiredAggressorCount and
//      DesiredProtectorCount 0-0 and its repopulation bits cleared (restored when the mode is no
//      longer FFA/TDM).
//    - locked, unbroken ShockDoors (the door module's list) are unlocked and held open (replays are
//      suppressed: each machine opens its own doors).
// 2. Breadcrumbs: each machine records its player's position (PHYS_Walking only) every 200 uu moved
//    or every 1 s (if it moved 48 uu), deduplicated on a 100 uu grid, max 6000 per map. Clients send
//    new points to the host (85). Every machine also samples the other players' live positions once
//    a second. The host asks for a resend after its map changes or a match starts (88 kind 2).
// 3. Candidates (host; any machine for !arena spawns): PathNodes, PlayerStarts and Vita-Chamber
//    start coords, kept only if a breadcrumb lies within ArenaCrumbRadius horizontally and 120 uu
//    vertically (no source is trusted on its own: LAN test, a Vita-Chamber start near the world
//    origin on 2-SubBay put the host inside geometry). Points within 300 uu of the origin are
//    dropped. When Actor.FastTrace works (sanity-checked at the player first) each point also
//    needs a floor within 250 uu below, 60 uu of head room and a clear line to its breadcrumb.
//    Too few (ArenaMinSpawns): breadcrumbs themselves, 400 uu apart. None: live player positions.
//    Laptop test (1-Welcome fresh match, traces unusable): no breadcrumbs yet left only player start
//    #0, inside the bathysphere, and the player fell 1040 uu to death twice. Now: nothing within a
//    mover's/bathysphere's area; with traces unusable only floor-backed path nodes (walk reach specs to
//    2+ nodes) and Vita-Chamber exits; while the map has < 40 breadcrumbs those need none; player
//    starts are a last resort. Fall check: a teleport followed within 3 s by a 600 uu drop or a death
//    blacklists the point for the map (89 to the host) and respawns the player elsewhere at once.
// 4. Spawns (host decides; message 87 to the player, 86 = request): the candidate farthest from
//    the nearest enemy (FFA: every other living player; TDM: the other team) plus the spawn points
//    handed to enemies in the last 5 s, random among the best ArenaSpawnTop; points within 150 uu
//    of another recent spawn are avoided. Match start: the host assigns everyone at the countdown;
//    a client without one after 3 s asks. Late joiners in a running match ask once.
//    Teleport: FarMoveActor with collision checks at +10 / +60 uu; if both fail the next-best
//    candidate is tried (never a no-check move into an unverified point).
// 5. Respawn: while active, ShockPlayer.ResurrectionDelay and TeleportEffectTime are shortened
//    (RespawnDelay, RespawnFlyTime) so the vanilla death -> Vita-Chamber sequence takes ~3 s. When
//    the player is alive again, the chamber is released (station.OpenDoor(player), which pops the
//    InResurrectionStation input context; fallback POPINPUTCONTEXT), a spawn is requested and the
//    player is moved there and healed to MaxHealth.
// 6. Spawn protection (SpawnProtection seconds, 0 = off) after every arena teleport. Ends early
//    when the player fires / casts / hits a player (combat.cpp, pvp.cpp). The victim drops PvP hits
//    (pvp.cpp OnHitMsg); attackers skip sending them after the 88 kind 1 notice.
#include "arena.h"
#include "player_cap.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <queue>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>
#include <imgui.h>

#include "config.h"
#include "engine.h"
#include "hud.h"
#include "log.h"
#include "perf.h"
#include "net.h"
#include "overlay.h"
#include "puppets.h"
#include "pvpmodes.h"
#include "rep.h"
#include "scripthook.h"
#include "server.h"
#include "story.h"
#include "pvp.h"
#include "profile.h"
#include "worldsync.h"

namespace coop {
namespace {
// ---- Messages (PvP range 80-95: pvp.cpp 80-84, arena 85-88, pvpmodes 90-91) -------------------
constexpr uint8_t kMsgTrail = 85;     // client -> host: breadcrumbs (TrailHdr + n FVector)
constexpr uint8_t kMsgSpawnReq = 86;  // client -> host: give me a spawn point
constexpr uint8_t kMsgSpawnSet = 87;  // host -> player: go there
constexpr uint8_t kMsgNotice = 88;    // kind 1 player -> all: spawn protection ms (0 = ended);
                                      // kind 2 host -> all: send your whole trail again
constexpr uint8_t kMsgBadSpawn = 89;  // player -> host: that spawn point dropped me (fall check)
constexpr uint8_t kWire = 1;
constexpr int kTrailChunk = 64;

#pragma pack(push, 1)
struct TrailHdr {
    uint8_t ver, n;
    uint16_t reserved;
    uint32_t mapHash;
};
struct SpawnReqMsg {
    uint8_t ver, reason;
    uint16_t seq;
    uint32_t mapHash;
};
struct SpawnSetMsg {
    uint8_t ver, reason, source;
    uint8_t ring;  // players already sent to this point lately (0 = none): stand on ring slot `ring` around it
    uint16_t seq, roundId;
    uint32_t mapHash;
    uint32_t protectMs;
    FVector loc;
    int32_t yaw;
    float enemyDist;  // distance to the nearest enemy when chosen (-1 = no enemy)
};
struct NoticeMsg {
    uint8_t ver, kind, player, pad;
    uint32_t value;
};
struct BadSpawnMsg {
    uint8_t ver, pad[3];
    uint32_t mapHash;
    FVector loc;
};
#pragma pack(pop)
static_assert(sizeof(TrailHdr) + kTrailChunk * sizeof(FVector) < 1000, "trail chunk too big");

enum Reason : uint8_t { kRsNone = 0, kRsMatchStart, kRsRespawn, kRsFallback, kRsLateJoin, kRsManual, kRsCount };
const char* const kReasonName[kRsCount] = {"?", "match start", "respawn", "countdown fallback", "late join", "manual"};
enum Source : uint8_t { kSrcPath = 0, kSrcStart, kSrcVita, kSrcTrail, kSrcLive, kSrcCount };
const char* const kSrcName[kSrcCount] = {"path node", "player start", "vita-chamber", "breadcrumb", "live position"};

// ---- Settings (coop.ini [PvP]) ------------------------------------------------------------------
struct Settings {
    bool clearLevel = true;    // ArenaClearLevel
    bool openDoors = true;     // ArenaOpenDoors
    bool blockScripts = true;  // ArenaBlockScripts
    bool spawns = true;        // ArenaSpawns: host-chosen spawn points + fast respawn
    float crumbRadius = 300.f; // ArenaCrumbRadius
    int minSpawns = 6;         // ArenaMinSpawns
    int spawnTop = 3;          // ArenaSpawnTop
    float protectSec = 3.f;    // SpawnProtection
    float respawnDelay = 2.f;  // RespawnDelay (ShockPlayer.ResurrectionDelay)
    float respawnFly = 1.f;    // RespawnFlyTime (ShockPlayer.TeleportEffectTime)
};
Settings g_set;

float IniFloat(const wchar_t* key, float def, float lo, float hi) {
    wchar_t buf[64];
    wchar_t d[32];
    swprintf_s(d, L"%g", def);
    GetPrivateProfileStringW(L"PvP", key, d, buf, 64, ConfigPath().c_str());
    float v = static_cast<float>(wcstod(buf, nullptr));
    if (!std::isfinite(v)) v = def;
    return v < lo ? lo : v > hi ? hi : v;
}
int IniInt(const wchar_t* key, int def, int lo, int hi) {
    int v = static_cast<int>(GetPrivateProfileIntW(L"PvP", key, def, ConfigPath().c_str()));
    return v < lo ? lo : v > hi ? hi : v;
}
void LoadSettings() {
    g_set.clearLevel = IniInt(L"ArenaClearLevel", 1, 0, 1) != 0;
    g_set.openDoors = IniInt(L"ArenaOpenDoors", 1, 0, 1) != 0;
    g_set.blockScripts = IniInt(L"ArenaBlockScripts", 1, 0, 1) != 0;
    g_set.spawns = IniInt(L"ArenaSpawns", 1, 0, 1) != 0;
    g_set.crumbRadius = IniFloat(L"ArenaCrumbRadius", 300.f, 50.f, 2000.f);
    g_set.minSpawns = IniInt(L"ArenaMinSpawns", 6, 1, 100);
    g_set.spawnTop = IniInt(L"ArenaSpawnTop", 3, 1, 20);
    g_set.protectSec = IniFloat(L"SpawnProtection", 3.f, 0.f, 30.f);
    g_set.respawnDelay = IniFloat(L"RespawnDelay", 2.f, 0.2f, 30.f);
    g_set.respawnFly = IniFloat(L"RespawnFlyTime", 1.f, 0.2f, 30.f);
}
void LogSettings() {
    Log("arena: settings ClearLevel=%d OpenDoors=%d BlockScripts=%d Spawns=%d CrumbRadius=%.0f MinSpawns=%d "
        "SpawnTop=%d SpawnProtection=%.1f RespawnDelay=%.1f RespawnFlyTime=%.1f",
        g_set.clearLevel, g_set.openDoors, g_set.blockScripts, g_set.spawns, g_set.crumbRadius, g_set.minSpawns,
        g_set.spawnTop, g_set.protectSec, g_set.respawnDelay, g_set.respawnFly);
}

// ---- Memory helpers -------------------------------------------------------------------------------
template <typename T>
bool Rd(uintptr_t a, T& out) {
    if (a < 0x10000) return false;
    __try {
        out = *reinterpret_cast<const T*>(a);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
template <typename T>
bool Wr(uintptr_t a, const T& v) {
    if (a < 0x10000) return false;
    __try {
        *reinterpret_cast<T*>(a) = v;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
uintptr_t U(const void* p) { return reinterpret_cast<uintptr_t>(p); }
float FloatProp(void* obj, const char* name, float def) {
    const int off = obj ? FindPropertyOffset(obj, name) : -1;
    float v = def;
    return off >= 0 && Rd(U(obj) + off, v) ? v : def;
}
bool SetFloatProp(void* obj, const char* name, float v) {
    const int off = obj ? FindPropertyOffset(obj, name) : -1;
    return off >= 0 && Wr(U(obj) + off, v);
}
void* PtrProp(void* obj, const char* name) {
    const int off = obj ? FindPropertyOffset(obj, name) : -1;
    void* v = nullptr;
    return off >= 0 && Rd(U(obj) + off, v) ? v : nullptr;
}
float Health(void* pawn) { return FloatProp(pawn, "Health", 0.f); }
FVector ActorLoc(void* a) {
    FVector v{};
    Rd(U(a) + 0x1D8, v);  // Actor.Location
    return v;
}
bool Deleted(void* a) {
    const int off = FindPropertyOffset(a, "bDeleteMe");  // Actor, bit 0x200
    uint32_t v = 0;
    if (off < 0 || !Rd(U(a) + off, v)) return true;
    return (v & 0x200) != 0;
}
bool Finite(const FVector& v) {
    return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z) && fabsf(v.X) < 1e7f && fabsf(v.Y) < 1e7f &&
           fabsf(v.Z) < 1e7f;
}
float Dist2(const FVector& a, const FVector& b) {
    const float dx = a.X - b.X, dy = a.Y - b.Y, dz = a.Z - b.Z;
    return dx * dx + dy * dy + dz * dz;
}
FVector Up(const FVector& v, float z) { return FVector{v.X, v.Y, v.Z + z}; }
bool NearOrigin(const FVector& v) { return fabsf(v.X) < 300.f && fabsf(v.Y) < 300.f && fabsf(v.Z) < 300.f; }
uint32_t MapHash(const std::string& m) {
    uint32_t h = 2166136261u;
    for (char c : m) h = (h ^ static_cast<uint8_t>(tolower(static_cast<unsigned char>(c)))) * 16777619u;
    return h;
}
bool PlayableMap(const std::string& m) { return !m.empty() && _strnicmp(m.c_str(), "Entry", 5) != 0; }
DWORD Remaining(DWORD end) {
    if (!end) return 0;
    const DWORD now = GetTickCount();
    return static_cast<int32_t>(end - now) > 0 ? end - now : 0;
}
int32_t YawTo(const FVector& from, const FVector& to) {
    return static_cast<int32_t>(atan2f(to.Y - from.Y, to.X - from.X) * (32768.f / 3.14159265f)) & 0xFFFF;
}

// ---- State --------------------------------------------------------------------------------------
std::string g_map;
uint32_t g_mapHash = 0;
bool g_wasActive = false;

// Breadcrumbs.
struct Trail {
    std::vector<FVector> pts;
    std::set<int64_t> cells;
    size_t sent = 0;  // local trail: points already sent to the host
    FVector last{};
    bool haveLast = false;
    DWORD lastTick = 0;
};
Trail g_local;                       // this machine's player
std::map<uint8_t, Trail> g_remote;   // other players (received trails + sampled live positions)
bool g_trailsDirty = true;
constexpr size_t kMaxTrail = 6000;

int64_t CellKey(const FVector& v, float cell) {
    const int64_t x = static_cast<int64_t>(floorf(v.X / cell)) & 0x1FFFFF;
    const int64_t y = static_cast<int64_t>(floorf(v.Y / cell)) & 0x1FFFFF;
    const int64_t z = static_cast<int64_t>(floorf(v.Z / cell)) & 0x1FFFFF;
    return (x << 42) | (y << 21) | z;
}
bool AddCrumb(Trail& t, const FVector& v) {
    if (!Finite(v) || t.pts.size() >= kMaxTrail) return false;
    if (!t.cells.insert(CellKey(v, 100.f)).second) return false;
    t.pts.push_back(v);
    g_trailsDirty = true;
    return true;
}

// Candidates.
struct Cand {
    FVector loc;
    int32_t yaw;
    uint8_t src;
    float crumbDist;
};
std::vector<Cand> g_cands;
DWORD g_candsBuilt = 0;
struct Nav {
    FVector loc;
    int32_t yaw;
    uint8_t src;
    bool floor = false;      // PathNode with walk reach specs to 2+ nodes, or a Vita-Chamber exit
    bool nearMover = false;  // inside / next to a mover or bathysphere (LAN test: 1-Welcome start)
    std::string name;
};
std::vector<Nav> g_nav;
// Movers and bathyspheres: their floor is not where the level's PlayerStart expects on a fresh
// "open" (1-Welcome: player start #0 in the bathysphere, fell 1040 uu). Points within `radius`
// horizontally and 2000 uu vertically are never used.
struct MoverArea {
    FVector loc;
    float radius;
};
std::vector<MoverArea> g_movers;
std::vector<FVector> g_badSpawns;  // spawn points that dropped a player this map (fall check)
// Fall check after every arena teleport: dropping > 600 uu below the point or dying within 3 s.
struct FallCheck {
    bool on = false;
    FVector at{};
    DWORD tick = 0;
    uint8_t src = 0;
} g_fall;
constexpr int kSeedCrumbs = 40;  // fewer breadcrumbs than this: floor-backed nodes need none
bool g_navLoaded = false;
std::map<int64_t, int8_t> g_validCache;  // point key -> 1 ok, 0 rejected
int g_traceState = 0;                    // 0 untested, 1 usable, -1 unusable
struct BuildStats {
    int nav = 0, vita = 0, starts = 0, noCrumb = 0, origin = 0, traceRejected = 0, spaced = 0, fromTrail = 0,
        live = 0, mover = 0, bad = 0, noFloor = 0, seeded = 0, lastResort = 0;
    size_t crumbs = 0;
};
BuildStats g_lastBuild;

// Host: recent assignments.
struct Assign {
    uint8_t id;
    FVector loc;
    DWORD tick;
};
std::vector<Assign> g_assigns;
uint16_t g_assignSeq = 0;

// Local spawn / respawn.
void* g_trackedPawn = nullptr;
float g_prevHp = 1.f;
bool g_dead = false;
DWORD g_deathTick = 0;
bool g_havePending = false;
SpawnSetMsg g_pending{};
DWORD g_lastRequest = 0;
uint16_t g_reqSeq = 0;
bool g_spawnedThisMap = false;
uint16_t g_countdownRound = 0xFFFF;
DWORD g_countdownSeen = 0;
bool g_countdownAsked = false;
uint16_t g_assignedRound = 0xFFFF;
bool g_lateAsked = false;
DWORD g_aliveSince = 0;

// Pawn tweaks (fast respawn).
void* g_tweakPawn = nullptr;
float g_origDelay = -1.f, g_origFly = -1.f;
// Maps without any Vita-Chamber (7-BossFight): the vanilla death ends in the "reload or quit" screen.
// During FFA/TDM/Horde the Dying state's Sleep(ResurrectionDelay) is stretched to an hour there and the
// mod revives the player itself (Health, PrepareToResurrect, GotoState None) after the usual delay.
int g_stationCount = -1;           // BaseResurrectionStation actors on this map (-1 not counted yet)
DWORD g_manualReviveAt = 0;        // when to revive the dead local player ourselves (0 = vanilla)
bool g_manualRevived = false;      // the last revive was ours (no chamber to release)
bool g_manualFallbackTried = false;
constexpr float kNoStationDelay = 3600.f;
// Stuck check after an arena teleport: movement keys held for 3 s without moving 50 uu.
struct StuckCheck {
    bool on = false;
    FVector at{}, last{};
    DWORD tick = 0, freeSince = 0, lastSample = 0;
    DWORD heldMs = 0;
} g_stuck;
// Horde: every machine moves its own player out of the level's start spot (bathysphere arrival rooms
// whose bulkhead stays shut) to a floor-backed nav point 1000-4000 uu away, once per map; again when
// the stuck check fires.
bool g_hordePlaced = false, g_hordeMoveDue = false;
DWORD g_hordeArrive = 0;

// Spawn protection.
DWORD g_protectUntil = 0;
// Revived in the Vita-Chamber, not yet moved to the host's spawn point: PvP hits are dropped (16-player FFA test,
// 2026-12-27: a second death inside the chamber, before the spawn teleport, sent the game to its game-over menu).
DWORD g_reviveGuardUntil = 0;
std::map<uint8_t, DWORD> g_otherProtect;

// Clearing.
// Retired actors by address, with their object name: a retired actor can still be destroyed later
// (e.g. by the engine once parked below the level) and its memory reused by a new actor, so a match
// needs the same name too (the 1-Medical log flagged two live bots as "RETIRED" that way, and rep.cpp
// then never replicated them).
std::map<void*, std::string> g_retired;
bool IsRetired(void* a) {
    auto it = g_retired.find(a);
    if (it == g_retired.end()) return false;
    if (ObjectName(a) == it->second) return true;
    g_retired.erase(it);  // the address now belongs to another object
    return false;
}
struct IntRange {
    int32_t lo, hi;
};
struct ZoneSave {
    IntRange agg, prot;
    uint32_t bits;
    int offAgg, offProt, offBits;
};
std::map<void*, ZoneSave> g_zones;
std::set<void*> g_doorsDone;
PerfStat g_sweepPerf;
bool g_openWidened = false;  // unlock-all changed the level: floor-backed nodes need no breadcrumbs
std::set<void*> g_scriptFuncs;
DWORD g_lastSweep = 0, g_lastSlowSweep = 0;
int g_cleanSweeps = 0;
struct ClearStats {
    int destroyed = 0, retired = 0, skippedPuppets = 0, skippedReplicas = 0, corpses = 0, zones = 0,
        doorsUnlocked = 0, doorsBroken = 0, scripts = 0;
    unsigned blocked = 0;
};
ClearStats g_clear;
bool g_blockScriptsNow = false;
int g_removeLogged = 0, g_blockLogged = 0;

// UI.
struct Ui {
    bool active = false;
    DWORD protectUntil = 0;
    bool dead = false;
    DWORD deathTick = 0;
    size_t cands = 0;
};
std::mutex g_uiLock;
Ui g_ui;

// ---- Arena state from pvpmodes --------------------------------------------------------------------
bool Active() { return PvpModesArenaActive() && !ServerModeActive(); }
bool ActiveAny() { return PvpModesArenaActive(); }  // server copy still clears its level / decides spawns
bool Enemies(uint8_t a, uint8_t b) {
    if (a == b) return false;
    const uint8_t ta = PvpModesTeamOf(a), tb = PvpModesTeamOf(b);
    if (ta <= 1 && tb <= 1) return ta != tb;
    return true;
}

// ---- Traces ---------------------------------------------------------------------------------------
// Actor.FastTrace(TraceEnd, optional TraceStart) -> bool (true = no world geometry in between).
bool FastTrace(void* actor, const FVector& end, const FVector& start, bool& clear) {
    {   // PvP test 2026-12-22: the script FastTrace through ProcessEvent never ran; the C++ helper directly.
        const int r = NativeFastTrace(actor, &end.X, &start.X);
        if (r >= 0) {
            clear = r == 1;
            return true;
        }
    }
    if (!actor || FunctionParmsSize(actor, L"FastTrace") != 28) return false;
    uint8_t p[28] = {};
    memcpy(p, &end, 12);
    memcpy(p + 12, &start, 12);
    if (!CallFunction(actor, L"FastTrace", p, sizeof(p))) return false;
    uint32_t r = 0;
    memcpy(&r, p + 24, 4);
    clear = (r & 1) != 0;
    return true;
}
void* TraceActor() {
    LocalPlayer lp = ReadLocalPlayer();
    return lp.pawn;
}
// Checks once per map that FastTrace behaves (clear upwards a little, blocked by the floor).
bool TracesUsable() {
    if (g_traceState) return g_traceState > 0;
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn || lp.physics != 2) return false;  // test from a standing player only
    bool up = false, down = true;
    const bool a = FastTrace(lp.pawn, Up(lp.location, 30.f), lp.location, up);
    const bool b = FastTrace(lp.pawn, Up(lp.location, -4000.f), lp.location, down);
    g_traceState = (a && b && up && !down) ? 1 : -1;
    Log("arena: FastTrace check (parms %d): call %d/%d, up clear %d, down clear %d -> %s",
        FunctionParmsSize(lp.pawn, L"FastTrace"), a, b, up, down,
        g_traceState > 0 ? "using traces to validate spawn points" : "NOT usable: breadcrumb distance only");
    return g_traceState > 0;
}
// Floor below, head room above, line of sight to the breadcrumb that vouches for it.
bool ValidPoint(const FVector& p, const FVector& crumb) {
    const int64_t key = CellKey(p, 16.f);
    auto it = g_validCache.find(key);
    if (it != g_validCache.end()) return it->second > 0;
    void* a = TraceActor();
    bool ok = true, clear = false;
    if (FastTrace(a, Up(p, -250.f), p, clear) && clear) ok = false;              // no floor
    if (ok && FastTrace(a, Up(p, 60.f), p, clear) && !clear) ok = false;         // no head room
    if (ok && FastTrace(a, crumb, Up(p, 20.f), clear) && !clear) ok = false;     // walled off
    g_validCache[key] = ok ? 1 : 0;
    return ok;
}

// ---- Breadcrumbs ----------------------------------------------------------------------------------
void RecordLocal(const LocalPlayer& lp, DWORD now) {
    if (!lp.pawn || ServerModeActive() || lp.physics != 2 || Health(lp.pawn) <= 0.f || !Finite(lp.location)) return;
    Trail& t = g_local;
    const float d2 = t.haveLast ? Dist2(lp.location, t.last) : 1e30f;
    if (d2 >= 200.f * 200.f || (now - t.lastTick >= 1000 && d2 >= 48.f * 48.f)) {
        AddCrumb(t, lp.location);
        t.last = lp.location;
        t.haveLast = true;
        t.lastTick = now;
    }
}
void SampleRemotes(const std::string& map) {
    for (auto& r : RemotePlayers()) {
        if (r.map != map || (r.flags & kPlayerDead) || r.physics != 2 || r.ageMs > 1000) continue;
        AddCrumb(g_remote[r.id], r.location);
    }
}
void SendTrail() {
    if (!IsNetActive() || IsHost() || !PvpModesArenaMode()) return;
    for (int msgs = 0; msgs < 4 && g_local.sent < g_local.pts.size(); ++msgs) {
        const size_t n = (std::min)(static_cast<size_t>(kTrailChunk), g_local.pts.size() - g_local.sent);
        uint8_t buf[sizeof(TrailHdr) + kTrailChunk * sizeof(FVector)];
        TrailHdr h{kWire, static_cast<uint8_t>(n), 0, g_mapHash};
        memcpy(buf, &h, sizeof(h));
        memcpy(buf + sizeof(h), &g_local.pts[g_local.sent], n * sizeof(FVector));
        SendMsg(kMsgTrail, buf, sizeof(h) + n * sizeof(FVector), kToHost, true);
        g_local.sent += n;
    }
}
size_t CrumbCount() {
    size_t n = g_local.pts.size();
    for (auto& [id, t] : g_remote) n += t.pts.size();
    return n;
}

// ---- Candidates -----------------------------------------------------------------------------------
bool NearMover(const FVector& p) {
    for (auto& m : g_movers) {
        const float dx = p.X - m.loc.X, dy = p.Y - m.loc.Y;
        if (dx * dx + dy * dy < m.radius * m.radius && fabsf(p.Z - m.loc.Z) < 2000.f) return true;
    }
    return false;
}
// ---- Per-map overrides: <game dir>\arena_maps.ini, one [<map>] section per map (user 2026-12-22: "each map is going
// to need specific overrides and bypasses"; data, not code). Read at arena setup and on !arena reload. Keys:
//   Open=name,...        actors (object name or Label) opened and held (OpenAndHold/Open), panels passable
//   Remove=name,...      actors hidden + no collision (blockers, debris, hatches)
//   NoCollide=name,...   actors without collision (still visible)
//   Skip=name,...        doors/movers the open-map pass leaves alone
//   MeltIce=0|1          pre-melt meltable ice at match start (default: keep, bots melt it)
//   NoSpawn=x y z r;...  spheres where no spawn point is used (stuck spots, pits)
//   Spawns=x y z;...     extra spawn points
//   BaseA=x y z, BaseB=x y z   TDM team bases (both or neither)
//   KillZ=z              below this height a player is respawned (out of bounds)
//   Modes=ffa,tdm,horde  recommended modes; MinPlayers/MaxPlayers (logged at setup)
//   Notes=...            free text (audit findings)
struct MapRules {
    std::string map;
    std::vector<std::string> open, remove, noCollide, skip;
    int meltIce = -1;
    std::vector<std::pair<FVector, float>> noSpawn;
    std::vector<FVector> spawns;
    bool haveBases = false;
    FVector baseA{}, baseB{};
    float killZ = -1e9f;
    std::string modes, notes;
    int minPlayers = 0, maxPlayers = 0;
} g_rules;
std::vector<std::string> SplitList(const std::string& v, char sep) {
    std::vector<std::string> out;
    size_t a = 0;
    while (a <= v.size()) {
        size_t b = v.find(sep, a);
        if (b == std::string::npos) b = v.size();
        std::string t = v.substr(a, b - a);
        while (!t.empty() && (t.front() == ' ' || t.front() == '\t')) t.erase(t.begin());
        while (!t.empty() && (t.back() == ' ' || t.back() == '\t' || t.back() == '\r')) t.pop_back();
        if (!t.empty()) out.push_back(t);
        a = b + 1;
    }
    return out;
}
std::wstring MapRulesPath() {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring dir(path);
    return dir.substr(0, dir.find_last_of(L"\\/")) + L"\\arena_maps.ini";
}
void LoadMapRules(const std::string& map, bool force) {
    if (!force && g_rules.map == map) return;
    g_rules = MapRules{};
    g_rules.map = map;
    const std::wstring ini = MapRulesPath(), sec(map.begin(), map.end());
    auto get = [&](const wchar_t* key) {
        wchar_t b[4096] = {};
        GetPrivateProfileStringW(sec.c_str(), key, L"", b, 4096, ini.c_str());
        std::string o;
        for (wchar_t* c = b; *c; ++c) o += static_cast<char>(*c < 128 ? *c : '?');
        return o;
    };
    g_rules.open = SplitList(get(L"Open"), ',');
    g_rules.remove = SplitList(get(L"Remove"), ',');
    g_rules.noCollide = SplitList(get(L"NoCollide"), ',');
    g_rules.skip = SplitList(get(L"Skip"), ',');
    const std::string mi = get(L"MeltIce");
    if (!mi.empty()) g_rules.meltIce = atoi(mi.c_str());
    for (auto& t : SplitList(get(L"NoSpawn"), ';')) {
        FVector v{};
        float r = 300.f;
        if (sscanf_s(t.c_str(), "%f %f %f %f", &v.X, &v.Y, &v.Z, &r) >= 3) g_rules.noSpawn.push_back({v, r});
    }
    for (auto& t : SplitList(get(L"Spawns"), ';')) {
        FVector v{};
        if (sscanf_s(t.c_str(), "%f %f %f", &v.X, &v.Y, &v.Z) == 3) g_rules.spawns.push_back(v);
    }
    const std::string a = get(L"BaseA"), b = get(L"BaseB");
    g_rules.haveBases = sscanf_s(a.c_str(), "%f %f %f", &g_rules.baseA.X, &g_rules.baseA.Y, &g_rules.baseA.Z) == 3 &&
                        sscanf_s(b.c_str(), "%f %f %f", &g_rules.baseB.X, &g_rules.baseB.Y, &g_rules.baseB.Z) == 3;
    const std::string kz = get(L"KillZ");
    if (!kz.empty()) g_rules.killZ = static_cast<float>(atof(kz.c_str()));
    g_rules.modes = get(L"Modes");
    g_rules.notes = get(L"Notes");
    g_rules.minPlayers = atoi(get(L"MinPlayers").c_str());
    g_rules.maxPlayers = atoi(get(L"MaxPlayers").c_str());
    Log("arena: map rules for '%s' (arena_maps.ini): open %u, remove %u, no-collide %u, skip %u, melt ice %d, no-spawn %u, "
        "extra spawns %u, bases %s, kill z %s, modes '%s', players %d-%d%s%s",
        map.c_str(), static_cast<unsigned>(g_rules.open.size()), static_cast<unsigned>(g_rules.remove.size()),
        static_cast<unsigned>(g_rules.noCollide.size()), static_cast<unsigned>(g_rules.skip.size()), g_rules.meltIce,
        static_cast<unsigned>(g_rules.noSpawn.size()), static_cast<unsigned>(g_rules.spawns.size()), g_rules.haveBases ? "set" : "auto",
        g_rules.killZ > -1e8f ? std::to_string(static_cast<int>(g_rules.killZ)).c_str() : "-", g_rules.modes.c_str(), g_rules.minPlayers,
        g_rules.maxPlayers, g_rules.notes.empty() ? "" : "; notes: ", g_rules.notes.c_str());
}
bool RuleNameMatch(const std::vector<std::string>& list, void* a) {
    if (list.empty() || !a) return false;
    const std::string n = ObjectName(a), l = GetNameProp(a, "Label");
    for (auto& x : list)
        if (_stricmp(x.c_str(), n.c_str()) == 0 || (!l.empty() && _stricmp(x.c_str(), l.c_str()) == 0)) return true;
    return false;
}
bool NearBad(const FVector& p) {
    for (auto& b : g_badSpawns)
        if (Dist2(p, b) < 200.f * 200.f) return true;
    for (auto& [c, r] : g_rules.noSpawn)
        if (Dist2(p, c) < r * r) return true;
    return false;
}
// Walk reach specs (ReachSpec.reachFlags & R_WALK) from a navigation point.
int WalkSpecs(void* node) {
    const int off = FindPropertyOffset(node, "PathList");
    uintptr_t data = 0;
    int num = 0;
    if (off < 0 || !Rd(U(node) + off, data) || !Rd(U(node) + off + 4, num) || !data || num <= 0 || num > 256) return 0;
    int walk = 0;
    for (int i = 0; i < num; ++i) {
        void* spec = nullptr;
        if (!Rd(data + static_cast<uintptr_t>(i) * 4, spec) || !spec) continue;
        const int offFlags = FindPropertyOffset(spec, "reachFlags"), offEnd = FindPropertyOffset(spec, "End");
        int flags = 0;
        void* end = nullptr;
        if (offFlags < 0 || !Rd(U(spec) + offFlags, flags)) continue;
        if (offEnd >= 0) Rd(U(spec) + offEnd, end);
        if ((flags & 1) && end) ++walk;
    }
    return walk;
}
void LoadMovers(const FVector& from) {
    g_movers.clear();
    std::map<std::string, int> hist;
    auto add = [&](void* a) {
        if (!a || Deleted(a)) return;
        const FVector l = ActorLoc(a);
        if (!Finite(l)) return;
        const float r = FloatProp(a, "CollisionRadius", 0.f);
        g_movers.push_back(MoverArea{l, 300.f + (r > 0.f && r < 700.f ? r : 0.f)});
        ++hist[ClassName(a)];
    };
    for (auto& [d, a] : FindNearestActors("Mover", from, 600)) add(a);
    for (auto& [d, a] : FindNearestActors("ReactiveAnimatedMover", from, 600)) add(a);
    const std::string prefix = g_map + ".";
    for (void* a : FindObjectsOfClass("Actor", "Bathysphere", 200)) {
        if (_strnicmp(ObjectPath(a).c_str(), prefix.c_str(), prefix.size()) != 0) continue;
        if (IsA(a, "Mover") || IsA(a, "ReactiveAnimatedMover")) continue;  // already in
        add(a);
    }
    std::string h;
    for (auto& [c, n] : hist) h += c + "=" + std::to_string(n) + " ";
    Log("arena: %u movers/bathyspheres keep spawns away (%s)", static_cast<unsigned>(g_movers.size()),
        h.empty() ? "none" : h.c_str());
}

void LoadNav() {
    g_nav.clear();
    g_navLoaded = true;
    LocalPlayer lp = ReadLocalPlayer();
    LoadMovers(lp.location);
    std::map<std::string, int> hist;
    int paths = 0, starts = 0, vitas = 0, floors = 0, movers = 0;
    for (auto& [d, a] : FindNearestActors("NavigationPoint", lp.location, 20000)) {
        if (Deleted(a)) continue;
        const std::string cls = ClassName(a);
        ++hist[cls];
        const bool isStart = IsA(a, "PlayerStart");
        if (!isStart && !IsA(a, "PathNode")) continue;
        FVector l = ActorLoc(a);
        if (!Finite(l)) continue;
        FRotator rot{};
        const int offRot = FindPropertyOffset(a, "Rotation");
        if (offRot >= 0) Rd(U(a) + offRot, rot);
        Nav n;
        n.loc = l;
        n.yaw = rot.Yaw & 0xFFFF;
        n.src = static_cast<uint8_t>(isStart ? kSrcStart : kSrcPath);
        n.name = ObjectName(a);
        // Flying/ceiling nodes hang in the air; a floor node has walk reach specs to 2+ nodes.
        const bool air = cls.find("Flying") != std::string::npos || cls.find("Ceiling") != std::string::npos;
        n.floor = !isStart && !air && WalkSpecs(a) >= 2;
        n.nearMover = NearMover(l);
        floors += n.floor ? 1 : 0;
        movers += n.nearMover ? 1 : 0;
        g_nav.push_back(n);
        ++(isStart ? starts : paths);
    }
    for (auto& [d, a] : FindNearestActors("BaseResurrectionStation", lp.location, 64)) {
        if (FunctionParmsSize(a, L"GetPlayerStartCoords") != 0x30) continue;
        FVector c[4] = {};
        if (!CallFunction(a, L"GetPlayerStartCoords", c, sizeof(c)) || !Finite(c[0]) || !Finite(c[1])) continue;
        Nav n;
        n.loc = c[0];
        n.yaw = static_cast<int32_t>(atan2f(c[1].Y, c[1].X) * (32768.f / 3.14159265f)) & 0xFFFF;
        n.src = kSrcVita;
        n.name = ObjectName(a);
        n.floor = true;
        n.nearMover = NearMover(c[0]);
        movers += n.nearMover ? 1 : 0;
        g_nav.push_back(n);
        ++vitas;
    }
    std::string h;
    for (auto& [c, n] : hist) h += c + "=" + std::to_string(n) + " ";
    Log("arena: navigation on '%s': %d path nodes (%d floor-backed), %d player starts, %d vita-chambers, %d near movers "
        "(all nav classes: %s)",
        g_map.c_str(), paths, floors, starts, vitas, movers, h.empty() ? "none" : h.c_str());
}

std::vector<FVector> LivePositions() {
    std::vector<FVector> out;
    LocalPlayer lp = ReadLocalPlayer();
    if (lp.pawn && !ServerModeActive() && Health(lp.pawn) > 0.f && Finite(lp.location) && !g_fall.on) out.push_back(lp.location);
    for (auto& r : RemotePlayers())
        if (r.map == g_map && !(r.flags & kPlayerDead) && Finite(r.location)) out.push_back(r.location);
    return out;
}

// Candidate rules (verbose: every decision for player starts / vita-chambers, examples for nodes):
//   never: near the origin, near a mover/bathysphere, near a point that dropped a player;
//   path nodes: floor-backed only when traces are unusable; need a breadcrumb within CrumbRadius,
//     except while the map has fewer than kSeedCrumbs breadcrumbs (fresh match map);
//   vita-chamber exits: like floor-backed path nodes;
//   breadcrumbs (walked floor) every 400 uu, not near movers;
//   player starts: only when nothing else is left (last resort); then live positions.
bool InMainRegion(const FVector& p);
void BuildCandidates(bool verbose) {
    const DWORD t0 = GetTickCount();
    if (!g_navLoaded) LoadNav();
    BuildStats st;
    std::vector<const FVector*> crumbs;
    for (auto& p : g_local.pts) crumbs.push_back(&p);
    for (auto& [id, t] : g_remote)
        for (auto& p : t.pts) crumbs.push_back(&p);
    st.crumbs = crumbs.size();
    const bool seed = crumbs.size() < static_cast<size_t>(kSeedCrumbs) || g_openWidened;
    // Horizontal grid of breadcrumbs (cell = radius).
    const float R = g_set.crumbRadius;
    std::unordered_map<int64_t, std::vector<const FVector*>> grid;
    auto gkey = [R](float x, float y) {
        return (static_cast<int64_t>(floorf(x / R)) << 32) ^ (static_cast<int64_t>(floorf(y / R)) & 0xFFFFFFFF);
    };
    for (const FVector* c : crumbs) grid[gkey(c->X, c->Y)].push_back(c);
    const bool traces = TracesUsable();
    std::vector<Cand> out, lastResort;
    auto spaced = [&out](const FVector& p, float d) {
        for (auto& c : out)
            if (Dist2(c.loc, p) < d * d) return false;
        return true;
    };
    std::map<std::string, int> examples;
    auto note = [&](const Nav& n, const char* why) {
        if (!verbose) return;
        if (n.src == kSrcPath && examples[why]++ >= 4) return;
        Log("arena:   %-13s %-22s (%.0f, %.0f, %.0f): %s", kSrcName[n.src], n.name.c_str(), n.loc.X, n.loc.Y, n.loc.Z, why);
    };
    for (const Nav& n : g_nav) {
        if (n.src == kSrcVita) ++st.vita;
        else if (n.src == kSrcStart) ++st.starts;
        else ++st.nav;
        if (NearOrigin(n.loc)) {
            ++st.origin;
            note(n, "rejected: near the world origin");
            continue;
        }
        if (n.nearMover) {
            ++st.mover;
            note(n, "rejected: inside/near a mover or bathysphere");
            continue;
        }
        if (NearBad(n.loc)) {
            ++st.bad;
            note(n, "rejected: dropped a player earlier (fall check)");
            continue;
        }
        if (n.src == kSrcStart) {
            lastResort.push_back(Cand{n.loc, n.yaw, n.src, 0.f});
            note(n, "kept as last resort only (player start)");
            continue;
        }
        if (!traces && !n.floor) {
            ++st.noFloor;
            note(n, "rejected: no floor evidence (not a walk-linked node; traces unusable)");
            continue;
        }
        const FVector* best = nullptr;
        float bestD2 = R * R;
        const int64_t gx = static_cast<int64_t>(floorf(n.loc.X / R)), gy = static_cast<int64_t>(floorf(n.loc.Y / R));
        for (int64_t dx = -1; dx <= 1; ++dx)
            for (int64_t dy = -1; dy <= 1; ++dy) {
                auto it = grid.find(((gx + dx) << 32) ^ ((gy + dy) & 0xFFFFFFFF));
                if (it == grid.end()) continue;
                for (const FVector* c : it->second) {
                    if (fabsf(c->Z - n.loc.Z) > 120.f) continue;
                    const float ddx = c->X - n.loc.X, ddy = c->Y - n.loc.Y, d2 = ddx * ddx + ddy * ddy;
                    if (d2 <= bestD2) {
                        bestD2 = d2;
                        best = c;
                    }
                }
            }
        if (!best && !(seed && n.floor)) {
            ++st.noCrumb;
            note(n, "rejected: no breadcrumb nearby");
            continue;
        }
        if (traces && best && !ValidPoint(n.loc, *best)) {
            ++st.traceRejected;
            note(n, "rejected: trace (floor/head room/line)");
            continue;
        }
        if (!spaced(n.loc, 120.f)) {
            ++st.spaced;
            continue;
        }
        if (!best) ++st.seeded;
        out.push_back(Cand{n.loc, n.yaw, n.src, best ? sqrtf(bestD2) : -1.f});
        note(n, best ? "kept (breadcrumb nearby)" : "kept (floor-backed, map has few breadcrumbs yet)");
    }
    // Always add the trail itself (LAN test: path nodes near the trail were few and bunched, so
    // spawns were too close). Every 400 uu of walked path is a spawn point.
    for (const FVector* c : crumbs) {
        if (NearOrigin(*c) || NearMover(*c) || NearBad(*c) || !spaced(*c, 400.f)) continue;
        out.push_back(Cand{*c, 0, kSrcTrail, 0.f});
        ++st.fromTrail;
    }
    if (out.empty())
        for (auto& c : lastResort) {
            out.push_back(c);
            ++st.lastResort;
        }
    if (out.empty())
        for (auto& p : LivePositions()) {
            if (NearMover(p) || NearBad(p)) continue;
            out.push_back(Cand{p, 0, kSrcLive, 0.f});
            ++st.live;
        }
    for (auto& v : g_rules.spawns)
        if (!NearBad(v)) out.push_back(Cand{v, 0, kSrcLive, 0.f});  // arena_maps.ini Spawns
    {   // Coordinator 2026-12-22 (open map): spawn only in the largest connected region of the walk graph.
        std::vector<Cand> main;
        for (auto& c : out)
            if (InMainRegion(c.loc)) main.push_back(c);
        static std::string said;
        const std::string key = g_map + "/" + std::to_string(out.size()) + "/" + std::to_string(main.size());
        if (main.size() >= 8 && main.size() < out.size()) {
            if (said != key) Log("arena: %u of %u spawn candidates outside the largest walk region: not used", static_cast<unsigned>(out.size() - main.size()),
                                 static_cast<unsigned>(out.size()));
            said = key;
            out.swap(main);
        }
    }
    g_cands.swap(out);
    g_candsBuilt = GetTickCount();
    g_trailsDirty = false;
    g_lastBuild = st;
    if (verbose || g_cands.size() < 3)
        Log("arena: %u spawn candidates on '%s' from %u breadcrumbs%s (path nodes %d, starts %d, vita %d; rejected: no "
            "breadcrumb within %.0f uu %d, no floor %d, near mover %d, fell before %d, near origin %d, trace %d, too close "
            "%d; seeded without breadcrumb %d, added breadcrumbs %d, player starts (last resort) %d, live %d; traces %s; "
            "%lu ms)",
            static_cast<unsigned>(g_cands.size()), g_map.c_str(), static_cast<unsigned>(st.crumbs),
            seed ? " (seeding from floor nodes)" : "", st.nav, st.starts, st.vita, R, st.noCrumb, st.noFloor, st.mover,
            st.bad, st.origin, st.traceRejected, st.spaced, st.seeded, st.fromTrail, st.lastResort, st.live,
            traces ? "on" : "off", GetTickCount() - t0);
    if (verbose)
        for (size_t i = 0; i < g_cands.size() && i < 40; ++i)
            Log("arena:   candidate #%u %-13s (%.0f, %.0f, %.0f)", static_cast<unsigned>(i), kSrcName[g_cands[i].src],
                g_cands[i].loc.X, g_cands[i].loc.Y, g_cands[i].loc.Z);
}
void EnsureCandidates() {
    const DWORD now = GetTickCount();
    if (g_cands.empty() || (g_trailsDirty && now - g_candsBuilt > 3000) || now - g_candsBuilt > 30000)
        BuildCandidates(false);
}

// ---- Walk graph, team bases, nd spawns (user, 2026-12-22) -----------------------------------------
// FFA: maps are huge ("could not find anyone for 15 minutes"): a spawn within [Match] RespawnNearRadius (5000 uu,
// 0 = off) of an opponent, at least RespawnMinDistance (1200) away, out of its sight when traces work; else the
// valid point closest to the group (never a far one). Match start: everyone in one cluster.
// TDM: per round two team bases on one connected walk area, TeamBaseDistance (4000 uu along the path, 0 = off)
// apart; each team (bots included) spawns at its own base. Sides swap every round.
// Every spawn faces along the walk path: the first steps of the path towards the enemy base / nearest opponent.
struct GNode {
    FVector p;
    std::vector<std::pair<int, float>> e;  // walk edges (both ways)
};
std::vector<GNode> g_graph;
std::vector<int> g_comp;  // region per node (-1: no walk edge)
int g_mainComp = -1;
bool g_graphBuilt = false;
struct NearSettings {
    float radius = 5000.f, minDist = 1200.f, baseDist = 4000.f, baseRadius = 1500.f;
} g_near;
void LoadNearSettings() {
    const std::wstring ini = ConfigPath();
    g_near.radius = static_cast<float>(GetPrivateProfileIntW(L"Match", L"RespawnNearRadius", 5000, ini.c_str()));
    g_near.minDist = static_cast<float>(GetPrivateProfileIntW(L"Match", L"RespawnMinDistance", 1200, ini.c_str()));
    g_near.baseDist = static_cast<float>(GetPrivateProfileIntW(L"Match", L"TeamBaseDistance", 4000, ini.c_str()));
    g_near.baseRadius = static_cast<float>(GetPrivateProfileIntW(L"Match", L"TeamBaseRadius", 1500, ini.c_str()));
}
void BuildGraph() {
    g_graph.clear();
    g_graphBuilt = true;
    LocalPlayer lp = ReadLocalPlayer();
    std::map<void*, int> idx;
    std::vector<void*> acts;
    for (auto& [d, a] : FindNearestActors("NavigationPoint", lp.location, 20000)) {
        if (!a || Deleted(a)) continue;
        const FVector l = ActorLoc(a);
        if (!Finite(l)) continue;
        idx[a] = static_cast<int>(g_graph.size());
        g_graph.push_back(GNode{l, {}});
        acts.push_back(a);
    }
    size_t edges = 0;
    for (size_t i = 0; i < acts.size(); ++i) {
        const int off = FindPropertyOffset(acts[i], "PathList");
        uintptr_t data = 0;
        int num = 0;
        if (off < 0 || !Rd(U(acts[i]) + off, data) || !Rd(U(acts[i]) + off + 4, num) || !data || num <= 0 || num > 256) continue;
        for (int k = 0; k < num; ++k) {
            void* spec = nullptr;
            if (!Rd(data + static_cast<uintptr_t>(k) * 4, spec) || !spec) continue;
            const int oF = FindPropertyOffset(spec, "reachFlags"), oE = FindPropertyOffset(spec, "End");
            int flags = 0;
            void* end = nullptr;
            if (oF < 0 || oE < 0 || !Rd(U(spec) + oF, flags) || !Rd(U(spec) + oE, end) || !(flags & 1) || !end) continue;
            auto it = idx.find(end);
            if (it == idx.end()) continue;
            const float w = sqrtf(Dist2(g_graph[i].p, g_graph[it->second].p));
            g_graph[i].e.push_back({it->second, w});
            g_graph[it->second].e.push_back({static_cast<int>(i), w});
            ++edges;
        }
    }
    // Connected regions (BFS): spawns and team bases use the largest only.
    g_comp.assign(g_graph.size(), -1);
    std::vector<int> sizes;
    int linked = 0;
    for (size_t i = 0; i < g_graph.size(); ++i) {
        if (g_comp[i] >= 0 || g_graph[i].e.empty()) continue;
        const int c = static_cast<int>(sizes.size());
        int n = 0;
        std::vector<int> st{static_cast<int>(i)};
        g_comp[i] = c;
        while (!st.empty()) {
            const int u = st.back();
            st.pop_back();
            ++n;
            for (auto& [v, w] : g_graph[u].e)
                if (g_comp[v] < 0) g_comp[v] = c, st.push_back(v);
        }
        sizes.push_back(n);
        linked += n;
    }
    g_mainComp = -1;
    int big = 0;
    for (size_t c = 0; c < sizes.size(); ++c)
        if (sizes[c] > big) big = sizes[c], g_mainComp = static_cast<int>(c);
    Log("arena: walk graph on '%s': %u nodes, %u walk edges; %u regions, largest %d nodes = %.0f%% of %d linked nodes "
        "(spawns and bases only there)",
        g_map.c_str(), static_cast<unsigned>(g_graph.size()), static_cast<unsigned>(edges), static_cast<unsigned>(sizes.size()), big,
        linked ? 100.f * big / linked : 0.f, linked);
}
void EnsureGraph() {
    if (!g_graphBuilt) BuildGraph();
}
int NearestGraphNode(const FVector& p, float maxDist = 500.f) {
    int best = -1;
    float bd = maxDist * maxDist;
    for (size_t i = 0; i < g_graph.size(); ++i) {
        if (g_graph[i].e.empty() || fabsf(g_graph[i].p.Z - p.Z) > 250.f) continue;
        const float d = Dist2(g_graph[i].p, p);
        if (d < bd) {
            bd = d;
            best = static_cast<int>(i);
        }
    }
    return best;
}
bool InMainRegion(const FVector& p) {
    EnsureGraph();
    if (g_mainComp < 0 || g_graph.size() < 20) return true;
    const int n = NearestGraphNode(p, 600.f);
    return n < 0 || g_comp[n] == g_mainComp;  // no node near: unknown, kept
}
struct Tree {
    std::vector<float> dist;
    std::vector<int> parent;  // next step towards the source
};
// Shortest walk distances from the nearest of several sources (one source: the usual tree).
Tree DijkstraMulti(const std::vector<int>& srcs) {
    Tree t;
    t.dist.assign(g_graph.size(), 1e30f);
    t.parent.assign(g_graph.size(), -1);
    using QE = std::pair<float, int>;
    std::priority_queue<QE, std::vector<QE>, std::greater<QE>> q;
    for (int src : srcs) {
        if (src < 0 || src >= static_cast<int>(g_graph.size()) || t.dist[src] == 0.f) continue;
        t.dist[src] = 0.f;
        q.push({0.f, src});
    }
    while (!q.empty()) {
        auto [d, u] = q.top();
        q.pop();
        if (d > t.dist[u]) continue;
        for (auto& [v, w] : g_graph[u].e)
            if (d + w < t.dist[v]) {
                t.dist[v] = d + w;
                t.parent[v] = u;
                q.push({t.dist[v], v});
            }
    }
    return t;
}
Tree Dijkstra(int src) { return DijkstraMulti(std::vector<int>{src}); }
// Yaw along the walk path from `at` towards the tree's source: the point ~400 uu (up to 10 steps) down the path.
// Coordinator review (Medical TDM: views at a dark door close up): the aim is the farthest node down the path (up to
// 20 steps, 3000 uu) that the spawn still sees, at least 600 uu away; without traces the first node past 600 uu.
bool SeesPoint(const FVector& from, const FVector& to);
bool PathYaw(const Tree& t, const FVector& at, const FVector& goal, int32_t& yaw, float* openOut = nullptr) {
    int n = NearestGraphNode(at);
    if (openOut) *openOut = 0.f;
    if (n < 0 || t.dist[n] >= 1e29f) {
        yaw = YawTo(at, goal);
        return false;
    }
    FVector first{}, best{};
    bool haveFirst = false, haveBest = false;
    FVector last = at;
    for (int k = 0; k < 20 && n >= 0; ++k) {
        const FVector q = g_graph[n].p;
        last = q;
        const float d2 = Dist2(q, at);
        if (d2 > 3000.f * 3000.f) break;
        if (d2 > 600.f * 600.f) {
            if (!haveFirst) first = q, haveFirst = true;
            if (SeesPoint(at, q)) {
                best = q;
                haveBest = true;
                if (openOut) *openOut = sqrtf(d2);
            }
        }
        n = t.parent[n];
    }
    FVector aim = haveBest ? best : haveFirst ? first : (Dist2(last, at) > 100.f * 100.f ? last : goal);
    yaw = YawTo(at, aim);
    return true;
}
float PathDist(const Tree& t, const FVector& at) {
    const int n = NearestGraphNode(at);
    return n >= 0 ? t.dist[n] + sqrtf(Dist2(at, g_graph[n].p)) : 1e30f;
}

bool SeesPoint(const FVector& from, const FVector& to) {
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn || !TracesUsable()) return false;
    bool clear = false;
    return FastTrace(lp.pawn, Up(to, 50.f), Up(from, 60.f), clear) && clear;
}
struct Bases {
    bool ok = false;
    uint16_t round = 0xFFFF;
    FVector base[2]{};
    Tree tree[2];
    float pathDist = 0.f;
} g_bases;
// Host, TDM: choose the two bases for this round (once). Tries random candidates as base A, B = the candidate
// whose walk distance from A is nearest TeamBaseDistance (within 3000-5000 uu); keeps the pair with the most
// candidates around both bases.
bool EnsureBases() {
    const uint16_t round = PvpModesRoundId();
    if (g_bases.round == round) return g_bases.ok;
    g_bases = Bases{};
    g_bases.round = round;
    if (g_rules.haveBases) {  // arena_maps.ini BaseA/BaseB
        const bool swap = (round & 1) != 0;
        g_bases.base[swap ? 1 : 0] = g_rules.baseA;
        g_bases.base[swap ? 0 : 1] = g_rules.baseB;
        EnsureGraph();
        for (int k = 0; k < 2; ++k) g_bases.tree[k] = Dijkstra(NearestGraphNode(g_bases.base[k]));
        g_bases.pathDist = sqrtf(Dist2(g_rules.baseA, g_rules.baseB));
        g_bases.ok = true;
        Log("arena: team bases for round %u from arena_maps.ini", round);
        return true;
    }
    if (g_near.baseDist <= 0.f) return false;
    EnsureCandidates();
    EnsureGraph();
    if (g_cands.size() < 4 || g_graph.empty()) return false;
    const float lo = (std::max)(1500.f, g_near.baseDist - 1000.f), hi = g_near.baseDist + 1000.f;
    int bestScore = -1;
    size_t bestA = 0, bestB = 0;
    float bestPd = 0.f;
    for (int tries = 0; tries < 24; ++tries) {
        const size_t a = static_cast<size_t>(rand()) % g_cands.size();
        const int na = NearestGraphNode(g_cands[a].loc);
        if (na < 0) continue;
        const Tree t = Dijkstra(na);
        size_t b = SIZE_MAX;
        float bErr = 1e30f, bPd = 0.f;
        for (size_t i = 0; i < g_cands.size(); ++i) {
            const float pd = PathDist(t, g_cands[i].loc);
            if (pd < lo || pd > hi) continue;
            // Matrix 4-Recreation TDM 0 (2026-12-23): bases 1085 uu apart in a straight line but 3937 uu along the
            // walk graph (another floor, the way round through the ice hall). Bots could not path to each other
            // and a 4-minute match had 1 kill. A pair whose straight line is under 45% of the walk is a detour, not
            // a front: it is only used when nothing better exists.
            const float straight = sqrtf(Dist2(g_cands[i].loc, g_cands[a].loc));
            const float err = fabsf(pd - g_near.baseDist) + static_cast<float>(rand() % 300) +
                              (straight < 0.45f * pd ? 5000.f : 0.f);
            if (err < bErr) {
                bErr = err;
                b = i;
                bPd = pd;
            }
        }
        if (b == SIZE_MAX) continue;
        int ca = 0, cb = 0;
        for (auto& c : g_cands) {
            if (Dist2(c.loc, g_cands[a].loc) < g_near.baseRadius * g_near.baseRadius) ++ca;
            if (Dist2(c.loc, g_cands[b].loc) < g_near.baseRadius * g_near.baseRadius) ++cb;
        }
        const bool direct = sqrtf(Dist2(g_cands[a].loc, g_cands[b].loc)) >= 0.45f * bPd;
        const int score = (std::min)(ca, cb) + (direct ? 100000 : 0);
        if (score > bestScore) {
            bestScore = score;
            bestA = a;
            bestB = b;
            bestPd = bPd;
        }
    }
    if (bestScore < 1) {
        Log("arena: team bases: no pair %.0f-%.0f uu apart along a walk path on '%s'; TDM uses the FFA rules", lo, hi,
            g_map.c_str());
        return false;
    }
    const bool swap = (round & 1) != 0;  // sides swap every round
    g_bases.base[swap ? 1 : 0] = g_cands[bestA].loc;
    g_bases.base[swap ? 0 : 1] = g_cands[bestB].loc;
    for (int k = 0; k < 2; ++k) g_bases.tree[k] = Dijkstra(NearestGraphNode(g_bases.base[k]));
    g_bases.pathDist = bestPd;
    g_bases.ok = true;
    Log("arena: team bases: straight %.0f uu, walk %.0f uu (%s)", sqrtf(Dist2(g_cands[bestA].loc, g_cands[bestB].loc)), bestPd,
        bestScore >= 100000 ? "direct" : "a detour: no direct pair found");
    {   // map context for the overhead plots: nodes (x y z dRed dBlue) and edges
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        std::wstring dir(path);
        dir = dir.substr(0, dir.find_last_of(L"\\/")) + L"\\coop_logs\\arena_graph_";
        dir += std::wstring(g_map.begin(), g_map.end()) + L"_r" + std::to_wstring(round) + L".txt";
        if (FILE* f = _wfopen(dir.c_str(), L"w")) {
            fprintf(f, "bases %.0f %.0f %.0f %.0f %.0f %.0f %.0f\n", g_bases.base[0].X, g_bases.base[0].Y, g_bases.base[0].Z,
                    g_bases.base[1].X, g_bases.base[1].Y, g_bases.base[1].Z, bestPd);
            for (size_t i = 0; i < g_graph.size(); ++i)
                fprintf(f, "n %.0f %.0f %.0f %.0f %.0f\n", g_graph[i].p.X, g_graph[i].p.Y, g_graph[i].p.Z,
                        g_bases.tree[0].dist[i] > 1e29f ? -1.f : g_bases.tree[0].dist[i],
                        g_bases.tree[1].dist[i] > 1e29f ? -1.f : g_bases.tree[1].dist[i]);
            for (size_t i = 0; i < g_graph.size(); ++i)
                for (auto& [j, w] : g_graph[i].e)
                    if (static_cast<size_t>(j) > i) fprintf(f, "e %u %d\n", static_cast<unsigned>(i), j);
            fclose(f);
        }
    }
    Log("arena: team bases for round %u: Red (%.0f, %.0f, %.0f), Blue (%.0f, %.0f, %.0f), %.0f uu apart along the path "
        "(%.0f straight), %d candidates around the smaller base",
        round, g_bases.base[0].X, g_bases.base[0].Y, g_bases.base[0].Z, g_bases.base[1].X, g_bases.base[1].Y,
        g_bases.base[1].Z, bestPd, sqrtf(Dist2(g_bases.base[0], g_bases.base[1])), bestScore);
    return true;
}

struct NearPick {
    bool ok = false;
    size_t index = 0;
    int32_t yaw = 0;
    float enemyDist = -1.f;
    std::string how;
};
bool HiddenFrom(const FVector& p, const std::vector<FVector>& opp) {
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn || !TracesUsable()) return true;  // unknown: treat as hidden
    for (auto& o : opp) {
        if (Dist2(o, p) > 4000.f * 4000.f) continue;
        bool clear = false;
        if (FastTrace(lp.pawn, Up(p, 60.f), Up(o, 60.f), clear) && clear) return false;
    }
    return true;
}
// opp: opponents (living players, bots, fresh assignments); taken: fresh assignments of anyone.
NearPick PickNear(uint8_t forId, uint8_t reason, const std::vector<FVector>& opp, const std::vector<FVector>& taken) {
    NearPick r;
    EnsureGraph();
    auto stacked = [&](const FVector& p) {
        for (auto& t : taken)
            if (Dist2(p, t) < 150.f * 150.f) return true;
        return false;
    };
    const uint8_t team = PvpModesTeamOf(forId);
    // TDM: the team bases are for the match start (and late joins) only. Respawns go anywhere on the map by the
    // FFA rules below (user, 2026-12-22: "I'm able to spawn camp the other team" / "they need to start
    // respawning randomly around the map after first spawn").
    if (team <= 1 && reason != kRsRespawn && EnsureBases()) {
        const Tree& own = g_bases.tree[team];
        const Tree& enemy = g_bases.tree[1 - team];
        std::vector<std::pair<float, size_t>> pool;
        size_t closest = SIZE_MAX;
        float closestD = 1e30f;
        for (size_t i = 0; i < g_cands.size(); ++i) {
            const FVector& p = g_cands[i].loc;
            if (stacked(p)) continue;
            const float dOwn = PathDist(own, p), dEnemy = PathDist(enemy, p);
            if (dOwn < closestD && dOwn < dEnemy) {
                closestD = dOwn;
                closest = i;
            }
            if (dOwn > g_near.baseRadius || dOwn >= dEnemy) continue;
            float nd = 1e30f;
            for (auto& o : opp) nd = (std::min)(nd, Dist2(o, p));
            float score = 1e6f - dOwn + static_cast<float>(rand() % 600);
            if (sqrtf(nd) < g_near.minDist) score -= 5e5f;
            pool.push_back({score, i});
        }
        std::sort(pool.begin(), pool.end(), [](auto& a, auto& b) { return a.first > b.first; });
        size_t pick = SIZE_MAX;
        float bestOpen = -1.f;
        for (size_t k = 0; k < pool.size() && k < 12; ++k) {
            if (!HiddenFrom(g_cands[pool[k].second].loc, opp)) continue;
            int32_t y = 0;
            float open = 0.f;
            PathYaw(enemy, g_cands[pool[k].second].loc, g_bases.base[1 - team], y, &open);
            if (open > bestOpen + 300.f || pick == SIZE_MAX) {  // an open view down the path towards the enemy
                bestOpen = open;
                pick = pool[k].second;
            }
        }
        r.how = "team base";
        if (pick == SIZE_MAX && !pool.empty()) {
            pick = pool[0].second;
            r.how = "team base (in sight)";
        }
        if (pick == SIZE_MAX) {
            pick = closest;
            r.how = "team base: closest candidate (none within the base radius)";
        }
        if (pick == SIZE_MAX) return r;
        r.ok = true;
        r.index = pick;
        PathYaw(enemy, g_cands[pick].loc, g_bases.base[1 - team], r.yaw);
        float nd = 1e30f;
        for (auto& o : opp) nd = (std::min)(nd, Dist2(o, g_cands[pick].loc));
        r.enemyDist = opp.empty() ? -1.f : sqrtf(nd);
        Log("arena: spawn metrics: player %u (%s, team %s): own base %.0f uu, enemy base %.0f uu along the path, nearest "
            "opponent %.0f uu, %s",
            forId, kReasonName[reason < kRsCount ? reason : 0], team ? "Blue" : "Red", PathDist(own, g_cands[pick].loc),
            PathDist(enemy, g_cands[pick].loc), r.enemyDist, r.how.c_str());
        return r;
    }
    if (g_near.radius <= 0.f) return r;
    // FFA (or TDM without bases)
    // Matrix 4-Recreation FFA (2026-12-23): "nearest opponent 3006 uu (path 12908)". The radius was a straight-line
    // distance, so players came back 3000 uu apart through a wall but 13000 uu apart on foot, and met once in 4
    // minutes. The band now uses the walking distance (walk graph) from every opponent; the straight-line distance
    // only keeps the minimum (no spawn right next to someone through a thin wall).
    // One multi-source search from every opponent (16 players, 2026-12-27: a tree per opponent and a nearest-node
    // lookup per candidate per tree cost 30-50 ms per spawn with 15 opponents). Same distances: the nearest opponent.
    Tree oppTree;
    bool haveOppTree = false;
    if (!opp.empty()) {
        EnsureGraph();
        if (!g_graph.empty()) {
            std::vector<int> srcs;
            for (auto& o : opp) {
                const int n = NearestGraphNode(o);
                if (n >= 0) srcs.push_back(n);
            }
            if (!srcs.empty()) oppTree = DijkstraMulti(srcs), haveOppTree = true;
        }
    }
    auto pathNd = [&](const FVector& p) { return haveOppTree ? PathDist(oppTree, p) : 1e30f; };
    std::vector<std::pair<float, size_t>> band;
    size_t fallback = SIZE_MAX;
    float fbD = 1e30f;
    size_t farthest = SIZE_MAX;
    float farD = -1.f;
    for (size_t i = 0; i < g_cands.size(); ++i) {
        const FVector& p = g_cands[i].loc;
        if (stacked(p)) continue;
        float nd = 1e30f;
        for (auto& o : opp) nd = (std::min)(nd, Dist2(o, p));
        nd = opp.empty() ? -1.f : sqrtf(nd);
        if (opp.empty()) {
            // Nobody placed yet (first player at match start): a point with many candidates within the band.
            int n = 0;
            for (size_t j = 0; j < g_cands.size(); j += 3) {
                const float d = Dist2(g_cands[j].loc, p);
                if (d > g_near.minDist * g_near.minDist && d < g_near.radius * g_near.radius) ++n;
            }
            band.push_back({static_cast<float>(n) + static_cast<float>(rand() % 5), i});
            continue;
        }
        // Walking distance when the graph knows both ends; the straight line otherwise.
        const float wd = !haveOppTree ? nd : pathNd(p);
        const float use = wd < 1e29f ? wd : nd;
        if (nd >= g_near.minDist && use <= g_near.radius)
            // TDM respawns: much more random, so a team cannot learn where the other comes back.
            band.push_back({-fabsf(use - 0.6f * g_near.radius) + static_cast<float>(rand() % (team <= 1 ? 2500 : 400)), i});
        else if (nd >= g_near.minDist && use > g_near.radius && use < fbD) {
            fbD = use;
            fallback = i;
        }
        if (nd > farD) {
            farD = nd;
            farthest = i;
        }
    }
    std::sort(band.begin(), band.end(), [](auto& a, auto& b) { return a.first > b.first; });
    size_t pick = SIZE_MAX;
    for (size_t k = 0; k < band.size() && k < 12 && pick == SIZE_MAX; ++k)
        if (opp.empty() || HiddenFrom(g_cands[band[k].second].loc, opp)) pick = band[k].second;
    r.how = opp.empty() ? "first of the cluster" : "nd band, out of sight";
    if (pick == SIZE_MAX && !band.empty()) {
        pick = band[0].second;
        r.how = "nd band (in sight)";
    }
    if (pick == SIZE_MAX && fallback != SIZE_MAX) {
        pick = fallback;
        r.how = "closest beyond the radius (no point in the band)";
    }
    if (pick == SIZE_MAX && farthest != SIZE_MAX) {
        pick = farthest;
        r.how = "farthest (every point closer than the minimum)";
    }
    if (pick == SIZE_MAX) return r;
    r.ok = true;
    r.index = pick;
    const FVector& at = g_cands[pick].loc;
    float nd = 1e30f;
    FVector ndP{};
    for (auto& o : opp)
        if (Dist2(o, at) < nd) {
            nd = Dist2(o, at);
            ndP = o;
        }
    r.enemyDist = opp.empty() ? -1.f : sqrtf(nd);
    float pd = -1.f;
    if (!opp.empty()) {
        const Tree t = Dijkstra(NearestGraphNode(ndP));
        PathYaw(t, at, ndP, r.yaw);
        pd = PathDist(t, at);
    } else {
        r.yaw = g_cands[pick].yaw;
    }
    Log("arena: spawn metrics: player %u (%s, ffa): nearest opponent %.0f uu (path %.0f), radius %.0f, %s", forId,
        kReasonName[reason < kRsCount ? reason : 0], r.enemyDist, pd >= 1e29f ? -1.f : pd, g_near.radius, r.how.c_str());
    return r;
}

// ---- Host: choosing spawns --------------------------------------------------------------------------
struct Pick {
    bool ok = false;
    Cand cand{};
    float enemyDist = -1.f;
    size_t index = 0;
};
// Candidates in order of preference for player `forId` (best first, the top few shuffled).
std::vector<std::pair<float, size_t>> RankFor(uint8_t forId, int* enemiesOut) {
    std::vector<FVector> enemies;
    LocalPlayer lp = ReadLocalPlayer();
    const uint8_t me = LocalPlayerId();
    const DWORD now = GetTickCount();
    if (lp.pawn && !ServerModeActive() && me != forId && Health(lp.pawn) > 0.f && Enemies(forId, me))
        enemies.push_back(lp.location);
    for (auto& r : RemotePlayers())
        if (r.map == g_map && r.id != forId && !(r.flags & kPlayerDead) && Enemies(forId, r.id)) enemies.push_back(r.location);
    std::vector<FVector> taken;
    for (auto& a : g_assigns) {
        if (now - a.tick > 5000 || a.id == forId) continue;
        taken.push_back(a.loc);
        if (Enemies(forId, a.id)) enemies.push_back(a.loc);
    }
    if (enemiesOut) *enemiesOut = static_cast<int>(enemies.size());
    std::vector<std::pair<float, size_t>> ranked;
    for (size_t i = 0; i < g_cands.size(); ++i) {
        float score = 1e9f + static_cast<float>(rand() % 1000);  // no enemy: random order
        if (!enemies.empty()) {
            score = 1e30f;
            for (auto& e : enemies) score = (std::min)(score, Dist2(g_cands[i].loc, e));
            score = sqrtf(score);
        }
        bool stacked = false;
        for (auto& t : taken) stacked |= Dist2(g_cands[i].loc, t) < 150.f * 150.f;
        if (stacked) score = -1.f - static_cast<float>(i);
        ranked.push_back({score, i});
    }
    std::sort(ranked.begin(), ranked.end(), [](auto& a, auto& b) { return a.first > b.first; });
    // A little randomness among the best few.
    size_t top = (std::min)(static_cast<size_t>(g_set.spawnTop), ranked.size());
    while (top > 1 && ranked[top - 1].first < 0.f) --top;
    if (top > 1) std::swap(ranked[0], ranked[static_cast<size_t>(rand()) % top]);
    return ranked;
}

void ApplyAssignment(const SpawnSetMsg& m);
int32_t g_pickYaw = 0;
bool g_pickYawSet = false;

void HostSpawn(uint8_t forId, uint8_t reason, uint16_t seq) {
    EnsureCandidates();
    if (g_cands.empty()) {
        Log("arena: no spawn point at all for player %u (%s); stays where it is", forId,
            kReasonName[reason < kRsCount ? reason : 0]);
        return;
    }
    int nEnemies = 0;
    auto ranked = RankFor(forId, &nEnemies);
    // Near spawns / team bases: opponents = living enemy players and bots + fresh assignments of enemies; at match
    // start only the fresh assignments (the others still stand where the warmup left them).
    {
        std::vector<FVector> opp, taken;
        const DWORD now = GetTickCount();
        const bool start = reason == kRsMatchStart;
        if (!start) {
            LocalPlayer lp = ReadLocalPlayer();
            const uint8_t me = LocalPlayerId();
            if (lp.pawn && !ServerModeActive() && me != forId && Health(lp.pawn) > 0.f && Enemies(forId, me))
                opp.push_back(lp.location);
            for (auto& r : RemotePlayers())
                if (r.map == g_map && r.id != forId && !(r.flags & kPlayerDead) && Enemies(forId, r.id)) opp.push_back(r.location);
            for (auto& b : PvpModesLiveBots())
                if (b.id != forId && Enemies(forId, b.id)) opp.push_back(FVector{b.x, b.y, b.z});
        }
        for (auto& a : g_assigns) {
            if (now - a.tick > (start ? 60000u : 5000u) || a.id == forId) continue;
            taken.push_back(a.loc);
            if (Enemies(forId, a.id)) opp.push_back(a.loc);
        }
        NearPick np = PickNear(forId, reason, opp, taken);
        if (np.ok) {
            // put the pick first; its yaw replaces the candidate's own
            for (auto& rk : ranked)
                if (rk.second == np.index) std::swap(rk, ranked[0]);
            if (ranked.empty() || ranked[0].second != np.index) ranked.insert(ranked.begin(), {np.enemyDist, np.index});
            ranked[0].first = np.enemyDist;
            g_pickYaw = np.yaw;
            g_pickYawSet = true;
        }
    }
    SpawnSetMsg m{};
    m.ver = kWire;
    m.reason = reason;
    m.seq = seq ? seq : ++g_assignSeq;
    m.roundId = PvpModesRoundId();
    m.mapHash = g_mapHash;
    m.protectMs = static_cast<uint32_t>(g_set.protectSec * 1000.f);
    const Cand& c = g_cands[ranked[0].second];
    m.source = c.src;
    m.loc = c.loc;
    m.yaw = g_pickYawSet ? g_pickYaw : c.yaw;
    g_pickYawSet = false;
    m.enemyDist = nEnemies && ranked[0].first >= 0.f ? ranked[0].first : -1.f;
    {   // 16 players, few candidates: count who was sent here lately; they stand on rings around it (player_cap.h)
        const DWORD now = GetTickCount();
        int stacked = 0;
        for (auto& a : g_assigns)
            if (a.id != forId && now - a.tick < (reason == kRsMatchStart ? 60000u : 5000u) && Dist2(a.loc, c.loc) < 150.f * 150.f) ++stacked;
        m.ring = static_cast<uint8_t>(stacked > 60 ? 60 : stacked);
    }
    g_assigns.push_back(Assign{forId, c.loc, GetTickCount()});
    while (g_assigns.size() > 64) g_assigns.erase(g_assigns.begin());
    Log("arena: host: spawn for player %u (%s): %s #%u at (%.0f, %.0f, %.0f) yaw %d, nearest enemy %.0f uu (%d enemies, %u "
        "candidates)",
        forId, kReasonName[reason < kRsCount ? reason : 0], kSrcName[c.src], static_cast<unsigned>(ranked[0].second),
        c.loc.X, c.loc.Y, c.loc.Z, m.yaw & 0xFFFF, m.enemyDist, nEnemies, static_cast<unsigned>(g_cands.size()));
    if (forId == LocalPlayerId()) ApplyAssignment(m);
    else SendMsg(kMsgSpawnSet, &m, sizeof(m), forId, true);
}

void RequestSpawn(uint8_t reason) {
    if (!g_set.spawns || ServerModeActive()) return;
    g_lastRequest = GetTickCount();
    if (IsHost()) {
        HostSpawn(LocalPlayerId(), reason, 0);
        return;
    }
    if (!IsNetActive()) return;
    SpawnReqMsg r{kWire, reason, ++g_reqSeq, g_mapHash};
    SendMsg(kMsgSpawnReq, &r, sizeof(r), kToHost, true);
    Log("arena: asked the host for a spawn point (%s, #%u)", kReasonName[reason < kRsCount ? reason : 0], g_reqSeq);
}

// ---- Local: teleport, protection, respawn ------------------------------------------------------------
void Notice(uint8_t kind, uint32_t value) {
    if (!IsNetActive()) return;
    NoticeMsg n{kWire, kind, LocalPlayerId(), 0, value};
    SendMsg(kMsgNotice, &n, sizeof(n), kToAll, true);
}
void StartProtection(uint32_t ms) {
    if (!ms) return;
    g_protectUntil = GetTickCount() + ms;
    if (!g_protectUntil) g_protectUntil = 1;
    Notice(1, ms);
    Log("arena: spawn protection for %.1f s", ms / 1000.f);
}
void EndProtection(const char* why) {
    if (!g_protectUntil) return;
    g_protectUntil = 0;
    Notice(1, 0);
    Log("arena: spawn protection ended (%s)", why);
}
void HealFull(void* pawn) {
    const float hp = Health(pawn), maxHp = FloatProp(pawn, "MaxHealth", 0.f);
    if (hp > 0.f && maxHp > 0.f && maxHp < 100000.f && hp < maxHp) SetFloatProp(pawn, "Health", maxHp);
}
bool TryMove(void* pawn, const FVector& at) {
    return MoveActorTo(pawn, Up(at, 10.f), false) || MoveActorTo(pawn, Up(at, 60.f), false);
}
// Moves the local player to the assigned point (or, if no room there, the nearest other candidate).
struct ContactWatch {
    bool on = false, facingDone = false, dealt = false;
    DWORD tick = 0;
    int32_t yaw = 0;
    float hp = 0.f;
} g_contact;
bool TeleportTo(const SpawnSetMsg& m) {
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn) return false;
    const FVector from = lp.location;
    FVector at = m.loc;
    bool ok = false;
    if (m.ring) {  // others were sent to this point: our ring slot around it first, then the point itself
        float dx = 0.f, dy = 0.f;
        SpawnRingOffset(m.ring, &dx, &dy);
        at = FVector{m.loc.X + dx, m.loc.Y + dy, m.loc.Z};
        ok = TryMove(lp.pawn, at);
        if (!ok) at = m.loc;
    }
    if (!ok) ok = TryMove(lp.pawn, at);
    if (!ok) {  // no room: next-nearest verified candidates (never a no-check move)
        EnsureCandidates();
        std::vector<std::pair<float, const Cand*>> alt;
        for (auto& c : g_cands)
            if (Dist2(c.loc, m.loc) > 1.f) alt.push_back({Dist2(c.loc, m.loc), &c});
        std::sort(alt.begin(), alt.end(), [](auto& a, auto& b) { return a.first < b.first; });
        for (size_t i = 0; i < alt.size() && i < 6 && !ok; ++i) {
            at = alt[i].second->loc;
            ok = TryMove(lp.pawn, at);
        }
    }
    if (!ok) {
        Log("arena: could not move to (%.0f, %.0f, %.0f) or nearby candidates (no room); staying at (%.0f, %.0f, %.0f)",
            m.loc.X, m.loc.Y, m.loc.Z, from.X, from.Y, from.Z);
        return false;
    }
    SetViewRotation(FRotator{0, m.yaw, 0});
    HealFull(lp.pawn);
    g_reviveGuardUntil = 0;  // spawn protection takes over
    g_contact = ContactWatch{};
    g_contact.on = true;
    g_contact.tick = GetTickCount();
    g_contact.yaw = m.yaw & 0xFFFF;
    g_contact.hp = Health(lp.pawn);
    g_spawnedThisMap = true;
    Log("arena: moved to %s (%.0f, %.0f, %.0f) from (%.0f, %.0f, %.0f) [%s, nearest enemy %.0f uu]",
        kSrcName[m.source < kSrcCount ? m.source : 0], at.X, at.Y, at.Z, from.X, from.Y, from.Z,
        kReasonName[m.reason < kRsCount ? m.reason : 0], m.enemyDist);
    StartProtection(m.protectMs);
    g_fall.on = true;
    g_fall.at = at;
    g_fall.tick = GetTickCount();
    g_fall.src = m.source;
    g_stuck = StuckCheck{};
    g_stuck.on = true;
    g_stuck.at = at;
    g_stuck.tick = GetTickCount();
    return true;
}

// Spawn metrics on every machine (own player): facing error 0.5 s after an arena spawn (controller yaw vs the
// assigned path yaw) and the time to the first contact (damage dealt or taken).
void CheckContact(const LocalPlayer& lp, DWORD now) {
    if (!g_contact.on || !lp.pawn) return;
    const float secs = (now - g_contact.tick) / 1000.f;
    // 150 ms: long enough for the view to be set, short enough that the autopilot (test driver) has not turned yet.
    if (!g_contact.facingDone && now - g_contact.tick > 150 && lp.controller) {
        g_contact.facingDone = true;
        FRotator r{};
        const int off = FindPropertyOffset(lp.controller, "Rotation");
        if (off >= 0 && Rd(U(lp.controller) + off, r)) {
            int d = ((r.Yaw - g_contact.yaw) & 0xFFFF);
            if (d > 32768) d -= 65536;
            Log("arena: spawn facing: assigned yaw %d, view yaw %d, error %.1f deg", g_contact.yaw, r.Yaw & 0xFFFF,
                fabsf(d * 360.f / 65536.f));
        }
    }
    const float hp = Health(lp.pawn);
    const char* what = g_contact.dealt ? "dealt damage" : hp < g_contact.hp - 0.5f ? "took damage" : nullptr;
    if (what) {
        Log("arena: first contact %.1f s after the spawn (%s)", secs, what);
        g_contact.on = false;
    } else if (secs > 180.f) {
        Log("arena: first contact: none within 180 s of the spawn");
        g_contact.on = false;
    } else if (hp > g_contact.hp) {
        g_contact.hp = hp;  // healed / refilled
    }
}

// A point that dropped a player: never used again on this map (host decides spawns: tell it).
void AddBadSpawn(const FVector& at, const char* who) {
    if (NearBad(at)) return;
    g_badSpawns.push_back(at);
    g_cands.clear();  // rebuilt without it on the next pick
    Log("arena: spawn point (%.0f, %.0f, %.0f) blacklisted on '%s' (%s; %u bad points)", at.X, at.Y, at.Z, g_map.c_str(),
        who, static_cast<unsigned>(g_badSpawns.size()));
}
// Fall check (every machine, its own player): within 3 s of an arena teleport, more than 600 uu
// below the point, or dead -> blacklist the point and (if still alive) respawn elsewhere at once.
void CheckFall(const LocalPlayer& lp, DWORD now) {
    if (!g_fall.on) return;
    if (!lp.pawn || now - g_fall.tick > 3000) {
        g_fall.on = false;
        return;
    }
    const float drop = g_fall.at.Z - lp.location.Z;
    const bool died = Health(lp.pawn) <= 0.f;
    if (drop <= 600.f && !died) return;
    g_fall.on = false;
    Log("arena: fall check: %s at (%.0f, %.0f, %.0f) dropped the player %.0f uu in %.1f s%s",
        kSrcName[g_fall.src < kSrcCount ? g_fall.src : 0], g_fall.at.X, g_fall.at.Y, g_fall.at.Z, drop,
        (now - g_fall.tick) / 1000.f, died ? " (died)" : "; respawning elsewhere now");
    AddBadSpawn(g_fall.at, "fall check");
    if (!IsHost() && IsNetActive()) {
        BadSpawnMsg b{kWire, {0, 0, 0}, g_mapHash, g_fall.at};
        SendMsg(kMsgBadSpawn, &b, sizeof(b), kToHost, true);
    }
    if (died) return;  // vanilla death, then the host's (new) spawn point
    const int offVel = FindPropertyOffset(lp.pawn, "Velocity");
    if (offVel >= 0) Wr(U(lp.pawn) + offVel, FVector{0.f, 0.f, 0.f});
    RequestSpawn(kRsRespawn);
}
void TryApplyPending() {
    if (!g_havePending) return;
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn || g_dead || Health(lp.pawn) <= 0.f) return;  // after the revive
    g_havePending = false;
    TeleportTo(g_pending);
}
void ApplyAssignment(const SpawnSetMsg& m) {
    if (m.mapHash != g_mapHash) {
        Log("arena: spawn point for another map ignored");
        return;
    }
    if (!Finite(m.loc)) return;
    g_pending = m;
    g_havePending = true;
    g_assignedRound = m.roundId;
    TryApplyPending();
    if (g_havePending) Log("arena: spawn point received while dead; used after the revive");
}

// The vanilla revive leaves the player in the closed chamber under the InResurrectionStation input
// context until the door is used; open it the vanilla way (pops the context), else pop it ourselves.
void ReleaseStation(void* pawn) {
    void* st = PtrProp(pawn, "ClosestResurrectionStation");
    bool opened = false;
    std::string state = "?";
    if (st && !Deleted(st) && FunctionParmsSize(st, L"OpenDoor") == 4) {
        void* parm[1] = {pawn};
        opened = CallFunction(st, L"OpenDoor", parm, sizeof(parm));
        FNameValue n{};
        if (FunctionParmsSize(st, L"GetStateName") == 8 && CallFunction(st, L"GetStateName", &n, sizeof(n)))
            state = NameEntryText(n);
    }
    const bool popped = state != "DoorOpening";
    if (popped) ExecConsole(L"POPINPUTCONTEXT InResurrectionStation");
    Log("arena: released Vita-Chamber %s (OpenDoor %d, state %s%s)", st ? ObjectName(st).c_str() : "None", opened,
        state.c_str(), popped ? ", input context popped directly" : "");
}

int StationCount(const FVector& from) {
    if (g_stationCount < 0) {
        g_stationCount = static_cast<int>(FindNearestActors("BaseResurrectionStation", from, 64).size());
        Log("arena: %d Vita-Chamber(s) on '%s'%s", g_stationCount, g_map.c_str(),
            g_stationCount ? "" : ": deaths in a match are revived by the mod (no game-over screen)");
    }
    return g_stationCount;
}

void ApplyPawnTweaks(void* pawn) {
    if (pawn != g_tweakPawn) {
        g_tweakPawn = pawn;
        g_origDelay = FloatProp(pawn, "ResurrectionDelay", -1.f);
        g_origFly = FloatProp(pawn, "TeleportEffectTime", -1.f);
        Log("arena: fast respawn: ResurrectionDelay %.2f -> %.2f, TeleportEffectTime %.2f -> %.2f", g_origDelay,
            g_set.respawnDelay, g_origFly, g_set.respawnFly);
    }
    const bool noStation = StationCount(ActorLoc(pawn)) == 0;
    if (g_origDelay >= 0.f && g_origDelay < 120.f)
        SetFloatProp(pawn, "ResurrectionDelay", noStation ? kNoStationDelay : g_set.respawnDelay);
    if (g_origFly > 0.f && g_origFly < 120.f) SetFloatProp(pawn, "TeleportEffectTime", g_set.respawnFly);
}
// ---- Co-op wait (user decision 2026-12-25, BS1 campaign co-op): on a level with no Vita-Chamber (7-BossFight), a dead
// player is not sent to game over / Entry. It waits as a spectator (camera on a living teammate; its body is the corpse
// the others see) until a teammate finishes the level: it comes back on the level change with its own state. When
// everyone in the level is dead, the host reloads its last save. The host's own death works the same way. Levels with
// a chamber keep the nearest-host rule (pvp.cpp HandleCoopDeathStation). "!arena coopwait force on" (test only, logged)
// treats the current level as one without a chamber.
bool g_cwForce = false;
bool CoopWaitWanted() {
    return IsNetActive() && GetNetStatus().peers > 0 && !PvpModesAnyMode() && !PvpEnabled() && !ServerModeActive();
}
bool CoopNoStation(void* pawn) { return g_cwForce || StationCount(ActorLoc(pawn)) == 0; }
// Horde keeps the vanilla timing, but a map without Vita-Chambers still must not end in game over.
// Horde 6-Slums 12:45 (user: "the one bot died and got kicked to the main menu"): with Vita-Chambers on the map the
// vanilla death still ended on the reload-save / exit-to-menu screen. Horde now always uses the mod's revive.
void ApplyNoStationDelay(void* pawn) {
    const bool coop = !PvpModesHordeActive();
    if (coop ? !CoopNoStation(pawn) : StationCount(ActorLoc(pawn)) != 0) return;
    if (pawn != g_tweakPawn) {
        g_tweakPawn = pawn;
        g_origDelay = FloatProp(pawn, "ResurrectionDelay", -1.f);
        g_origFly = FloatProp(pawn, "TeleportEffectTime", -1.f);
        Log(coop ? "arena: co-op on a level without a usable Vita-Chamber: ResurrectionDelay %.2f -> %.0f (a death waits as a "
                   "spectator, no game over)"
                 : "arena: Horde on a map without Vita-Chambers: ResurrectionDelay %.2f -> %.0f (the mod revives)",
            g_origDelay, kNoStationDelay);
    }
    if (g_origDelay >= 0.f && g_origDelay < 120.f) SetFloatProp(pawn, "ResurrectionDelay", kNoStationDelay);
}

// ---- Horde spectator (user 2026-12-22: "dead players should be a camera floating around rather than a playable
// character"): the dead pawn stays in its dying state (no body for the others: puppets.cpp hides it in Horde); the view
// follows a living teammate's body (PlayerController.SetViewTarget, behind view), the next one every 8 s.
bool g_hordeDown = false;
DWORD g_specAt = 0;
int g_specIdx = 0;
void SpectateNext(const LocalPlayer& lp) {
    if (!lp.controller) return;
    std::vector<std::pair<uint8_t, void*>> alive;
    for (auto& [id, b] : PuppetBodies())
        if (b && Health(b) > 0.f && GetBoolProp(b, "bHidden") != 1) alive.push_back({id, b});
    if (alive.empty()) return;
    auto& [id, b] = alive[static_cast<size_t>(g_specIdx++) % alive.size()];
    void* target = b;
    const bool ok = CallFunction(lp.controller, L"SetViewTarget", &target, sizeof(target));
    SetBoolProp(lp.controller, "bBehindView", true);
    Log("arena: spectating player %u (SetViewTarget -> %d)", id, ok);
}
// Free-fly (user: "a camera floating around"): the controller itself is the view target; WASD/arrows fly along the
// view, Space/Ctrl up/down, 700 uu/s, kept inside the walk graph's bounds + 600 uu. Fire (or F) toggles free / follow.
bool g_specFree = false;
float g_specLastT = 0.f;
void SpectateFrame(const LocalPlayer& lp) {
    if (!lp.controller) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    const bool focus = pid == GetCurrentProcessId();
    static bool fireWas = false;
    const bool fire = focus && ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) || (GetAsyncKeyState('F') & 0x8000));
    if (fire && !fireWas) {
        g_specFree = !g_specFree;
        if (g_specFree) {
            void* self = lp.controller;
            CallFunction(lp.controller, L"SetViewTarget", &self, sizeof(self));
            SetBoolProp(lp.controller, "bBehindView", false);
            FVector at = lp.location;
            at.Z += 120.f;
            struct { FVector v; uint32_t ret; } sp{at, 0};
            CallFunction(lp.controller, L"SetLocation", &sp, sizeof(sp));
        } else {
            g_specAt = 0;  // follow: next teammate now
        }
        Log("arena: spectator camera: %s", g_specFree ? "free-fly" : "follow");
    }
    fireWas = fire;
    if (!g_specFree) return;
    const float now = static_cast<float>(GetTickCount()) / 1000.f;
    float dt = now - g_specLastT;
    g_specLastT = now;
    if (dt <= 0.f || dt > 0.1f) dt = 0.016f;
    if (!focus) return;
    FRotator r{};
    const int offR = FindPropertyOffset(lp.controller, "Rotation"), offL = FindPropertyOffset(lp.controller, "Location");
    FVector loc{};
    if (offR < 0 || offL < 0 || !Rd(U(lp.controller) + offR, r) || !Rd(U(lp.controller) + offL, loc)) return;
    const float yaw = (r.Yaw & 0xFFFF) * 6.28318f / 65536.f, pitch = static_cast<float>(static_cast<int16_t>(r.Pitch & 0xFFFF)) * 6.28318f / 65536.f;
    const FVector fwd{cosf(yaw) * cosf(pitch), sinf(yaw) * cosf(pitch), sinf(pitch)}, right{-sinf(yaw), cosf(yaw), 0.f};
    auto k = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
    FVector m{};
    const float f = (k('W') || k(VK_UP) ? 1.f : 0.f) - (k('S') || k(VK_DOWN) ? 1.f : 0.f);
    const float st = (k('D') || k(VK_RIGHT) ? 1.f : 0.f) - (k('A') || k(VK_LEFT) ? 1.f : 0.f);
    const float up = (k(VK_SPACE) ? 1.f : 0.f) - (k(VK_CONTROL) ? 1.f : 0.f);
    m.X = fwd.X * f + right.X * st;
    m.Y = fwd.Y * f + right.Y * st;
    m.Z = fwd.Z * f + up;
    if (m.X == 0.f && m.Y == 0.f && m.Z == 0.f) return;
    FVector to{loc.X + m.X * 700.f * dt, loc.Y + m.Y * 700.f * dt, loc.Z + m.Z * 700.f * dt};
    EnsureGraph();
    if (!g_graph.empty()) {  // bounds: the walk graph's box + 600 uu
        static std::string boxMap;
        static FVector lo{}, hi{};
        if (boxMap != g_map) {
            boxMap = g_map;
            lo = hi = g_graph[0].p;
            for (auto& n : g_graph) {
                lo.X = (std::min)(lo.X, n.p.X), lo.Y = (std::min)(lo.Y, n.p.Y), lo.Z = (std::min)(lo.Z, n.p.Z);
                hi.X = (std::max)(hi.X, n.p.X), hi.Y = (std::max)(hi.Y, n.p.Y), hi.Z = (std::max)(hi.Z, n.p.Z);
            }
        }
        to.X = (std::max)(lo.X - 600.f, (std::min)(hi.X + 600.f, to.X));
        to.Y = (std::max)(lo.Y - 600.f, (std::min)(hi.Y + 600.f, to.Y));
        to.Z = (std::max)(lo.Z - 600.f, (std::min)(hi.Z + 600.f, to.Z));
    }
    struct { FVector v; uint32_t ret; } sp{to, 0};
    CallFunction(lp.controller, L"SetLocation", &sp, sizeof(sp));
}
void SpectateStop(const LocalPlayer& lp) {
    g_specFree = false;
    if (!lp.controller || !lp.pawn) return;
    void* target = lp.pawn;
    CallFunction(lp.controller, L"SetViewTarget", &target, sizeof(target));
    SetBoolProp(lp.controller, "bBehindView", false);
}
void ManualRevive(void* pawn, const char* why);
void HordeReviveNearTeammate(const LocalPlayer& lp) {
    // Next to the nearest living teammate (within 150-300 uu, collision-checked), else where we fell.
    float best = 1e18f;
    FVector at{};
    bool have = false;
    for (auto& [id, b] : PuppetBodies())
        if (b && Health(b) > 0.f && GetBoolProp(b, "bHidden") != 1) {
            const FVector l = ActorLoc(b);
            const float d = Dist2(l, lp.location);
            if (d < best) best = d, at = l, have = true;
        }
    if (!have) return;
    // Each player starts its ring at its own angle (13:11:51: two revived players landed on the same point).
    const float a0 = static_cast<float>(LocalPlayerId() % 4) * 1.5708f;
    for (float k = 0.f; k < 6.28f; k += 0.785f) {
        const float ang = a0 + k;
        FVector t{at.X + cosf(ang) * 180.f, at.Y + sinf(ang) * 180.f, at.Z};
        if (TryMove(lp.pawn, t)) {
            Log("arena: Horde revive next to a teammate at (%.0f, %.0f, %.0f)", t.X, t.Y, t.Z);
            return;
        }
    }
}

// Our own revive for a dead local player (no Vita-Chamber): what BaseResurrectionStation.
// ResurrectShockPlayer does minus the chamber (health, PrepareToResurrect: physics, Havok, input
// context NullInput popped, pause allowed, hands), then out of the Dying state (GotoState None).
void ManualRevive(void* pawn, const char* why) {
    g_manualReviveAt = 0;
    const float maxHp = FloatProp(pawn, "MaxHealth", 100.f);
    SetFloatProp(pawn, "Health", maxHp > 0.f && maxHp < 100000.f ? maxHp : 100.f);
    const bool prep = FunctionParmsSize(pawn, L"PrepareToResurrect") == 0 && CallFunction(pawn, L"PrepareToResurrect");
    bool state = false;
    const int need = FunctionParmsSize(pawn, L"GotoState");
    if (need >= 0 && need <= 32) {
        uint8_t parms[32] = {};  // NewState None, Label None
        state = CallFunction(pawn, L"GotoState", parms, sizeof(parms));
    }
    const int offVel = FindPropertyOffset(pawn, "Velocity");
    if (offVel >= 0) Wr(U(pawn) + offVel, FVector{0.f, 0.f, 0.f});
    g_manualRevived = true;
    Log("arena: revived by the mod (%s): health %.0f, PrepareToResurrect %d, GotoState(None) %d (parms %d)", why,
        Health(pawn), prep, state, need);
}

// ---- Co-op wait: the frame part (see CoopWaitWanted) ----------------------------------------------
bool g_cwWaiting = false;
std::string g_cwMap;
void* g_cwPawn = nullptr;
DWORD g_cwSince = 0, g_cwWipeSince = 0, g_cwReloadAt = 0;
float g_cwPrevHp = 1.f;
void* g_cwPrevPawn = nullptr;
void CoopWaitEnd(const LocalPlayer& lp, const char* why) {
    g_cwWaiting = false;
    SpectateStop(lp);
    const float hp = lp.pawn ? Health(lp.pawn) : -1.f;
    if (lp.pawn && hp <= 0.f) ManualRevive(lp.pawn, why);
    Log("coop wait: back (%s) on '%s' after %.0f s: health %.0f -> %.0f", why, g_map.c_str(), (GetTickCount() - g_cwSince) / 1000.f,
        hp, lp.pawn ? Health(lp.pawn) : -1.f);
}
// Host: everyone in the level is dead (no living teammate here) on a level with no chamber -> reload the last save.
void CoopWipeCheck(const LocalPlayer& lp, DWORD now) {
    if (!IsHost() || !CoopWaitWanted() || StoryEndGameActive() || !lp.pawn || Health(lp.pawn) > 0.f || !CoopNoStation(lp.pawn)) {
        g_cwWipeSince = 0;
        return;
    }
    int alive = 0, dead = 0;
    for (auto& r : RemotePlayers()) {
        if (r.ageMs > 5000 || _stricmp(r.map.c_str(), g_map.c_str()) != 0) continue;
        if (r.flags & kPlayerDead) ++dead;
        else ++alive;
    }
    if (alive) {
        g_cwWipeSince = 0;
        return;
    }
    if (!g_cwWipeSince) {
        g_cwWipeSince = now;
        Log("coop wait: everyone in '%s' is dead (the host and %d teammate(s); none alive here): the host reloads its last save in 4 s",
            g_map.c_str(), dead);
    }
    if (now - g_cwWipeSince < 4000 || (g_cwReloadAt && now - g_cwReloadAt < 60000)) return;
    g_cwReloadAt = now;
    const std::wstring save = NewestSaveName();
    if (save.empty()) {
        // Never leave the session with every player bodiless: no save to load, so the host stands up where it fell.
        Log("coop wait: no save to reload: the host is revived where it fell");
        ManualRevive(lp.pawn, "everyone dead and no save to reload");
        return;
    }
    const std::wstring cmd = L"LOADGAME " + save;
    const bool ok = ExecConsole(cmd.c_str());
    Log("coop wait: everyone dead: 'LOADGAME %ls' (the host's last save) -> %d", save.c_str(), ok);
}
void CoopWaitFrame(const LocalPlayer& lp, DWORD now) {
    const float hp = Health(lp.pawn);
    if (lp.pawn != g_cwPrevPawn) {
        g_cwPrevPawn = lp.pawn;
        g_cwPrevHp = hp;
    }
    if (g_cwWaiting) {
        if (lp.pawn != g_cwPawn || _stricmp(g_map.c_str(), g_cwMap.c_str()) != 0) {
            CoopWaitEnd(lp, _stricmp(g_map.c_str(), g_cwMap.c_str()) != 0 ? "level change" : "new pawn (load)");
        } else if (hp > 0.f) {
            CoopWaitEnd(lp, "revived by the game");
        } else if (!IsNetActive()) {
            CoopWaitEnd(lp, "disconnected: no teammate to wait for");
        } else {
            SpectateFrame(lp);
            if (!g_specFree && static_cast<int32_t>(now - g_specAt) >= 0) {
                g_specAt = now + 8000;  // the next living teammate every 8 s
                SpectateNext(lp);
            }
        }
    } else if (g_cwPrevHp > 0.f && hp <= 0.f && CoopWaitWanted() && CoopNoStation(lp.pawn)) {
        g_cwWaiting = true;
        g_cwMap = g_map;
        g_cwPawn = lp.pawn;
        g_cwSince = now;
        g_specAt = now + 2000;
        g_specIdx = 0;
        g_specFree = false;
        Log("coop wait: died on '%s' with no usable Vita-Chamber%s: spectating a living teammate until one finishes the level "
            "(everyone dead: the host reloads its last save)",
            g_map.c_str(), g_cwForce ? " (forced: !arena coopwait force)" : "");
    }
    g_cwPrevHp = hp;
    CoopWipeCheck(lp, now);
}

// Stuck check (every machine, its own player): after an arena teleport, once movement is free, the
// movement keys held for 3 s in all without the player moving 50 uu -> blacklist the point, respawn.
bool MoveKeysHeld() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    if (pid != GetCurrentProcessId()) return false;
    static const int kKeys[] = {'W', 'A', 'S', 'D', VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT};
    for (int vk : kKeys)
        if (GetAsyncKeyState(vk) & 0x8000) return true;
    return false;
}
void CheckStuck(const LocalPlayer& lp, DWORD now) {
    if (!g_stuck.on) return;
    if (!lp.pawn || g_dead || now - g_stuck.tick > 45000) {
        g_stuck.on = false;
        return;
    }
    if (PvpModesArenaPhase() == 2) return;  // countdown: movement is held on purpose
    if (!g_stuck.freeSince) {
        g_stuck.freeSince = now;
        g_stuck.last = lp.location;
        g_stuck.lastSample = now;
        return;
    }
    if (now - g_stuck.freeSince > 20000) {  // moved around fine (or never tried): stop watching
        g_stuck.on = false;
        return;
    }
    if (Dist2(lp.location, g_stuck.last) > 50.f * 50.f) {  // it moves
        g_stuck.on = false;
        return;
    }
    const DWORD dt = now - g_stuck.lastSample;
    g_stuck.lastSample = now;
    if (MoveKeysHeld()) g_stuck.heldMs += dt;
    if (g_stuck.heldMs < 3000) return;
    g_stuck.on = false;
    Log("arena: stuck check: movement keys held %.1f s at (%.0f, %.0f, %.0f) without moving 50 uu (spawn point (%.0f, "
        "%.0f, %.0f)); respawning elsewhere",
        g_stuck.heldMs / 1000.f, lp.location.X, lp.location.Y, lp.location.Z, g_stuck.at.X, g_stuck.at.Y, g_stuck.at.Z);
    AddBadSpawn(g_stuck.at, "stuck check");
    if (Dist2(lp.location, g_stuck.at) > 100.f * 100.f) AddBadSpawn(lp.location, "stuck check (where it ended)");
    if (!IsHost() && IsNetActive()) {
        BadSpawnMsg b{kWire, {0, 0, 0}, g_mapHash, g_stuck.at};
        SendMsg(kMsgBadSpawn, &b, sizeof(b), kToHost, true);
    }
    const int offVel = FindPropertyOffset(lp.pawn, "Velocity");
    if (offVel >= 0) Wr(U(lp.pawn) + offVel, FVector{0.f, 0.f, 0.f});
    if (PvpModesHordeActive()) {
        g_hordeMoveDue = true;  // Horde has no host spawn system: move ourselves again
        return;
    }
    RequestSpawn(kRsRespawn);
}

}  // namespace
bool ArenaHordeDown() { return g_hordeDown; }
bool ArenaCoopWaiting() { return g_cwWaiting; }
void ArenaReportStuck(const char* why) {
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn || g_dead || PvpModesArenaPhase() != 3) return;
    Log("arena: %s at (%.0f, %.0f, %.0f); marking the spot bad and respawning elsewhere", why, lp.location.X, lp.location.Y,
        lp.location.Z);
    AddBadSpawn(lp.location, "no route");
    if (!IsHost() && IsNetActive()) {
        BadSpawnMsg b{kWire, {0, 0, 0}, g_mapHash, lp.location};
        SendMsg(kMsgBadSpawn, &b, sizeof(b), kToHost, true);
    }
    if (PvpModesHordeActive()) {
        g_hordeMoveDue = true;
        return;
    }
    RequestSpawn(kRsRespawn);
}
namespace {

void HordeArrivalFrame(const LocalPlayer& lp, DWORD now) {
    const int st = PvpModesStateCode();
    if (!PvpModesHordeActive() || st < 1 || st > 3 || !lp.pawn || g_dead || Health(lp.pawn) <= 0.f) return;
    if (!g_hordeArrive) {
        g_hordeArrive = now;
        return;
    }
    if (g_hordePlaced && !g_hordeMoveDue) return;
    if (now - g_hordeArrive < 2000) return;  // let the level settle
    g_hordePlaced = true;
    g_hordeMoveDue = false;
    EnsureCandidates();
    std::vector<std::pair<float, const Cand*>> pool;
    for (auto& c : g_cands) {
        if (NearBad(c.loc)) continue;
        const float d = sqrtf(Dist2(c.loc, lp.location));
        if (d < 1000.f) continue;
        pool.push_back({fabsf(d - 1500.f) + (d > 4000.f ? 100000.f : 0.f), &c});
    }
    std::sort(pool.begin(), pool.end(), [](auto& a, auto& b) { return a.first < b.first; });
    if (pool.empty()) {
        Log("arena: horde: no spawn point 1000+ uu from the start spot (%u candidates); staying",
            static_cast<unsigned>(g_cands.size()));
        return;
    }
    // Same order on every machine (players arrive at the same spot), so they end up together.
    const FVector from = lp.location;
    // 2026-12-25 (3-client Horde, 2-Fisheries): both guests arrived at the same spot, took the same Vita-Chamber point
    // and stood inside each other for the whole match (0 uu moved, 0 kills). Each player stands 110 uu from the point in
    // its own direction (by player id; the host keeps the point).
    const uint8_t me = LocalPlayerId();
    for (size_t i = 0; i < pool.size() && i < 8; ++i) {
        Cand c = *pool[i].second;
        if (me) {
            const float ang = 2.0943951f * static_cast<float>((me - 1) % 3) + 0.5f * static_cast<float>((me - 1) / 3);
            FVector off{c.loc.X + cosf(ang) * 110.f, c.loc.Y + sinf(ang) * 110.f, c.loc.Z};
            if (TryMove(lp.pawn, off)) c.loc = off;
            else if (!TryMove(lp.pawn, c.loc)) continue;
        } else if (!TryMove(lp.pawn, c.loc)) continue;
        SetViewRotation(FRotator{0, c.yaw, 0});
        g_spawnedThisMap = true;
        g_fall.on = true;
        g_fall.at = c.loc;
        g_fall.tick = now;
        g_fall.src = c.src;
        g_stuck = StuckCheck{};
        g_stuck.on = true;
        g_stuck.at = c.loc;
        g_stuck.tick = now;
        Log("arena: horde: moved out of the start spot (%.0f, %.0f, %.0f) to %s (%.0f, %.0f, %.0f), %.0f uu away",
            from.X, from.Y, from.Z, kSrcName[c.src < kSrcCount ? c.src : 0], c.loc.X, c.loc.Y, c.loc.Z,
            sqrtf(Dist2(c.loc, from)));
        return;
    }
    Log("arena: horde: no room at the 8 best spawn points; staying");
}

// ShockPlayer.ResurrectionDelay is saved with the game: a save made while the mod's 3600 s "no chamber" delay was set
// (7-BossFight 12:03: the guest loaded the host's save with 3600 in it) would carry it into a level with chambers, and a
// death there would never reach the chamber. The vanilla value (4.8 s) is put back wherever the mod does not want it.
constexpr float kVanillaResDelay = 4.8f;
void FixCarriedDelay(void* pawn) {
    const float d = pawn ? FloatProp(pawn, "ResurrectionDelay", -1.f) : -1.f;
    if (d < 120.f || Health(pawn) <= 0.f) return;
    SetFloatProp(pawn, "ResurrectionDelay", kVanillaResDelay);
    Log("arena: ResurrectionDelay %.0f carried in by a save (the mod's no-chamber delay) -> %.1f (vanilla)", d, kVanillaResDelay);
}
void RestorePawnTweaks() {
    if (!g_tweakPawn) {
        static DWORD at = 0;
        if (GetTickCount() - at > 2000) {
            at = GetTickCount();
            FixCarriedDelay(ReadLocalPlayer().pawn);
        }
        return;
    }
    LocalPlayer lp = ReadLocalPlayer();
    if (g_origDelay >= 120.f) g_origDelay = kVanillaResDelay;
    if (lp.pawn == g_tweakPawn) {
        if (g_origDelay >= 0.f && g_origDelay < 120.f) SetFloatProp(g_tweakPawn, "ResurrectionDelay", g_origDelay);
        if (g_origFly > 0.f && g_origFly < 120.f) SetFloatProp(g_tweakPawn, "TeleportEffectTime", g_origFly);
        Log("arena: respawn timing restored (%.2f / %.2f)", g_origDelay, g_origFly);
    }
    g_tweakPawn = nullptr;
}

void LocalFrame(const LocalPlayer& lp, DWORD now, bool active) {
    if (lp.pawn != g_trackedPawn) {
        g_trackedPawn = lp.pawn;
        g_prevHp = lp.pawn ? Health(lp.pawn) : 1.f;
        g_dead = lp.pawn && g_prevHp <= 0.f;
        g_aliveSince = now;
    }
    if (!lp.pawn || ServerModeActive()) return;
    const float hp = Health(lp.pawn);
    if (g_prevHp > 0.f && hp <= 0.f) {
        g_dead = true;
        g_deathTick = now;
        g_havePending = false;  // a point chosen before the death is stale
        if (g_protectUntil) EndProtection("died");
        g_manualRevived = false;
        g_manualFallbackTried = false;
        g_manualReviveAt = 0;
        const bool modeOn = (active && g_set.spawns) || PvpModesHordeActive();
        if (PvpModesHordeActive()) {
            // User 2026-12-22 (horde rules): "Once all players die is when the match ends. If a round is cleared dead
            // players should come back to life." Down for the rest of the wave (spectator camera on a living teammate),
            // revived when the wave is cleared; the host ends the match on a wipe.
            g_hordeDown = true;
            g_specAt = now + 2000;
            Log("arena: down in Horde wave: spectating until the wave is cleared (no game-over screen)");
        } else if (modeOn && StationCount(lp.location) == 0) {
            g_manualReviveAt = now + static_cast<DWORD>((g_set.respawnDelay + g_set.respawnFly) * 1000.f);
            Log("arena: died (%s); the mod revives in %.1f s (no game-over screen)",
                PvpModesHordeActive() ? "Horde" : "map without Vita-Chambers", g_set.respawnDelay + g_set.respawnFly);
        } else if (active && g_set.spawns) {
            Log("arena: died; vanilla death runs (~%.1f s), then the host's spawn point", g_set.respawnDelay + g_set.respawnFly);
        }
    }
    if (g_dead && hp <= 0.f && g_hordeDown) {
        if (!PvpModesHordeWaveActive()) {  // wave cleared (intermission), or the match is over
            g_hordeDown = false;
            SpectateStop(lp);
            ManualRevive(lp.pawn, "Horde wave cleared");
            HordeReviveNearTeammate(lp);
        } else {
            SpectateFrame(lp);
            if (!g_specFree && static_cast<int32_t>(now - g_specAt) >= 0) {
                g_specAt = now + 8000;  // next living teammate every 8 s
                SpectateNext(lp);
            }
        }
    } else if (g_dead && hp <= 0.f) {
        if (g_manualReviveAt && static_cast<int32_t>(now - g_manualReviveAt) >= 0) {
            ManualRevive(lp.pawn, PvpModesHordeActive() ? "Horde" : "no Vita-Chamber on this map");
        } else if (!g_manualReviveAt && !g_manualFallbackTried && ((active && g_set.spawns) || PvpModesHordeActive()) &&
                   now - g_deathTick > static_cast<DWORD>((g_set.respawnDelay + g_set.respawnFly) * 1000.f) + 10000) {
            g_manualFallbackTried = true;  // the vanilla revive never came (game-over path?): ours
            ManualRevive(lp.pawn, "vanilla revive did not happen within 10 s");
        }
    }
    if (g_dead && hp > 0.f) {
        g_dead = false;
        g_aliveSince = now;
        Log("arena: revived after %.1f s (%s)", (now - g_deathTick) / 1000.f, g_manualRevived ? "by the mod" : "Vita-Chamber");
        if (active && g_set.spawns) {
            if (!g_manualRevived) ReleaseStation(lp.pawn);
            HealFull(lp.pawn);
            g_reviveGuardUntil = now + 4000;  // until the spawn teleport (or 4 s)
            RequestSpawn(kRsRespawn);
        }
    }
    if (hp <= 0.f) g_aliveSince = now;
    g_prevHp = hp;
    TryApplyPending();
    if (!active || !g_set.spawns || g_dead) return;
    // Countdown: the host assigns everyone; ask if nothing came.
    const uint16_t round = PvpModesRoundId();
    if (PvpModesArenaPhase() == 2) {
        if (g_countdownRound != round) {
            g_countdownRound = round;
            g_countdownSeen = now;
            g_countdownAsked = false;
        }
        if (!g_countdownAsked && g_assignedRound != round && now - g_countdownSeen > 3000) {
            g_countdownAsked = true;
            RequestSpawn(kRsFallback);
        }
    }
    // Joined (or loaded) while a match runs: one spawn far from the others.
    if (PvpModesArenaPhase() == 3 && !g_spawnedThisMap && !g_lateAsked && now - g_aliveSince > 3000) {
        g_lateAsked = true;
        RequestSpawn(kRsLateJoin);
    }
}

// ---- Clearing ------------------------------------------------------------------------------------
// Messages that always reach the scripts during a match: level start / load set the level up (the
// arrival bulkheads on 3-Arcadia, 3-Market and 7-Gauntlet are opened by MessageLevelStarted scripts;
// blocking them trapped Horde players in the arrival room), and reactive-actor reactions (ice melted,
// debris burnt) open paths.
const char* const kScriptMsgAllowed[] = {"MessageLevelStarted", "MessageSavegameRestored", "MessageRAReacted", nullptr};
bool OnScriptMessage(void* self, void* /*func*/, void* parms) {
    if (!g_blockScriptsNow) return false;
    void* msgObj = nullptr;
    if (parms) Rd(U(parms), msgObj);
    if (msgObj)
        for (const char* const* m = kScriptMsgAllowed; *m; ++m)
            if (IsA(msgObj, *m)) {
                static int allowLogged = 0;
                if (allowLogged++ < 20)
                    Log("arena: let script %s have %s (level setup)", ObjectPath(self).c_str(), *m);
                return false;
            }
    ++g_clear.blocked;
    if (g_blockLogged < 40 || g_clear.blocked % 100 == 0) {
        ++g_blockLogged;
        void* msg = nullptr;
        if (parms) Rd(U(parms), msg);
        Log("arena: blocked script %s message %s (%u blocked so far)", ObjectPath(self).c_str(),
            msg ? ClassName(msg).c_str() : "?", g_clear.blocked);
    }
    return true;
}

void HookScripts(void* level) {
    if (!g_set.blockScripts) return;
    if (!ScriptHookInstalled() && !EnsureScriptHook()) return;
    int n = 0, added = 0;
    for (void* s : ScanObjectsOfClass("Script", 20000)) {
        if (ReadPtr(s, 0xFC) != level) continue;  // Actor.XLevel: this level's scripts only
        ++n;
        void* f = FindFunctionObject(s, L"onMessage");
        if (!f || g_scriptFuncs.count(f)) continue;
        g_scriptFuncs.insert(f);
        HookScriptFunction(f, &OnScriptMessage);
        ++added;
        Log("arena: watching %s (story events are blocked during matches)", ObjectPath(f).c_str());
    }
    g_clear.scripts = n;
    if (added) Log("arena: %d scripts in the level, %u onMessage functions hooked", n, static_cast<unsigned>(g_scriptFuncs.size()));
}

bool RemoveEnemy(void* a) {
    const std::string name = ObjectName(a), cls = ClassName(a);
    void* ctrl = PtrProp(a, "Controller");
    uint8_t parms[16] = {};
    const bool called = CallFunction(a, L"Destroy", parms, sizeof(parms));
    if (Deleted(a)) {
        if (ctrl && !Deleted(ctrl) && PtrProp(ctrl, "Pawn") != a) {
            memset(parms, 0, sizeof(parms));
            CallFunction(ctrl, L"Destroy", parms, sizeof(parms));
        }
        ++g_clear.destroyed;
        if (g_removeLogged++ < 60) Log("arena: removed %s (%s)", name.c_str(), cls.c_str());
        return true;
    }
    // Still there: freeze, hide and park it far below the level.
    uint8_t lod[4] = {0, 0, 0, 0};
    const bool l = CallFunction(a, L"setAILOD", lod, sizeof(lod));
    int32_t vis = 0;
    CallFunction(a, L"SetVisionState", &vis, sizeof(vis));
    uint32_t hidden = 1;
    CallFunction(a, L"SetHidden", &hidden, sizeof(hidden));
    ActorSetCollision(a, false, false);
    ActorSetPhysics(a, 0);
    const int offNoDmg = FindPropertyOffset(a, "bDoNotTakeAnyDamage");
    if (offNoDmg == 0x74C) {
        uint32_t v = 0;
        if (Rd(U(a) + offNoDmg, v)) Wr(U(a) + offNoDmg, v | 0x2u);
    }
    const bool moved = MoveActorTo(a, Up(ActorLoc(a), -60000.f), true);
    g_retired[a] = name;
    ++g_clear.retired;
    if (g_removeLogged++ < 60)
        Log("arena: %s (%s) did not go away (Destroy call %d): retired (AI LOD 0 %d, hidden, no collision, moved %d)",
            name.c_str(), cls.c_str(), called, l, moved);
    return true;
}

void* SpawningManager(void* pawn) {
    void* level = PtrProp(pawn, "Level");
    void* mgr = level ? PtrProp(level, "SpawningManager") : nullptr;
    return mgr && IsA(mgr, "SpawningManager") ? mgr : nullptr;
}
void DisableSpawners(void* pawn) {
    void* mgr = SpawningManager(pawn);
    const int off = mgr ? FindPropertyOffset(mgr, "SpawningZones") : -1;
    if (off < 0) return;
    uintptr_t data = 0;
    int32_t num = 0;
    if (!Rd(U(mgr) + off, data) || !Rd(U(mgr) + off + 4, num) || num <= 0 || num > 512) return;
    int n = 0;
    for (int32_t i = 0; i < num; ++i) {
        void* z = nullptr;
        if (!Rd(data + i * 4, z) || !z || !IsA(z, "SpawnZoneInfo")) continue;
        ZoneSave s{};
        s.offAgg = FindPropertyOffset(z, "DesiredAggressorCount");
        s.offProt = FindPropertyOffset(z, "DesiredProtectorCount");
        s.offBits = FindPropertyOffset(z, "bAggressorRepopulationEnabled");
        if (s.offAgg < 0) s.offAgg = 0x48;  // classdump (non-actor object: exact)
        if (s.offProt < 0) s.offProt = 0x58;
        if (s.offBits < 0) s.offBits = 0x68;
        const uintptr_t b = U(z);
        if (!g_zones.count(z)) {
            if (!Rd(b + s.offAgg, s.agg) || !Rd(b + s.offProt, s.prot) || !Rd(b + s.offBits, s.bits)) continue;
            g_zones[z] = s;
            Log("arena: spawn zone %s disabled (splicers %d-%d, protectors %d-%d, repopulation bits %x)",
                ObjectName(z).c_str(), s.agg.lo, s.agg.hi, s.prot.lo, s.prot.hi, s.bits & 3);
        }
        const IntRange zero{0, 0};
        Wr(b + s.offAgg, zero);
        Wr(b + s.offProt, zero);
        uint32_t bits = 0;
        if (Rd(b + s.offBits, bits)) Wr(b + s.offBits, bits & ~3u);  // bAggressor/bProtectorRepopulationEnabled
        ++n;
    }
    g_clear.zones = n;
}
void RestoreSpawners() {
    if (g_zones.empty()) return;
    int n = 0;
    for (auto& [z, s] : g_zones) {
        const uintptr_t b = U(z);
        IntRange cur{-1, -1};
        if (!Rd(b + s.offAgg, cur) || cur.lo != 0 || cur.hi != 0) continue;  // gone or changed by someone else
        Wr(b + s.offAgg, s.agg);
        Wr(b + s.offProt, s.prot);
        uint32_t bits = 0;
        if (Rd(b + s.offBits, bits)) Wr(b + s.offBits, (bits & ~3u) | (s.bits & 3u));
        ++n;
    }
    Log("arena: %d of %u spawn zones restored", n, static_cast<unsigned>(g_zones.size()));
    g_zones.clear();
}

bool CallBool(void* obj, const wchar_t* fn, bool& out) {
    if (FunctionParmsSize(obj, fn) != 4) return false;
    int32_t r = 0;
    if (!CallFunction(obj, fn, &r, sizeof(r))) return false;
    out = r != 0;
    return true;
}
void OpenDoors() {
    if (!g_set.openDoors) return;
    for (void* d : LevelDoors()) {
        if (g_doorsDone.count(d)) continue;
        bool locked = false;
        if (!CallBool(d, L"IsLocked", locked)) continue;
        g_doorsDone.insert(d);
        if (!locked) continue;
        const int off = FindPropertyOffset(d, "bBroken");
        uint32_t bits = 0;
        if (off == 0x4C0 && Rd(U(d) + off, bits) && (bits & 0x2)) {  // ShockDoor bBroken (classdump bit 0x2)
            ++g_clear.doorsBroken;
            Log("arena: door %s is locked but broken; left alone", ObjectName(d).c_str());
            continue;
        }
        ScopedNoScriptHooks quiet;  // every machine opens its own doors; the door module must not relay it
        const bool u = CallFunction(d, L"unlock");
        bool still = true;
        CallBool(d, L"IsLocked", still);
        const bool o = !still && CallFunction(d, L"OpenAndHold");
        if (!still) ++g_clear.doorsUnlocked;
        Log("arena: door %s unlocked %d (locked now %d), held open %d", ObjectName(d).c_str(), u, still, o);
    }
}

// ---- Unlock the whole level (FFA, TDM and Horde; coop.ini [Match] UnlockAll, alias OpenAllDoors) ----
// Story maps are gated: locked, unpowered and broken doors, scripted gates (Movers), ice/debris
// props and scripted invisible walls keep players in the intro section. While a match round runs,
// every machine unlocks its own copy of the level the same way (nothing is relayed). Doors are
// repaired, unlocked, made openable, their fuse-box (power) requirement cleared and ice/planks on them
// removed, once; after that they work normally (open when someone walks up or uses them, close again).
// A door still locked after 3 tries 2 s apart is made passable as a last resort (its models lose
// collision and are hidden). Every 12 s a cheap pass re-unlocks doors that became locked again.
// Gate-like Movers are sent to their open keyframe once (made passable if they never left keyframe 0
// 6 s later). Ice/debris props and BlockingVolumes that the map's scripts switch on/off
// (ActionChangeCollision targets) lose collision, once, at match start. Left alone: anything near a
// bathysphere or a travel Teleporter, lifts/platforms/other Movers that do not look like gates, static
// level geometry (permanent rubble, map boundaries) and every BlockingVolume no script toggles. Nothing
// is held open and nothing runs per second; a map change starts over.
const char* const kExitWords[] = {"bathysphere", "bathy", "transit", "train", "tram", "metro", "elevator",
                                  "lift", "exit", "teleporter", "travel", nullptr};
const char* const kGateWords[] = {"gate", "gates", "door", "doors", "shutter", "grate", "grating", "bulkhead",
                                  "hatch", "barrier", "bars", "cage", "portcullis", "fence", "blast", "blocker",
                                  "wall", "security", nullptr};
const char* const kDebrisWords[] = {"ice", "iced", "frozen", "debris", "rubble", "plank", "planks", "board",
                                    "boards", "barricade", "junk", "collapse", "collapsed", "wreck", "wreckage",
                                    "blocker", "blockage", "rocks", "girder", "cavein", nullptr};
constexpr float kExitRadius = 1200.f;

struct OpenItem {
    bool seen = false, refused = false, done = false, forced = false;
    int tries = 0;
    DWORD next = 0;
};
struct OpenStats {
    int doors = 0, unlockedDoors = 0, alreadyUsable = 0, unlocked = 0, unbroken = 0, madeOpenable = 0, power = 0,
        attachments = 0, forced = 0, relocked = 0, doorExit = 0;
    int movers = 0, moversOpen = 0, moversForced = 0, moverExit = 0, moverNotGate = 0, moverKeys = 0, animated = 0;
    int volumes = 0, volumesOff = 0, volumesLeft = 0, volumeExit = 0;
    int debrisOff = 0, debrisExit = 0, debrisStatic = 0, targetsNotDebris = 0;
    int scriptTargets = 0, levelChanges = 0, heldOpen = 0, doorLike = 0;
};
struct OpenAll {
    bool loaded = false, moversChecked = false;
    int loadStep = 0, bathy = 0, tele = 0;
    std::string maps;
    DWORD started = 0, lastDoors = 0, lastRecheck = 0, lastScripts = 0, lastReport = 0, lastRebuild = 0, moverCheckAt = 0;
    int blockerPasses = 0;
    std::map<void*, OpenItem> doors, movers;
    std::vector<void*> gates;                    // gate movers sent to keyframe 1 (checked once later)
    std::map<void*, std::vector<void*>> models;  // door -> its DoorModel pieces
    std::set<void*> cleared;
    std::vector<FVector> exits;
    std::set<std::string> targets;  // ActionChangeCollision Target names (lower case)
    std::map<std::string, int> doorClasses;
    OpenStats st, reported;
    int refuseLogged = 0, actionLogged = 0;
    bool changed = false;
    PerfStat perf;
};
OpenAll g_open;
int g_openIni = -1;
DWORD g_openIniRead = 0;

// [Match] ArenaHoldDoorsOpen (1): unlocked doors are opened and held open for the match.
bool HoldDoorsOpen() {
    static int v = -1;
    static DWORD at = 0;
    if (v < 0 || GetTickCount() - at > 5000) {
        at = GetTickCount();
        v = GetPrivateProfileIntW(L"Match", L"ArenaHoldDoorsOpen", 1, ConfigPath().c_str()) != 0 ? 1 : 0;
    }
    return v == 1;
}
bool OpenAllSetting() {
    const DWORD now = GetTickCount();
    if (g_openIni < 0 || now - g_openIniRead > 5000) {
        g_openIniRead = now;
        const std::wstring ini = ConfigPath();
        int v = GetPrivateProfileIntW(L"Match", L"UnlockAll", -1, ini.c_str());
        if (v < 0) v = GetPrivateProfileIntW(L"Match", L"OpenAllDoors", 1, ini.c_str());  // older name
        g_openIni = v != 0 ? 1 : 0;
    }
    return g_openIni == 1;
}
// A round of FFA, TDM or Horde is in warmup, countdown or match.
bool OpenAllWanted() {
    const int mode = PvpModesLoadoutMode(), st = PvpModesStateCode();
    return mode >= 1 && mode <= 3 && st >= 1 && st <= 3 && OpenAllSetting();
}

std::string Lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}
// Words of a name: split at non-letters, digits and lower->Upper (camelCase), lower-cased.
void AddTokens(const std::string& s, std::vector<std::string>& out) {
    std::string cur;
    auto flush = [&] {
        if (!cur.empty()) out.push_back(cur);
        cur.clear();
    };
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (!isalpha(c)) {
            flush();
            continue;
        }
        if (isupper(c) && !cur.empty() && islower(static_cast<unsigned char>(s[i - 1]))) flush();
        cur += static_cast<char>(tolower(c));
    }
    flush();
}
bool HasWord(const std::vector<std::string>& toks, const char* const* words) {
    for (auto& t : toks)
        for (const char* const* w = words; *w; ++w) {
            const size_t n = strlen(*w);
            if (t == *w || (n >= 5 && t.compare(0, n, *w) == 0)) return true;
        }
    return false;
}
// Name, Tag and static mesh (with its package groups) of an actor, for the word lists.
std::string Describe(void* a) {
    std::string d = ObjectName(a);
    const std::string tag = GetNameProp(a, "Tag");
    if (!tag.empty() && Lower(tag) != "none") d += " " + tag;
    if (void* m = PtrProp(a, "StaticMesh")) d += " " + ObjectPath(m);
    return d;
}
std::vector<std::string> Words(const std::string& d) {
    std::vector<std::string> t;
    AddTokens(d, t);
    return t;
}
bool NearExit(const FVector& l) {
    for (auto& e : g_open.exits)
        if (Dist2(e, l) < kExitRadius * kExitRadius) return true;
    return false;
}
bool ReadFStr(void* obj, const char* prop, std::string& out) {
    const int off = FindPropertyOffset(obj, prop);
    uintptr_t data = 0;
    int num = 0;
    out.clear();
    if (off < 0 || !Rd(U(obj) + off, data) || !Rd(U(obj) + off + 4, num) || !data || num <= 1 || num > 256)
        return false;
    for (int i = 0; i < num - 1; ++i) {
        wchar_t c = 0;
        if (!Rd(data + static_cast<uintptr_t>(i) * 2, c)) break;
        out += c < 128 ? static_cast<char>(c) : '?';
    }
    return !out.empty();
}
// Collision flags (Actor +0x2F8: bCollideActors 0x1, bBlockActors 0x4, bBlockPlayers 0x8) and
// bStatic (+0xCC 0x20), verified against the reflected offsets.
bool Blocks(void* a) {
    uint32_t bits = 0;
    if (FindPropertyOffset(a, "bCollideActors") != 0x2F8 || !Rd(U(a) + 0x2F8, bits)) return false;
    return (bits & 0x1) && (bits & 0xC);
}
bool IsStaticActor(void* a) {
    uint32_t bits = 0;
    return FindPropertyOffset(a, "bStatic") == 0xCC && Rd(U(a) + 0xCC, bits) && (bits & 0x20);
}
void MakePassable(void* a) {
    ActorSetCollision(a, false, false);
    uint32_t hidden = 1;
    CallFunction(a, L"SetHidden", &hidden, sizeof(hidden));
}
void Refuse(const char* kind, void* a, const std::string& why) {
    if (g_open.refuseLogged++ >= 60) return;
    Log("arena: unlock-all: left %s %s alone: %s", kind, ObjectName(a).c_str(), why.c_str());
}
void Acted(const char* what, void* a, const std::string& extra) {
    if (g_open.actionLogged++ >= 120) return;
    Log("arena: unlock-all: %s %s%s%s", what, ObjectName(a).c_str(), extra.empty() ? "" : " ", extra.c_str());
}

// One step per frame (the whole load was one 445-545 ms call on the laptop at every match start).
void OpenAllLoad(const LocalPlayer& lp) {
    const std::string prefix = g_map + ".";
    auto inMap = [&](void* o) { return _strnicmp(ObjectPath(o).c_str(), prefix.c_str(), prefix.size()) == 0; };
    const int step = g_open.loadStep++;
    if (step == 0) LoadMapRules(g_map, false);
    if (step == 0) {
        for (void* a : FindObjectsOfClass("Actor", "Bathysphere", 200))
            if (inMap(a)) {
                const FVector l = ActorLoc(a);
                if (Finite(l) && !NearOrigin(l)) {
                    g_open.exits.push_back(l);
                    ++g_open.bathy;
                }
            }
        return;
    }
    if (step == 1) {
        for (auto& [d, a] : FindNearestActors("Teleporter", lp.location, 200)) {
            std::string url;
            if (!ReadFStr(a, "URL", url)) continue;
            g_open.exits.push_back(ActorLoc(a));
            ++g_open.tele;
        }
        return;
    }
    if (step == 2) {
        for (void* o : FindObjectsOfClass("ActionChangeLevel", "", 200)) {
            if (!inMap(o)) continue;
            ++g_open.st.levelChanges;
            std::string m;
            if (ReadFStr(o, "MapName", m) && g_open.maps.find(m) == std::string::npos && g_open.maps.size() < 200)
                g_open.maps += (g_open.maps.empty() ? "" : ", ") + m;
        }
        return;
    }
    if (step == 3) {
        for (void* o : FindObjectsOfClass("ActionChangeCollision", "", 2000)) {
            if (!inMap(o)) continue;
            const std::string t = Lower(GetNameProp(o, "Target"));
            if (!t.empty() && t != "none") g_open.targets.insert(t);
        }
        g_open.st.scriptTargets = static_cast<int>(g_open.targets.size());
        return;
    }
    for (void* m : FindObjectsOfClass("DoorModel", "", 3000)) {
        if (!inMap(m)) continue;
        if (void* door = PtrProp(m, "Door")) g_open.models[door].push_back(m);
    }
    g_open.loaded = true;
    const int bathy = g_open.bathy, tele = g_open.tele;
    const std::string& maps = g_open.maps;
    Log("arena: unlock-all: %s: %d bathyspheres + %d travel teleporters kept closed (%.0f uu around them), %d "
        "level-change actions in scripts (%s), %u script collision targets, %u doors with models (bathysphere "
        "and exit actors themselves are left alone; doors and gates near them are unlocked)",
        g_map.c_str(), bathy, tele, kExitRadius, g_open.st.levelChanges, maps.empty() ? "none" : maps.c_str(),
        static_cast<unsigned>(g_open.targets.size()), static_cast<unsigned>(g_open.models.size()));
}

// Doors: fix every door once (repair, unlock, openable, no fuse box, no ice/planks), then let it work
// normally. `recheck`: the 12 s pass that only re-unlocks doors that became locked again.
void OpenAllDoorsPass(DWORD now, bool recheck) {
    ScopedNoScriptHooks quiet;  // every machine unlocks its own doors; the door module must not relay it
    for (void* d : LevelDoors()) {
        OpenItem& s = g_open.doors[d];
        if (s.refused || s.forced) continue;
        if (!s.seen && RuleNameMatch(g_rules.skip, d)) {
            s.seen = s.refused = true;
            Refuse("door", d, "arena_maps.ini Skip");
            continue;
        }
        if (!s.seen) {
            s.seen = true;
            ++g_open.st.doors;
            ++g_open.doorClasses[ClassName(d)];
            // Only doors that are part of a travel device (bathysphere, elevator, transit...) by name; the
            // arrival-room bulkheads next to a bathysphere are unlocked like any other door.
            if (HasWord(Words(Describe(d)), kExitWords)) {
                s.refused = true;
                ++g_open.st.doorExit;
                Refuse("door", d, "part of a bathysphere/elevator/level exit");
                continue;
            }
        }
        if (s.done) {
            if (!recheck) continue;
            if (HoldDoorsOpen()) {  // a script or the door closed it again: open it again (every 12 s)
                ScopedNoScriptHooks quiet;
                CallFunction(d, L"OpenAndHold");
            }
            bool locked = false;
            if (!CallBool(d, L"IsLocked", locked) || !locked) continue;
            s.done = false;  // a script (or the door itself) locked it again
            s.tries = 0;
            s.next = 0;
            ++g_open.st.relocked;
            Acted("re-unlocking door", d, "(it was locked again)");
        }
        if (s.next && static_cast<int32_t>(now - s.next) < 0) continue;
        ++s.tries;
        std::string what;
        uint32_t bits = 0;
        const bool haveBits = FindPropertyOffset(d, "bBroken") == 0x4C0 && Rd(U(d) + 0x4C0, bits);
        if (haveBits && (bits & 0x2)) {
            int32_t no = 0;
            CallFunction(d, L"SetBrokenState", &no, sizeof(no));
            ++g_open.st.unbroken;
            what += " repaired";
        }
        bool locked = false;
        const bool knowLock = CallBool(d, L"IsLocked", locked);
        if (knowLock && locked) {
            CallFunction(d, L"unlock");
            ++g_open.st.unlocked;
            what += " unlocked";
        }
        if (haveBits && Rd(U(d) + 0x4C0, bits) && !(bits & 0x4)) {  // bOpenable
            Wr(U(d) + 0x4C0, bits | 0x4u);
            ++g_open.st.madeOpenable;
            what += " made-openable";
        }
        if (s.tries == 1) {
            if (PtrProp(d, "FuseBox") && FindPropertyOffset(d, "FuseBox") == 0x4BC) {  // needs power: not any more
                Wr(U(d) + 0x4BC, static_cast<void*>(nullptr));
                ++g_open.st.power;
                what += " power-bypassed";
            }
            if (FunctionParmsSize(d, L"DestroyAttachmentsOnDoors") == 0 && CallFunction(d, L"DestroyAttachmentsOnDoors")) {
                ++g_open.st.attachments;  // ice, planks and the like on the door
            }
        }
        bool still = false;
        if (knowLock) CallBool(d, L"IsLocked", still);
        if (!still && HoldDoorsOpen()) {
            // Coordinator 2026-12-22 (Medical: bots pressed against closed doors): the open map holds every door open.
            ScopedNoScriptHooks quiet;
            if (CallFunction(d, L"OpenAndHold")) ++g_open.st.heldOpen, what += " held-open";
        }
        if (!still) {
            s.done = true;
            if (what.empty()) {
                ++g_open.st.alreadyUsable;
            } else {
                ++g_open.st.unlockedDoors;
                g_open.changed = true;
                Acted("unlocked door", d, "(" + ClassName(d) + ":" + what + ")");
            }
            continue;
        }
        if (s.tries >= 3) {  // refuses to unlock: last resort, make it passable
            s.forced = true;
            ++g_open.st.forced;
            g_open.changed = true;
            int n = 0;
            for (void* m : g_open.models[d])
                if (!Deleted(m)) {
                    MakePassable(m);
                    ++n;
                }
            Acted("made door passable", d,
                  "(still locked after 3 tries; " + std::to_string(n) + " door pieces lose collision and are hidden)");
            continue;
        }
        s.next = now + 2000;
    }
}

#pragma pack(push, 1)
struct InterpParms {
    uint8_t key;
    uint8_t pad[3];
    float seconds;
};
#pragma pack(pop)

// Gate-like movers: sent to their open keyframe once at match start; checked once 6 s later.
void OpenAllMoversPass(const LocalPlayer& lp, DWORD now) {
    for (auto& [dd, a] : FindNearestActors("Mover", lp.location, 600)) {
        OpenItem& s = g_open.movers[a];
        if (s.seen || Deleted(a)) continue;
        s.seen = true;
        ++g_open.st.movers;
        const std::string desc = Describe(a);
        const auto w = Words(desc);
        uint8_t keys = 0, key = 0;
        if (HasWord(w, kExitWords) || (NearExit(ActorLoc(a)) && !HasWord(w, kGateWords))) {
            ++g_open.st.moverExit;
            Refuse("mover", a, "bathysphere, lift or transit (could change the map or strand players)");
            continue;
        }
        if (!HasWord(w, kGateWords)) {
            ++g_open.st.moverNotGate;
            if (g_open.st.moverNotGate <= 12) Refuse("mover", a, "not gate-like (" + desc + "); lifts/platforms keep working");
            continue;
        }
        if (FindPropertyOffset(a, "NumKeys") != 0x449 || !Rd(U(a) + 0x449, keys) || keys < 2) {
            ++g_open.st.moverKeys;
            Refuse("mover", a, "no second keyframe to open to");
            continue;
        }
        if (FindPropertyOffset(a, "KeyNum") != 0x447 || !Rd(U(a) + 0x447, key)) continue;
        if (key != 0) {
            ++g_open.st.moversOpen;
            continue;
        }
        InterpParms p{1, {0, 0, 0}, 1.5f};
        const bool ok = FunctionParmsSize(a, L"InterpolateTo") == static_cast<int>(sizeof(p)) &&
                        CallFunction(a, L"InterpolateTo", &p, sizeof(p));
        g_open.gates.push_back(a);
        Acted("opening gate mover", a, std::string("(to keyframe 1") + (ok ? ")" : ", call failed)"));
    }
    g_open.moverCheckAt = now + 6000;
}
void OpenAllMoversCheck() {
    g_open.moversChecked = true;
    for (void* a : g_open.gates) {
        uint8_t key = 0;
        if (Deleted(a) || FindPropertyOffset(a, "KeyNum") != 0x447 || !Rd(U(a) + 0x447, key)) continue;
        if (key != 0) {
            ++g_open.st.moversOpen;
            g_open.changed = true;
            continue;
        }
        ++g_open.st.moversForced;  // never left keyframe 0
        g_open.changed = true;
        MakePassable(a);
        Acted("gate mover made passable", a, "(did not open: no collision, hidden)");
    }
}

// User 12:34 ("one is stuck behind a door"): Med_DoorOnBot0 (a security-bot hatch, not a ShockDoor, so the door pass
// never saw it) keeps two blocking AnimatedMeshAttachmentModel panels shut, and the walk graph runs through it. Any
// blocking attachment model whose owner/base (or nearest actor) is a door-named non-ShockDoor is made passable.
// arena_maps.ini Open/Remove/NoCollide and MeltIce (or [Match] ArenaMeltIce=1): once per match start.
void ApplyMapRules() {
    LoadMapRules(g_map, false);
    const bool melt = g_rules.meltIce == 1 ||
                      (g_rules.meltIce < 0 && GetPrivateProfileIntW(L"Match", L"ArenaMeltIce", 0, ConfigPath().c_str()) == 1);
    if (g_rules.open.empty() && g_rules.remove.empty() && g_rules.noCollide.empty() && !melt) return;
    int opened = 0, removed = 0, nocol = 0, ice = 0;
    ScopedNoScriptHooks quiet;
    const uintptr_t lvl = LocalLevelObject();
    for (void* a : FindObjectsOfClass("Actor", "", 200000)) {
        if (!a || Deleted(a) || reinterpret_cast<uintptr_t>(ReadPtr(a, 0xFC)) != lvl) continue;
        if (RuleNameMatch(g_rules.open, a)) {
            for (const wchar_t* fn : {L"OpenAndHold", L"Open"})
                if (FunctionParmsSize(a, fn) == 0) CallFunction(a, fn);
            ++opened;
            Acted("map rule Open:", a, ClassName(a));
        }
        if (RuleNameMatch(g_rules.remove, a)) {
            MakePassable(a);
            g_open.cleared.insert(a);
            ++removed;
            Acted("map rule Remove:", a, ClassName(a));
        }
        if (RuleNameMatch(g_rules.noCollide, a)) {
            ActorSetCollision(a, false, false);
            ++nocol;
            Acted("map rule NoCollide:", a, ClassName(a));
        }
        if (melt && IsA(a, "ReactiveActor") && GetBoolProp(a, "bHidden") != 1) {
            const std::string c = ClassName(a), n = ObjectName(a), l = GetNameProp(a, "Label");
            if (c.find("Ice") != std::string::npos || n.find("Ice") != std::string::npos || l.find("Ice") != std::string::npos ||
                l.find("ICE") != std::string::npos) {
                MakePassable(a);
                ++ice;
            }
        }
    }
    Log("arena: map rules applied on '%s': opened %d, removed %d, no-collide %d, ice pre-melted %d%s", g_map.c_str(), opened,
        removed, nocol, ice, melt ? "" : " (ice kept: bots melt it)");
}
int OpenDoorLikeAttachments() {
    int n = 0;
    for (void* a : FindObjectsOfClass("AnimatedMeshAttachmentModel", "", 4096)) {
        if (!a || Deleted(a) || GetBoolProp(a, "bBlockActors") != 1 || g_open.cleared.count(a)) continue;
        void* door = nullptr;
        for (const char* pr : {"Owner", "Base"}) {
            void* o = GetObjectProp(a, pr);
            if (o && (Lower(ClassName(o)).find("door") != std::string::npos) && !IsA(o, "ShockDoor")) door = o;
        }
        if (!door)
            for (auto& [d, o] : FindNearestActors("Actor", ActorLoc(a), 12))
                if (d < 160.f && o != a && (Lower(ClassName(o)).find("door") != std::string::npos) && !IsA(o, "ShockDoor")) {
                    door = o;
                    break;
                }
        if (!door) continue;
        {
            ScopedNoScriptHooks quiet;
            for (const wchar_t* fn : {L"OpenAndHold", L"Open"})
                if (FunctionParmsSize(door, fn) == 0) CallFunction(door, fn);
        }
        MakePassable(a);
        g_open.cleared.insert(a);
        ++n;
        Acted("opened door-like", door, "(" + ClassName(door) + ": panel " + ObjectName(a) + " made passable)");
    }
    return n;
}
void OpenAllBlockersPass(const LocalPlayer& lp) {
    ++g_open.blockerPasses;
    g_open.st.doorLike += OpenDoorLikeAttachments();
    ApplyMapRules();
    // Invisible walls: only BlockingVolumes that the map's scripts switch (story gates).
    g_open.st.volumes = 0;
    for (auto& [d, a] : FindNearestActors("BlockingVolume", lp.location, 3000)) {
        ++g_open.st.volumes;
        if (g_open.cleared.count(a) || Deleted(a)) continue;
        const std::string tag = Lower(GetNameProp(a, "Tag")), name = Lower(ObjectName(a));
        if (!g_open.targets.count(tag) && !g_open.targets.count(name)) continue;  // level geometry: left alone
        if (!Blocks(a)) continue;
        g_open.cleared.insert(a);
        if (NearExit(ActorLoc(a))) {
            ++g_open.st.volumeExit;
            Refuse("blocking volume", a, "next to a bathysphere/level exit");
            continue;
        }
        ActorSetCollision(a, false, false);
        ++g_open.st.volumesOff;
        g_open.changed = true;
        Acted("invisible wall cleared:", a, "(script collision target '" + tag + "')");
    }
    g_open.st.volumesLeft = g_open.st.volumes - g_open.st.volumesOff - g_open.st.volumeExit;
    // Ice and debris props.
    auto debris = [&](void* a) {
        if (g_open.cleared.count(a) || Deleted(a)) return;
        if (IsStaticActor(a)) {  // permanent level geometry: never cleared, so not worth describing
            ++g_open.st.debrisStatic;
            return;
        }
        if (IsA(a, "DoorAttachment") || IsA(a, "Pawn") || !Blocks(a)) return;
        const std::string desc = Describe(a);
        const auto w = Words(desc);
        const std::string tag = Lower(GetNameProp(a, "Tag")), name = Lower(ObjectName(a));
        const bool target = g_open.targets.count(tag) || g_open.targets.count(name);
        if (!HasWord(w, kDebrisWords)) {
            if (target) {
                g_open.cleared.insert(a);
                ++g_open.st.targetsNotDebris;
                Refuse("scripted collision target", a, "not ice/debris-like (" + desc + "); could be a floor");
            }
            return;
        }
        g_open.cleared.insert(a);
        if (IsStaticActor(a)) {
            ++g_open.st.debrisStatic;
            Refuse("debris", a, "static level geometry (" + desc + "): permanent, may hide the void");
            return;
        }
        if (NearExit(ActorLoc(a))) {
            ++g_open.st.debrisExit;
            Refuse("debris", a, "next to a bathysphere/level exit");
            return;
        }
        MakePassable(a);
        ++g_open.st.debrisOff;
        g_open.changed = true;
        Acted("cleared ice/debris", a, "(" + desc + ")");
    };
    int animated = 0;
    for (auto& [d, a] : FindNearestActors("ReactiveActor", lp.location, 4000)) {
        if (IsA(a, "ReactiveAnimatedMover")) {
            ++animated;
            continue;
        }
        debris(a);
    }
    for (auto& [d, a] : FindNearestActors("StaticMeshActor", lp.location, 8000)) debris(a);
    g_open.st.animated = animated;
}

void OpenAllReport(bool force) {
    const OpenStats& s = g_open.st;
    if (!force && !memcmp(&s, &g_open.reported, sizeof(s))) return;
    g_open.reported = s;
    std::string cls;
    for (auto& [c, n] : g_open.doorClasses) cls += c + "=" + std::to_string(n) + " ";
    Log("arena: unlock-all %s (%s): doors %d [%s]: unlocked/fixed %d, already usable %d, made passable %d, "
        "re-unlocked %d, held open %d, door-like opened %d | unlock calls %d, repaired %d, made openable %d, power bypassed %d, ice/planks removed %d | "
        "refused: %d near exits",
        g_map.c_str(), PvpModesHordeActive() ? "Horde" : "FFA/TDM", s.doors, cls.empty() ? "none" : cls.c_str(),
        s.unlockedDoors, s.alreadyUsable, s.forced, s.relocked, s.heldOpen, s.doorLike, s.unlocked, s.unbroken, s.madeOpenable, s.power,
        s.attachments, s.doorExit);
    Log("arena: unlock-all %s: movers %d: gates opened %d, made passable %d | refused: %d exit/lift, %d not "
        "gate-like, %d single keyframe; %d animated set pieces untouched",
        g_map.c_str(), s.movers, s.moversOpen, s.moversForced, s.moverExit, s.moverNotGate, s.moverKeys, s.animated);
    Log("arena: unlock-all %s: invisible walls cleared %d (of %d BlockingVolumes; %d left as level geometry, %d near "
        "exits; %d script collision targets) | ice/debris cleared %d | refused: %d static, %d near exits, %d "
        "scripted non-debris",
        g_map.c_str(), s.volumesOff, s.volumes, s.volumesLeft, s.volumeExit, s.scriptTargets, s.debrisOff,
        s.debrisStatic, s.debrisExit, s.targetsNotDebris);
}

void OpenAllFrame(const LocalPlayer& lp, DWORD now) {
    if (!OpenAllWanted()) return;
    PerfScope perf(g_open.perf, "unlock-all");
    if (!g_open.started) {
        g_open.started = now;
        Log("arena: unlock-all: unlocking %s for %s ([Match] UnlockAll=1)", g_map.c_str(),
            PvpModesHordeActive() ? "Horde" : "FFA/TDM");
    }
    if (!g_open.loaded) {  // the first pass is spread over frames: load, doors, movers, blockers
        OpenAllLoad(lp);
        return;
    }
    // Horde: keep story scripts from closing things/starting cutscenes, as FFA/TDM already do.
    if (PvpModesHordeActive() && g_set.blockScripts && (!g_open.lastScripts || now - g_open.lastScripts > 10000)) {
        g_open.lastScripts = now;
        HookScripts(ReadPtr(lp.pawn, 0xFC));
    }
    // Doors: first fix at once, retries for stubborn ones every 2 s (3 tries), then a re-lock check every 12 s.
    if (!g_open.lastDoors || now - g_open.lastDoors > 2000) {
        g_open.lastDoors = now;
        const bool recheck = !g_open.lastRecheck || now - g_open.lastRecheck > 5000;  // coordinator: every ~5 s
        if (recheck) g_open.lastRecheck = now;
        OpenAllDoorsPass(now, recheck);
    }
    // Movers, ice/debris and invisible walls: once at match start (movers checked once more 6 s later).
    if (!g_open.moverCheckAt) {
        OpenAllMoversPass(lp, now);
        return;
    }
    if (g_open.blockerPasses == 0) {
        OpenAllBlockersPass(lp);
        return;
    }
    if (!g_open.moversChecked && g_open.moverCheckAt && static_cast<int32_t>(now - g_open.moverCheckAt) >= 0)
        OpenAllMoversCheck();
    if (g_open.changed) {
        g_openWidened = true;
        // New areas: rebuild the spawn points (the host decides FFA/TDM spawns; Horde uses all nav points).
        const bool hostSpawns = IsHost() && ActiveAny() && g_set.spawns;
        if (!hostSpawns) {
            g_open.changed = false;
        } else if (!g_open.lastRebuild || now - g_open.lastRebuild > 10000) {
            g_open.changed = false;
            g_open.lastRebuild = now;
            Log("arena: unlock-all: level widened; rebuilding spawn points");
            BuildCandidates(false);
        }
    }
    if (!g_open.lastReport || now - g_open.lastReport > 10000) {
        g_open.lastReport = now;
        OpenAllReport(false);
        if (g_open.perf.calls)
            Log("arena: perf: unlock-all %.1f ms in %u calls over 10 s (max %.1f ms)", g_open.perf.totalMs,
                g_open.perf.calls, g_open.perf.maxMs);
        g_open.perf.Reset();
    }
}
void Sweep(bool full) {
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn) return;
    const DWORD now = GetTickCount();
    void* level = ReadPtr(lp.pawn, 0xFC);
    const bool slow = full || now - g_lastSlowSweep > 10000;
    if (slow) {
        g_lastSlowSweep = now;
        HookScripts(level);
    }
    std::set<void*> keep;
    for (void* p : PuppetActors()) keep.insert(p);
    for (auto& [id, p] : PuppetBodies()) keep.insert(p);
    const ClearStats before = g_clear;
    int skippedPuppets = 0, skippedReplicas = 0, corpses = 0;
    for (auto& [d, a] : FindNearestActors("ShockAI", lp.location, 4000)) {
        if (keep.count(a) || PuppetOwnerOf(a) >= 0) {
            ++skippedPuppets;
            continue;
        }
        if (PvpModesIsBot(a)) {  // match bots (pvpmodes.cpp) are players here
            ++skippedReplicas;
            continue;
        }
        if (IsEnemyReplica(a)) {
            ++skippedReplicas;
            continue;
        }
        if (IsRetired(a) || Deleted(a) || (level && ReadPtr(a, 0xFC) != level)) continue;
        if (Health(a) <= 0.f) {
            ++corpses;
            continue;
        }
        RemoveEnemy(a);
    }
    g_clear.skippedPuppets = skippedPuppets;
    g_clear.skippedReplicas = skippedReplicas;
    g_clear.corpses = corpses;
    DisableSpawners(lp.pawn);
    if (slow && !OpenAllWanted()) OpenDoors();  // unlock-all (below) does every door itself
    const bool changed = g_clear.destroyed != before.destroyed || g_clear.retired != before.retired ||
                         g_clear.doorsUnlocked != before.doorsUnlocked;
    if (full || changed)
        Log("arena: level clear%s: removed %d, retired %d (totals this map), puppets kept %d, replicas kept %d, corpses "
            "left %d, spawn zones off %d, doors unlocked %d (broken %d), scripts %d (%u hooked, %u messages blocked)",
            full ? " (full)" : "", g_clear.destroyed, g_clear.retired, skippedPuppets, skippedReplicas, corpses,
            g_clear.zones, g_clear.doorsUnlocked, g_clear.doorsBroken, g_clear.scripts,
            static_cast<unsigned>(g_scriptFuncs.size()), g_clear.blocked);
}

// ---- Map / activity changes -----------------------------------------------------------------------
void OnMapChange(const std::string& map) {
    Log("arena: map '%s' -> '%s' (forgetting %u breadcrumbs, %u candidates)", g_map.c_str(), map.c_str(),
        static_cast<unsigned>(CrumbCount()), static_cast<unsigned>(g_cands.size()));
    g_map = map;
    g_mapHash = MapHash(map);
    g_local = Trail{};
    g_remote.clear();
    g_cands.clear();
    g_nav.clear();
    g_navLoaded = false;
    g_graph.clear();
    g_graphBuilt = false;
    g_bases = Bases{};
    LoadNearSettings();
    g_validCache.clear();
    g_traceState = 0;
    g_assigns.clear();
    g_movers.clear();
    g_badSpawns.clear();
    g_fall = FallCheck{};
    g_havePending = false;
    g_spawnedThisMap = false;
    g_lateAsked = false;
    g_retired.clear();
    g_stationCount = -1;
    g_manualReviveAt = 0;
    g_stuck = StuckCheck{};
    g_cleanSweeps = 0;
    g_hordePlaced = g_hordeMoveDue = false;
    g_hordeArrive = 0;
    g_zones.clear();  // the level that owned them is gone
    g_doorsDone.clear();
    if (g_open.started) OpenAllReport(true);
    g_open = OpenAll{};
    g_openWidened = false;
    g_clear = ClearStats{};
    g_removeLogged = g_blockLogged = 0;
    g_tweakPawn = nullptr;
    g_trackedPawn = nullptr;
    g_protectUntil = 0;
    g_otherProtect.clear();
    g_trailsDirty = true;
    if (IsHost() && IsNetActive() && PlayableMap(map)) Notice(2, g_mapHash);
}

// ---- Message handlers ---------------------------------------------------------------------------------
void OnTrailMsg(uint8_t from, const uint8_t* data, size_t len) {
    if (!IsHost() || len < sizeof(TrailHdr)) return;
    TrailHdr h;
    memcpy(&h, data, sizeof(h));
    if (h.ver != kWire || h.n > kTrailChunk || len < sizeof(h) + h.n * sizeof(FVector)) return;
    if (h.mapHash != g_mapHash) return;  // still on the previous map
    Trail& t = g_remote[from];
    int added = 0;
    for (int i = 0; i < h.n; ++i) {
        FVector v;
        memcpy(&v, data + sizeof(h) + i * sizeof(FVector), sizeof(v));
        added += AddCrumb(t, v) ? 1 : 0;
    }
    static std::map<uint8_t, DWORD> lastLog;
    if (GetTickCount() - lastLog[from] > 10000) {
        lastLog[from] = GetTickCount();
        Log("arena: host: breadcrumbs from player %u: +%d (now %u)", from, added, static_cast<unsigned>(t.pts.size()));
    }
}
void OnSpawnReq(uint8_t from, const uint8_t* data, size_t len) {
    if (!IsHost() || len < sizeof(SpawnReqMsg)) return;
    SpawnReqMsg r;
    memcpy(&r, data, sizeof(r));
    if (r.ver != kWire) return;
    if (r.mapHash != g_mapHash) {
        Log("arena: host: spawn request from player %u for another map ignored", from);
        return;
    }
    if (!PvpModesArenaActive() && r.reason != kRsManual) {
        Log("arena: host: spawn request from player %u ignored (no FFA/TDM match running)", from);
        return;
    }
    HostSpawn(from, r.reason < kRsCount ? r.reason : kRsManual, r.seq);
}
void OnSpawnSet(uint8_t from, const uint8_t* data, size_t len) {
    if (from != 0 || IsHost() || len < sizeof(SpawnSetMsg)) return;
    SpawnSetMsg m;
    memcpy(&m, data, sizeof(m));
    if (m.ver != kWire || ServerModeActive()) return;
    Log("arena: host sent a spawn point (%s, %s at (%.0f, %.0f, %.0f))", kReasonName[m.reason < kRsCount ? m.reason : 0],
        kSrcName[m.source < kSrcCount ? m.source : 0], m.loc.X, m.loc.Y, m.loc.Z);
    ApplyAssignment(m);
}
void OnNotice(uint8_t from, const uint8_t* data, size_t len) {
    if (len < sizeof(NoticeMsg)) return;
    NoticeMsg n;
    memcpy(&n, data, sizeof(n));
    if (n.ver != kWire) return;
    if (n.kind == 1 && n.player == from) {
        if (n.value) g_otherProtect[from] = GetTickCount() + (n.value < 60000 ? n.value : 60000);
        else g_otherProtect.erase(from);
        Log("arena: player %u spawn protection %s", from, n.value ? "on" : "off");
    } else if (n.kind == 2 && from == 0 && !IsHost()) {
        g_local.sent = 0;  // the host wants everything again
        Log("arena: host asked for the breadcrumb trail (%u points to send)", static_cast<unsigned>(g_local.pts.size()));
    }
}

void OnBadSpawn(uint8_t from, const uint8_t* data, size_t len) {
    if (!IsHost() || len < sizeof(BadSpawnMsg)) return;
    BadSpawnMsg b;
    memcpy(&b, data, sizeof(b));
    if (b.ver != kWire || b.mapHash != g_mapHash || !Finite(b.loc)) return;
    char who[32];
    snprintf(who, sizeof(who), "player %u fell", from);
    AddBadSpawn(b.loc, who);
}

// ---- Per frame ----------------------------------------------------------------------------------------
void ArenaFrame(float /*dt*/) {
    PERF_SCOPE("arena");
    const DWORD now = GetTickCount();
    LocalPlayer lp = ReadLocalPlayer();
    const std::string map = CurrentMapName();
    static uintptr_t s_lvlSwap15 = 0;  // same-map reloads too (see LevelSwapped)
    if (LevelSwapped(s_lvlSwap15) | (map != g_map)) OnMapChange(map);
    if (!PlayableMap(map) || !lp.pawn) return;

    static bool wasNet = false;
    const bool net = IsNetActive();
    if (net && !wasNet) g_local.sent = 0;  // (re)connected: the host knows nothing yet
    wasNet = net;

    RecordLocal(lp, now);
    static DWORD lastSample = 0, lastSend = 0, lastUi = 0;
    if (now - lastSample > 1000) {
        lastSample = now;
        SampleRemotes(map);
    }
    if (now - lastSend > 500) {
        lastSend = now;
        SendTrail();
    }

    const bool active = ActiveAny();
    if (active != g_wasActive) {
        g_wasActive = active;
        Log("arena: %s (FFA/TDM %s)", active ? "ACTIVE" : "inactive", active ? "warmup/countdown/match" : "not running");
        if (active) {
            LogSettings();
            if (IsHost() && net) Notice(2, g_mapHash);
            g_lastSweep = 0;
        } else {
            g_protectUntil = 0;
        }
    }
    const bool openHorde = PvpModesHordeActive() && OpenAllWanted();
    g_blockScriptsNow = (active || openHorde) && g_set.blockScripts;
    if (!PvpModesArenaMode()) RestoreSpawners();
    // Level clear: every 2 s until three passes in a row find nothing, then every 10 s (each pass is a
    // full object scan: 50-60 ms on the laptop before the name-index IsA).
    if (active && g_set.clearLevel && (g_lastSweep == 0 || now - g_lastSweep > (g_cleanSweeps >= 3 ? 10000u : 2000u))) {
        const bool full = g_lastSweep == 0;
        g_lastSweep = now;
        PerfScope perf(g_sweepPerf, "level clear");
        const int before = g_clear.destroyed + g_clear.retired;
        Sweep(full);
        g_cleanSweeps = g_clear.destroyed + g_clear.retired == before ? g_cleanSweeps + 1 : 0;
    }
    static DWORD lastPerf = 0;
    if (now - lastPerf > 10000) {
        lastPerf = now;
        if (g_sweepPerf.calls)
            Log("arena: perf: level clear %.1f ms in %u calls over 10 s (max %.1f ms)", g_sweepPerf.totalMs,
                g_sweepPerf.calls, g_sweepPerf.maxMs);
        g_sweepPerf.Reset();
    }
    OpenAllFrame(lp, now);
    if (Active() && g_set.spawns) ApplyPawnTweaks(lp.pawn);
    else if (PvpModesHordeActive() || g_cwWaiting || (CoopWaitWanted() && CoopNoStation(lp.pawn))) ApplyNoStationDelay(lp.pawn);
    else RestorePawnTweaks();
    LocalFrame(lp, now, Active());
    if (!Active() && !PvpModesHordeActive()) CoopWaitFrame(lp, now);
    CheckFall(lp, now);
    CheckContact(lp, now);
    CheckStuck(lp, now);
    HordeArrivalFrame(lp, now);
    if (g_protectUntil && static_cast<int32_t>(now - g_protectUntil) >= 0) {
        g_protectUntil = 0;
        Log("arena: spawn protection ran out");
    }
    if (IsHost() && active && g_set.spawns) EnsureCandidates();

    if (now - lastUi > 100) {
        lastUi = now;
        std::lock_guard<std::mutex> lk(g_uiLock);
        g_ui.active = Active();
        g_ui.protectUntil = g_protectUntil;
        g_ui.dead = g_dead;
        g_ui.deathTick = g_deathTick;
        g_ui.cands = g_cands.size();
    }
}

// ---- Overlay ---------------------------------------------------------------------------------------
void DrawArena(bool /*panelVisible*/) {
    Ui u;
    {
        std::lock_guard<std::mutex> lk(g_uiLock);
        u = g_ui;
    }
    if (!u.active) return;
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    char b[96] = {};
    ImU32 col = 0;
    const DWORD rem = Remaining(u.protectUntil);
    if (rem) {
        snprintf(b, sizeof(b), "SPAWN PROTECTION  %.1f s  (ends when you fire)", rem / 1000.f);
        col = IM_COL32(120, 220, 255, 255);
    } else if (u.dead && g_set.spawns) {
        snprintf(b, sizeof(b), "Respawning...");
        col = IM_COL32(255, 200, 90, 255);
    }
    if (!b[0]) return;
    const ImVec2 ts = ImGui::CalcTextSize(b);
    const float hs = HudScale();
    const ImVec2 at((io.DisplaySize.x - ts.x) * 0.5f, io.DisplaySize.y * 0.62f);
    dl->AddRectFilled(ImVec2(at.x - 10 * hs, at.y - 4 * hs), ImVec2(at.x + ts.x + 10 * hs, at.y + ts.y + 4 * hs),
                      IM_COL32(0, 0, 0, 150), 4.f * hs);
    dl->AddText(at, col, b);
}

void PrintStatus() {
    LocalPlayer lp = ReadLocalPlayer();
    LogSettings();
    Log("arena: %s on '%s' (%s), mode FFA/TDM %d, phase %d, round %u; local physics %d hp %.0f dead %d; protection %.1f "
        "s; pending spawn %d; traces %d",
        ActiveAny() ? "ACTIVE" : "inactive", g_map.c_str(), IsHost() ? "host" : "client", PvpModesArenaMode(),
        PvpModesArenaPhase(), PvpModesRoundId(), lp.physics, lp.pawn ? Health(lp.pawn) : -1.f, g_dead,
        Remaining(g_protectUntil) / 1000.f, g_havePending, g_traceState);
    Log("arena:  breadcrumbs: local %u (sent %u)", static_cast<unsigned>(g_local.pts.size()),
        static_cast<unsigned>(g_local.sent));
    for (auto& [id, t] : g_remote) Log("arena:  breadcrumbs: player %u %u", id, static_cast<unsigned>(t.pts.size()));
    Log("arena:  candidates %u (built %lu s ago); clear: removed %d, retired %d, zones off %d (saved %u), doors unlocked %d, "
        "scripts %d, onMessage hooks %u, blocked %u",
        static_cast<unsigned>(g_cands.size()), g_candsBuilt ? (GetTickCount() - g_candsBuilt) / 1000 : 0,
        g_clear.destroyed, g_clear.retired, g_clear.zones, static_cast<unsigned>(g_zones.size()), g_clear.doorsUnlocked,
        g_clear.scripts, static_cast<unsigned>(g_scriptFuncs.size()), g_clear.blocked);
    for (auto& [id, until] : g_otherProtect)
        if (Remaining(until)) Log("arena:  player %u protected for %.1f s", id, Remaining(until) / 1000.f);
}
}  // namespace

// ---- Public -------------------------------------------------------------------------------------------
void StartArena() {
    LoadSettings();
    RegisterMsgHandler(kMsgTrail, &OnTrailMsg);
    RegisterMsgHandler(kMsgSpawnReq, &OnSpawnReq);
    RegisterMsgHandler(kMsgSpawnSet, &OnSpawnSet);
    RegisterMsgHandler(kMsgNotice, &OnNotice);
    RegisterMsgHandler(kMsgBadSpawn, &OnBadSpawn);
    AddFrameCallback(&ArenaFrame);
    AddOverlayDrawCallback(&DrawArena);
    Log("arena: started (messages 85-89)");
    LogSettings();
}

void ArenaAssignMatchSpawns() {
    if (!IsHost() || !g_set.spawns) return;
    BuildCandidates(true);
    std::vector<uint8_t> ids;
    LocalPlayer lp = ReadLocalPlayer();
    if (lp.pawn && !ServerModeActive()) ids.push_back(LocalPlayerId());
    for (auto& r : RemotePlayers())
        if (r.map == g_map) ids.push_back(r.id);
    for (size_t i = ids.size(); i > 1; --i) std::swap(ids[i - 1], ids[static_cast<size_t>(rand()) % i]);
    LoadNearSettings();
    Log("arena: host: match start: assigning %u players (near radius %.0f, min %.0f, team base distance %.0f)",
        static_cast<unsigned>(ids.size()), g_near.radius, g_near.minDist, g_near.baseDist);
    g_assigns.clear();
    for (uint8_t id : ids) HostSpawn(id, kRsMatchStart, 0);
}

bool ArenaHandlesRespawn() { return g_set.spawns && PvpModesArenaActive(); }

bool ArenaLocalProtected() {
    return (g_protectUntil && Remaining(g_protectUntil) > 0) || (g_reviveGuardUntil && Remaining(g_reviveGuardUntil) > 0);
}

bool ArenaPlayerProtected(uint8_t id) {
    auto it = g_otherProtect.find(id);
    return it != g_otherProtect.end() && Remaining(it->second) > 0;
}

void ArenaNoteLocalAttack(const char* what) {
    if (g_contact.on) g_contact.dealt = true;
    if (ArenaLocalProtected()) EndProtection(what);
}

bool ArenaCommand(const char* line) {
    if (strncmp(line, "arena", 5) != 0 || (line[5] != 0 && line[5] != ' ')) return false;
    const char* a = line + 5;
    while (*a == ' ') ++a;
    if (!*a || !strcmp(a, "status")) {
        PrintStatus();
    } else if (!strcmp(a, "spawns")) {
        if (!ReadLocalPlayer().pawn) return true;
        BuildCandidates(true);
        for (size_t i = 0; i < g_cands.size() && i < 80; ++i) {
            const Cand& c = g_cands[i];
            Log("arena:  #%u %-13s (%.0f, %.0f, %.0f) yaw %d, breadcrumb %.0f uu", static_cast<unsigned>(i),
                kSrcName[c.src], c.loc.X, c.loc.Y, c.loc.Z, c.yaw, c.crumbDist);
        }
        if (g_cands.size() > 80) Log("arena:  ... %u more", static_cast<unsigned>(g_cands.size() - 80));
        Log("arena: %u spawn candidates%s", static_cast<unsigned>(g_cands.size()),
            IsHost() ? "" : " (client view: own trail + sampled positions; the host's list also has client trails)");
    } else if (!strncmp(a, "coopwait", 8)) {
        // Test only (logged): "!arena coopwait force on|off" treats this level as one without a Vita-Chamber.
        const char* v = a + 8;
        while (*v == ' ') ++v;
        if (!strncmp(v, "force", 5)) {
            v += 5;
            while (*v == ' ') ++v;
            g_cwForce = strcmp(v, "off") != 0;
            g_stationCount = -1;
            Log("arena: CHEAT coop wait: forced %s (test: this level counts as one without a Vita-Chamber)", g_cwForce ? "ON" : "off");
        }
        Log("arena: coop wait: wanted %d, no usable chamber here %d, waiting %d (since %.0f s), forced %d", CoopWaitWanted(),
            ReadLocalPlayer().pawn ? CoopNoStation(ReadLocalPlayer().pawn) : -1, g_cwWaiting,
            g_cwWaiting ? (GetTickCount() - g_cwSince) / 1000.f : 0.f, g_cwForce);
    } else if (!strcmp(a, "clear")) {
        Sweep(true);
    } else if (!strcmp(a, "spawn")) {
        RequestSpawn(kRsManual);
    } else if (!strcmp(a, "openall")) {
        Log("arena: unlock-all: [Match] UnlockAll (or OpenAllDoors)=%d, running now %d", OpenAllSetting(), OpenAllWanted());
        OpenAllReport(true);
    } else if (!strncmp(a, "near", 4)) {
        // Coordinator (bots stuck behind doors): every actor within R uu (default 400) with its collision flags.
        LocalPlayer lp = ReadLocalPlayer();
        float r = 400.f;
        sscanf_s(a + 4, "%f", &r);
        if (lp.pawn)
            for (auto& [d, x] : FindNearestActors("Actor", lp.location, 60)) {
                if (d > r || x == lp.pawn) continue;
                const FVector l = ActorLoc(x);
                Log("arena: near: %4.0f uu %-34s %-28s (%.0f, %.0f, %.0f) collide %d block %d hidden %d locked %s", d,
                    ObjectName(x).c_str(), ClassName(x).c_str(), l.X, l.Y, l.Z, GetBoolProp(x, "bCollideActors"),
                    GetBoolProp(x, "bBlockActors"), GetBoolProp(x, "bHidden"),
                    [&] { bool lk = false; return CallBool(x, L"IsLocked", lk) ? (lk ? "yes" : "no") : "-"; }());
            }
    } else if (!strcmp(a, "reload")) {
        LoadSettings();
        LoadMapRules(g_map, true);
        g_cands.clear();
        LogSettings();
    } else {
        Log("arena: usage: !arena status | spawns | clear | spawn | openall | reload");
    }
    return true;
}
// Horde (pvpmodes.cpp): remove an enemy the same way the arena does (Destroy, else retire it).
bool ArenaRemoveEnemy(void* a) { return a && RemoveEnemy(a); }
bool ArenaRetired(const void* a) { return a && IsRetired(const_cast<void*>(a)); }
bool ArenaBotSpawnPoint(uint8_t botId, FVector& at, int32_t& yaw) {
    if (!IsHost()) return false;
    EnsureCandidates();
    if (g_cands.empty()) return false;
    // TDM with team bases: a bot spawns at its team's base like the humans of its team.
    if (PvpModesTeamOf(botId) <= 1 && EnsureBases()) {
        std::vector<FVector> opp, taken;
        LocalPlayer lp = ReadLocalPlayer();
        const uint8_t me = LocalPlayerId();
        if (lp.pawn && !ServerModeActive() && Health(lp.pawn) > 0.f && Enemies(botId, me)) opp.push_back(lp.location);
        for (auto& r : RemotePlayers())
            if (r.map == g_map && !(r.flags & kPlayerDead) && Enemies(botId, r.id)) opp.push_back(r.location);
        for (auto& a : g_assigns)
            if (GetTickCount() - a.tick < 5000) taken.push_back(a.loc);
        NearPick np = PickNear(botId, kRsRespawn, opp, taken);
        if (np.ok) {
            at = g_cands[np.index].loc;
            yaw = np.yaw;
            g_assigns.push_back(Assign{botId, at, GetTickCount()});
            return true;
        }
    }
    // Bots should meet the humans: prefer points 1500-4000 uu from the nearest living human, out of
    // their sight when traces work; else the nearest point at least 1000 uu away; else the usual ranking.
    const DWORD now = GetTickCount();
    std::vector<FVector> humans;
    LocalPlayer lp = ReadLocalPlayer();
    if (lp.pawn && !ServerModeActive() && Health(lp.pawn) > 0.f) humans.push_back(lp.location);
    for (auto& r : RemotePlayers())
        if (r.map == g_map && !(r.flags & kPlayerDead)) humans.push_back(r.location);
    size_t pick = SIZE_MAX;
    float pickD = -1.f;
    const char* how = "ranked";
    if (!humans.empty()) {
        std::vector<std::pair<size_t, float>> band, hidden;
        size_t nearest = SIZE_MAX;
        float nearestD = 1e30f;
        for (size_t i = 0; i < g_cands.size(); ++i) {
            const FVector& p = g_cands[i].loc;
            bool stacked = false;
            for (auto& a : g_assigns) stacked |= now - a.tick < 5000 && Dist2(a.loc, p) < 150.f * 150.f;
            if (stacked) continue;
            float d = 1e30f;
            for (auto& h : humans) d = (std::min)(d, Dist2(h, p));
            d = sqrtf(d);
            if (d >= 1500.f && d <= 4000.f) band.push_back({i, d});
            if (d >= 1000.f && d < nearestD) {
                nearestD = d;
                nearest = i;
            }
        }
        if (!band.empty() && lp.pawn && TracesUsable()) {
            for (size_t k = 0; k < band.size() && k < 40; ++k) {
                bool clear = false;
                const FVector& p = g_cands[band[k].first].loc;
                if (FastTrace(lp.pawn, Up(p, 60.f), Up(lp.location, 60.f), clear) && !clear) hidden.push_back(band[k]);
            }
        }
        auto& from = !hidden.empty() ? hidden : band;
        if (!from.empty()) {
            const auto& c = from[static_cast<size_t>(rand()) % from.size()];
            pick = c.first;
            pickD = c.second;
            how = !hidden.empty() ? "1500-4000 uu, out of sight" : "1500-4000 uu";
        } else if (nearest != SIZE_MAX) {
            pick = nearest;
            pickD = nearestD;
            how = "nearest beyond 1000 uu";
        }
    }
    if (pick == SIZE_MAX) {
        int nEnemies = 0;
        auto ranked = RankFor(botId, &nEnemies);
        if (ranked.empty()) return false;
        pick = ranked[0].second;
        pickD = nEnemies && ranked[0].first >= 0.f ? ranked[0].first : -1.f;
    }
    const Cand& c = g_cands[pick];
    at = c.loc;
    yaw = c.yaw;
    if (!humans.empty()) yaw = YawTo(c.loc, humans[0]);
    g_assigns.push_back(Assign{botId, c.loc, now});
    while (g_assigns.size() > 64) g_assigns.erase(g_assigns.begin());
    Log("arena: host: spawn for bot %u: %s #%u at (%.0f, %.0f, %.0f), nearest human %.0f uu (%s)", botId,
        kSrcName[c.src], static_cast<unsigned>(pick), c.loc.X, c.loc.Y, c.loc.Z, pickD, how);
    return true;
}
size_t ArenaPointsAround(const FVector& center, float minD, float maxD, FVector* out, size_t max, size_t* hidden) {
    if (hidden) *hidden = 0;
    if (!IsHost() || !out || !max) return 0;
    EnsureCandidates();
    // Floor-backed candidates in the band, nearest to its middle first.
    const float mid = (minD + maxD) * 0.5f;
    std::vector<std::pair<float, size_t>> band;
    for (size_t i = 0; i < g_cands.size(); ++i) {
        const FVector& p = g_cands[i].loc;
        if (NearBad(p)) continue;
        const float d = sqrtf(Dist2(p, center));
        if (d >= minD && d <= maxD) band.push_back({fabsf(d - mid), i});
    }
    std::sort(band.begin(), band.end());
    // Out of sight of `center` first (at most 12 traces, from the local pawn).
    std::vector<size_t> seen, unseen;
    LocalPlayer lp = ReadLocalPlayer();
    const bool traces = lp.pawn && TracesUsable();
    for (size_t k = 0; k < band.size(); ++k) {
        const size_t i = band[k].second;
        bool clear = true;
        if (traces && k < 12 && FastTrace(lp.pawn, Up(g_cands[i].loc, 60.f), Up(center, 60.f), clear) && !clear)
            unseen.push_back(i);
        else
            seen.push_back(i);
    }
    size_t n = 0;
    for (size_t i : unseen)
        if (n < max) out[n++] = g_cands[i].loc;
    if (hidden) *hidden = n;
    for (size_t i : seen)
        if (n < max) out[n++] = g_cands[i].loc;
    return n;
}
}  // namespace coop
