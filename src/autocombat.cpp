// Autopilot combat (see autocombat.h).
//
// Targets: ShockAI pawns of the fighting kinds (Aggressor = splicers, SecurityBot, Turret) that are
// alive, in this level, not a player, not a remote player's body (puppet), not the players' friend
// (hacked), and not script-invulnerable (bDoNotTakeAnyDamage, host only: a replica on a client can
// carry it for the damage replay). Never: Little Sisters (Gatherer), security cameras (they raise the
// alarm as in a normal game), neutral NPCs (any other class). Big Daddies (Protector) only while they
// attack: on the host when their attack target is a player or a player's body, on a client when
// their health is dropping (the host is fighting it).
// Choice: "attacking a player" first, then nearest; a target is kept at least 2 s. Dropped when it
// dies, is out of sight 3 s, or after 30 s (Big Daddy: 75 s, with a console kill on the host at 60 s).
// Weapon: a ranged weapon with ammo whose range covers the distance (MachineGun, Shotgun close,
// Pistol, Crossbow, ChemicalThrower close, GrenadeLauncher), reload on an empty clip with ammo left,
// the wrench at melee range or with no ammo at all (then it walks up to the target).
#include "autocombat.h"
#include "tkprops.h"
#include "grenades.h"
#include "world.h"
#include "loadout.h"
#include "autopilot.h"
#include "worldsync.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "combat.h"
#include "config.h"
#include "log.h"
#include "perf.h"
#include "net.h"
#include "puppets.h"
#include "rep.h"
#include "pvpmodes.h"
#include "pvp.h"

namespace coop {
namespace {
constexpr uintptr_t kActLocation = 0x1D8;
constexpr uintptr_t kActXLevel = 0xFC;
constexpr uintptr_t kObjClass = 0x30;
constexpr float kR2U = 32768.f / 3.14159265f;

bool g_enabled = false;
float g_now = 0.f;

uintptr_t U(const void* p) { return reinterpret_cast<uintptr_t>(p); }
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
FVector Loc(const void* a) {
    FVector v{};
    Rd(U(a) + kActLocation, v);
    return v;
}
void* Level(const void* a) {
    uintptr_t l = 0;
    Rd(U(a) + kActXLevel, l);
    return reinterpret_cast<void*>(l);
}
void* ClassOf(const void* a) {
    uintptr_t c = 0;
    Rd(U(a) + kObjClass, c);
    return reinterpret_cast<void*>(c);
}
float FProp(const void* o, const char* n, float def) {
    const int off = o ? FindPropertyOffset(o, n) : -1;
    float v = def;
    return off >= 0 && Rd(U(o) + off, v) ? v : def;
}
int IProp(const void* o, const char* n, int def) {
    const int off = o ? FindPropertyOffset(o, n) : -1;
    int v = def;
    return off >= 0 && Rd(U(o) + off, v) ? v : def;
}
float Dist(const FVector& a, const FVector& b) {
    const float x = a.X - b.X, y = a.Y - b.Y, z = a.Z - b.Z;
    return sqrtf(x * x + y * y + z * z);
}
bool Alive(void* a) { return a && ClassOf(a) && GetBoolProp(a, "bDeleteMe") != 1 && FProp(a, "Health", 0.f) > 0.f; }

// A script/native function's return value (bool: bit 0 of a 32-bit slot). Optional first argument.
bool CallRet(void* o, const wchar_t* fn, void* out, size_t outSize, const void* arg = nullptr, size_t argSize = 0) {
    const int size = o ? FunctionParmsSize(o, fn) : -1;
    if (size < static_cast<int>(outSize) || size > 64) return false;
    uint8_t parms[64] = {};
    if (arg) memcpy(parms, arg, argSize);
    if (!CallFunction(o, fn, parms, static_cast<size_t>(size))) return false;
    const int ro = FunctionParamOffset(o, fn, "ReturnValue");
    if (ro < 0 || ro + static_cast<int>(outSize) > size) return false;
    memcpy(out, parms + ro, outSize);
    return true;
}
bool CallBool(void* o, const wchar_t* fn, bool& out, const void* arg = nullptr, size_t argSize = 0) {
    uint32_t r = 0;
    if (!CallRet(o, fn, &r, 4, arg, argSize)) return false;
    out = (r & 1) != 0;
    return true;
}
bool CallVoid(void* o, const wchar_t* fn) {
    const int size = o ? FunctionParmsSize(o, fn) : -1;
    if (size < 0 || size > 64) return false;
    uint8_t parms[64] = {};
    return CallFunction(o, fn, size ? parms : nullptr, static_cast<size_t>(size));
}

// Actor.Trace(out HitLocation, out HitNormal, TraceEnd, TraceStart, bTraceActors, Extent, Material, ...)
// -> the actor hit (None = clear). FastTrace's bool never read clear; Trace tells what it hit and
// where, so a bad call can be told from a real wall. `target` counts as clear when it is hit, and a
// hit within 40 uu of the end counts as clear too. The first 12 results are logged.
// Self-check per pawn (14:34: short traces all read "none"): a trace from the pawn 3000 uu straight
// down must hit the floor. If it does not, Trace is not usable: -1 (unknown).
int RawTrace(void* pawn, const FVector& from, const FVector& to, void* target, void** hitOut, FVector* hlOut) {
    static int parms = -2;
    if (parms == -2) {
        parms = FunctionParmsSize(pawn, L"Trace");
        Log("autocombat: Actor.Trace parms %d", parms);
    }
    if (parms != 80) return -1;
    uint8_t p[80] = {};
    memcpy(p + 24, &to, 12);
    memcpy(p + 36, &from, 12);
    // PvP test 2026-12-22: with bTraceActors off the self-check found no floor on 1-Medical / 3-Arcadia (static-mesh
    // floors are actors; BSP-floored 7-BossFight passed), so Trace was "not usable" there all session. Always on.
    (void)target;
    const uint32_t actors = 1u;
    memcpy(p + 48, &actors, 4);
    if (!CallFunction(pawn, L"Trace", p, sizeof(p))) return -1;
    memcpy(hitOut, p + 76, 4);
    memcpy(hlOut, p, 12);
    return 1;
}
int TraceWorks(void* pawn) {  // 1 yes, 0 no, -1 not checked
    {   // Native FastTrace: down 4000 uu must be blocked by the floor, up 30 uu clear.
        static void* nChecked = nullptr;
        static int nResult = -1;
        if (pawn && nChecked == pawn) return nResult;
        const FVector from = Loc(pawn);
        FVector down = from, up = from;
        down.Z -= 4000.f;
        up.Z += 30.f;
        const int d = NativeFastTrace(pawn, &down.X, &from.X), u = NativeFastTrace(pawn, &up.X, &from.X);
        if (d >= 0 && u >= 0) {
            nChecked = pawn;
            nResult = (d == 0 && u == 1) ? 1 : 0;
            Log("autocombat: native FastTrace self-check: down 4000 uu %s, up 30 uu %s -> %s", d ? "clear" : "blocked",
                u ? "clear" : "blocked", nResult ? "usable" : "NOT usable");
            return nResult;
        }
    }
    static void* checked = nullptr;
    static int result = -1;
    static float at = -1e9f;
    static int fails = 0;
    // Shift 10 (user 19:59 "the bots don't seem to be fighting"): the one self-check per pawn ran right after the
    // load (19:46:17 "hit none at 10127 uu", the floor not streamed in yet?) and turned Trace off for the whole
    // session, so every shot without LineOfSightTo was held. A failed check is redone every 20 s (10 times).
    if (checked == pawn && (result == 1 || g_now - at < 20.f || fails >= 10)) return result;
    if (checked != pawn) fails = 0;
    checked = pawn;
    at = g_now;
    const FVector from = Loc(pawn);
    FVector down = from;
    down.Z -= 3000.f;
    void* hit = nullptr;
    FVector hl{};
    const int r = RawTrace(pawn, from, down, nullptr, &hit, &hl);
    const bool anyHit = hl.X != 0.f || hl.Y != 0.f || hl.Z != 0.f;
    result = r == 1 && anyHit && Dist(from, hl) < 2900.f ? 1 : 0;
    if (!result) ++fails;
    Log("autocombat: Trace self-check (3000 uu down from the pawn): call %d, hit %s at %.0f uu -> %s", r, hit ? ObjectName(hit).c_str() : "none",
        Dist(from, hl), result ? "Trace usable" : "Trace NOT usable");
    return result;
}
bool MeltableIce(void* a);
void NoteIceBlocking(void* ice);
constexpr uint8_t kMsgIceMelt = 94;  // caster -> everyone: map, object path of the ice it melted
void OnIceMelt(uint8_t from, const uint8_t* pl, size_t n);
bool Visible(void* pawn, const FVector& from, const FVector& to, void* target = nullptr) {
    {   // The engine's own FastTrace (world geometry only: pawns, the target included, never block it).
        void* hitA = nullptr;
        float hl[3] = {};
        int r = NativeLineCheck(pawn, &to.X, &from.X, kSightTraceFlags, &hitA, hl);
        // Pawns are not traced (no TRACE_Pawns); anything else in the line (BSP, static meshes, movers, doors, the ice
        // block) blocks, except an actor within 40 uu of the aim point (the target's own attachments).
        // Shift 42 (3-Market): a turret's own rockets in flight blocked every sight trace to it, so no shot was ever fired.
        if (r == 0 && hitA && (hitA == target || IsA(hitA, "Pawn") || IsA(hitA, "Projectile") || IsA(hitA, "ShockProjectile") ||
                               Dist(FVector{hl[0], hl[1], hl[2]}, to) < 40.f)) r = 1;
        if (r == 0 && hitA && target && MeltableIce(hitA)) NoteIceBlocking(hitA);
        if (r < 0) r = NativeFastTrace(pawn, &to.X, &from.X);
        if (r >= 0) {
            static int logged = 0;
            if (logged < 8 || (r == 0 && hitA && !IsA(hitA, "LevelInfo") && logged < 40)) {
                ++logged;
                Log("autocombat: sight trace %.0f uu -> %s%s%s", Dist(from, to), r ? "clear" : "blocked by ",
                    r ? "" : (hitA ? ObjectName(hitA).c_str() : "?"), r || !hitA ? "" : (" (" + ClassName(hitA) + ")").c_str());
            }
            return r == 1;
        }
    }
    static int parms = -2;
    if (parms == -2) {
        parms = FunctionParmsSize(pawn, L"Trace");
        Log("autocombat: Actor.Trace parms %d", parms);
    }
    if (parms != 80) return true;  // no trace: assume visible
    if (TraceWorks(pawn) != 1) return true;
    uint8_t p[80] = {};
    memcpy(p + 24, &to, 12);
    memcpy(p + 36, &from, 12);
    const uint32_t actors = 1u;  // static meshes are actors (see RawTrace)
    memcpy(p + 48, &actors, 4);
    if (!CallFunction(pawn, L"Trace", p, sizeof(p))) return true;
    void* hit = nullptr;
    memcpy(&hit, p + 76, 4);
    FVector hl{};
    memcpy(&hl, p, 12);
    const float len = Dist(from, to), hd = Dist(from, hl);
    // No hit leaves HitLocation at 0,0,0. A BSP hit has no actor but a HitLocation: that is a wall (the old test
    // called every actor-less hit clear). The target itself, or any pawn in the way, counts as clear.
    const bool noHit = hl.X == 0.f && hl.Y == 0.f && hl.Z == 0.f;
    const bool clear = noHit || hit == target || (hit && IsA(hit, "Pawn")) || len - hd < 40.f;
    static int logged = 0;
    if (logged < 12) {
        ++logged;
        Log("autocombat: trace %.0f uu -> hit %s at %.0f uu: %s", len, hit ? ObjectName(hit).c_str() : "none", hd, clear ? "clear" : "blocked");
    }
    return clear;
}

FVector Eye(const LocalPlayer& p) {
    const CameraView c = ReadCamera();
    if (c.valid && Dist(c.location, p.location) < 200.f) return c.location;
    FVector e = p.location;
    e.Z += FProp(p.pawn, "BaseEyeHeight", 60.f);
    return e;
}
FVector AimPoint(void* a) {
    FVector t = Loc(a);
    const float h = FProp(a, "CollisionHeight", 60.f);
    t.Z += (h > 0.f && h < 300.f ? h : 60.f) * 0.35f;  // upper body
    return t;
}
// Line of sight between the player and a pawn. 14:04-14:06 every pawn read vis=0 from the camera
// eye alone (even ones in the same room), so several eye/body points are tried both ways.
// Returns the first pair that is clear: 1 eye->aim, 2 body->aim, 3 eye->centre, 4 pawn->me, 0 none.
// FastTrace through ProcessEvent never reports clear in this build (arena check: "up clear 0, down
// clear 0"; photo at 103 uu: visible 0), so the controller's native LineOfSightTo comes first.
// Self-check: if 25 queries within 1200 uu in a row all fail, sight is treated as unknown (= seen)
// and logged, so combat never goes silent again.
int g_losParms = -2, g_losFailsNear = 0;
bool g_losBroken = false;
// 14:30: Controller has no LineOfSightTo in this build; Pawn.LineOfSightTo(Other, bUseSimpleViewPoint)
// does (12 bytes, ReturnValue@8), next to Pawn.CanSee and Actor.Trace.
int LosTo(const LocalPlayer& p, void* a) {  // 1 clear, 0 blocked, -1 unusable
    // Pawn.LineOfSightTo through ProcessEvent never runs in this build (always 0, never once clear in any log).
    (void)p;
    (void)a;
    return -1;
}
// PvP test 2026-12-22: this session Trace and FastTrace never pass their self-checks and Pawn.LineOfSightTo says
// blocked for every remote player body (all 4 copies: "25 sight checks ... none ever clear"). The fire gate then
// allowed only <= 400 uu, so every PvP fight happened at ~390 uu and anything at band range stood holding fire.
// Rendered = in the view and through the engine's zone/portal visibility: the body's LastRenderTime is within
// 0.25 s of LevelInfo.TimeSeconds (the autopilot turns towards its target, so a visible body gets drawn).
bool ContainsNoCase(std::string h, std::string n) {
    for (auto& c : h) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    for (auto& c : n) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return h.find(n) != std::string::npos;
}
int g_renderGated = 0;  // set by FireLos: the last pass came from render visibility only
int RenderedRecently(void* pawn, void* a) {  // 1 yes, 0 no, -1 unknown
    static int offR = -2;
    if (offR == -2) {
        offR = FindPropertyOffset(a, "LastRenderTime");
        Log("autocombat: Actor.LastRenderTime offset %d (render-visibility sight fallback%s)", offR, offR < 0 ? " unavailable" : "");
    }
    if (offR < 0) return -1;
    void* level = GetObjectProp(pawn, "Level");
    const int offT = level ? FindPropertyOffset(level, "TimeSeconds") : -1;
    if (offT < 0) return -1;
    uint32_t rt = 0, ts = 0;
    if (!SafeReadU32(reinterpret_cast<uint8_t*>(a) + offR, rt) || !SafeReadU32(reinterpret_cast<uint8_t*>(level) + offT, ts)) return -1;
    float r, t;
    memcpy(&r, &rt, 4);
    memcpy(&t, &ts, 4);
    return (r > 0.f && t - r < 0.25f) ? 1 : 0;
}
int SightCode(const LocalPlayer& p, void* a) {
    static bool everClear = false;  // a sight test that has said "clear" once works
    if (g_losBroken) return 9;
    int code = 0;
    const int los = LosTo(p, a);
    if (los == 1) code = 5;
    else if (TraceWorks(p.pawn) != 1 && RenderedRecently(p.pawn, a) == 1) code = 6;
    else if (TraceWorks(p.pawn) == 1) {  // Trace only when its floor self-check passed (14:45: it did not)
        FVector body = p.location;
        body.Z += 40.f;
        const FVector aim = AimPoint(a), ctr = Loc(a);
        if (Visible(p.pawn, Eye(p), aim, a)) code = 1;
        else if (Visible(p.pawn, body, aim, a)) code = 2;
        else if (Visible(p.pawn, Eye(p), ctr, a)) code = 3;
    }
    if (code) {
        if (!everClear) Log("autocombat: first clear sight check (code %d, LineOfSightTo %d) on %s", code, los, ObjectName(a).c_str());
        everClear = true;
        g_losFailsNear = 0;
        return code;
    }
    if (!everClear && Dist(Loc(a), p.location) < 1200.f && ++g_losFailsNear >= 25) {
        g_losBroken = true;
        Log("autocombat: 25 sight checks within 1200 uu failed in a row and none ever clear (LineOfSightTo %d): sight checks off, range only", los);
        return 9;
    }
    return 0;
}
bool Sees(const LocalPlayer& p, void* a) { return SightCode(p, a) != 0; }
// The hard gate for every trigger pull, swing and cast (user, shift 9: "the bots should be waiting for line of
// sight"): checked at the pull, from the eye: LineOfSightTo, else a trace eye -> head, eye -> center. Not the
// body-height trace and not the "sight checks off" fallback that target selection accepts.
bool InWeaponHands(void* pawn);
void* SisterNearShot(const LocalPlayer& p, void* t) {
    static std::vector<void*> sisters;
    static float scanAt = -1e9f;
    if (g_now - scanAt > 1.f) {
        scanAt = g_now;
        sisters.clear();
        for (void* g : FindObjectsOfClass("Gatherer", "", 256))
            if (Level(g) == Level(p.pawn) && Alive(g) && !RepIsSuppressed(g)) sisters.push_back(g);
    }
    const FVector a = Eye(p), b = Loc(t);
    // Shift 19 (7-Gauntlet 02:49:27-36): the host held fire at SpawnedElectrifiedMeleeThug3 because the escorted
    // sister stood by it, and the thug killed her 9 s later. The escorted sister (PlayerEscortedGatherer) does not
    // stop gunfire at her attackers; only explosive splash (the grenade launcher) still holds.
    void* held = GetObjectProp(p.pawn, "ActiveHoldable");
    // Splash that may reach her: the grenade launcher, the chemical thrower, and any plasmid cast (Incinerate,
    // Electro Bolt on water): those still hold fire with her within 300 uu (coordinator).
    const std::string hc = held ? ClassName(held) : std::string();
    const bool splash = !InWeaponHands(p.pawn) || hc.find("GrenadeLauncher") != std::string::npos || hc.find("ChemicalThrower") != std::string::npos;
    const bool chemOnly = InWeaponHands(p.pawn) && hc.find("ChemicalThrower") != std::string::npos;
    for (void* g : sisters) {
        if (!Alive(g)) continue;
        const bool escorted = ClassName(g).find("PlayerEscortedGatherer") != std::string::npos;
        if (!splash && escorted) continue;
        // 2026-12-25 (coordinator, 3-Arcadia DefendMPRAmbush: the host held fire for 4 min with a sister 300 uu off the
        // line, and the stall rule console-killed 43 attackers): hold only when the shot itself could reach her.
        // Bullets: 60 uu of the line (to a little past the target) or 90 uu of the target. Splash (grenades, plasmids):
        // her within the 300 uu blast of the target, or 60 uu of the flight line. Chemical thrower stream: 300 / 150 uu.
        const float targetR = splash ? 300.f : 90.f;
        const float lineR = chemOnly ? 150.f : 60.f;
        const FVector c = Loc(g);
        if (Dist(c, b) < targetR) return g;
        const FVector ab{b.X - a.X, b.Y - a.Y, b.Z - a.Z}, ac{c.X - a.X, c.Y - a.Y, c.Z - a.Z};
        const float l2 = ab.X * ab.X + ab.Y * ab.Y + ab.Z * ab.Z;
        float u = l2 > 1.f ? (ac.X * ab.X + ac.Y * ab.Y + ac.Z * ab.Z) / l2 : 0.f;
        u = (std::max)(0.f, (std::min)(1.1f, u));
        const FVector q{a.X + ab.X * u, a.Y + ab.Y * u, a.Z + ab.Z * u};
        if (Dist(c, q) < lineR) return g;
    }
    return nullptr;
}
bool RecentlyHitPlayer(void* a, float window);
bool FireLos(const LocalPlayer& p, void* a) {
    PERF_SCOPE("ac.firelos");
    g_renderGated = 0;
    const int los = LosTo(p, a);
    if (los == 1) return true;
    if (TraceWorks(p.pawn) == 1) {
        if (Visible(p.pawn, Eye(p), AimPoint(a), a) || Visible(p.pawn, Eye(p), Loc(a), a)) return true;
        // Shift 10: a ceiling crawler clings to the ceiling; the trace to its centre/upper body ends in the
        // ceiling it hangs from. 30 uu below its centre is still its body.
        if (ClassName(a).find("Ceiling") != std::string::npos) {
            FVector low = Loc(a);
            low.Z -= 30.f;
            return Visible(p.pawn, Eye(p), low, a);
        }
        return false;
    }
    // No usable Trace: drawn on screen within 0.25 s (see RenderedRecently), same floor or within 1500 uu.
    {
        const float dd = Dist(Loc(a), p.location);
        if (RenderedRecently(p.pawn, a) == 1 && (fabsf(Loc(a).Z - p.location.Z) <= 300.f || dd <= 1500.f)) {
            static int n = 0;
            g_renderGated = 1;
            if (++n <= 3 || n % 200 == 0) Log("autocombat: fire gate: %s drawn on screen at %.0f uu (render visibility, #%d)", ObjectName(a).c_str(), dd, n);
            return true;
        }
    }
    // LineOfSightTo alone said blocked. It also says blocked for a ceiling crawler 99 uu away
    // (19:59 guest). Permissive then: within 400 uu, or the target hit a player in the last 6 s within 1200 uu.
    // Shift 15 (user: "aiming at enemies through floors"): the permissive fallback only on the same floor.
    const float d = Dist(Loc(a), p.location);
    const bool sameFloor = fabsf(Loc(a).Z - p.location.Z) <= 160.f;
    if (d <= 400.f && (sameFloor || d <= 200.f)) return true;
    if (d <= 1200.f && sameFloor && RecentlyHitPlayer(a, 6.f)) return true;
    return los == -1 && g_losBroken && sameFloor;  // no sight test works at all: range only, same floor
}

// Hits on players by enemies (ai.cpp): on the host every forwarded hit on a remote player's body,
// on a client every hit the host forwarded to us (the replica that did it).
struct HitTrack {
    float first = -1e9f, last = -1e9f;
    int n = 0, victim = -1;
    std::string set;
};
std::map<void*, HitTrack> g_hits;
bool RecentlyHitPlayer(void* a, float window) {
    auto it = g_hits.find(a);
    return it != g_hits.end() && g_now - it->second.last < window;
}
float g_freezeHitAt = -1e9f;  // last hit with a freezing stimulus on us

// ---- weapons --------------------------------------------------------------------------------------
struct WeaponInfo {
    const char* cls;
    float range;
    float tap;   // seconds between trigger pulls (0 = hold: automatic)
    int rank;
};
const WeaponInfo kWeapons[] = {
    {"MachineGun", 1800.f, 0.f, 1},   {"Shotgun", 900.f, 0.9f, 2},          {"Pistol", 1800.f, 0.35f, 3},
    {"Crossbow", 2500.f, 1.2f, 4},    {"ChemicalThrower", 700.f, 0.f, 5},   {"GrenadeLauncher", 1500.f, 1.5f, 6},
};
const WeaponInfo kWrench{"Wrench", 150.f, 0.65f, 9};
const WeaponInfo* InfoOf(const std::string& cls) {
    for (auto& w : kWeapons)
        if (cls == w.cls) return &w;
    if (cls == "Wrench") return &kWrench;
    return nullptr;
}
std::vector<void*> Holdables(void* pawn) {
    std::vector<void*> out;
    const int off = FindPropertyOffset(pawn, "Holdables");
    struct Arr { uintptr_t data; int32_t num, max; } arr{};
    if (off < 0 || !Rd(U(pawn) + off, arr) || arr.num <= 0 || arr.num > 64) return out;
    for (int i = 0; i < arr.num; ++i) {
        uintptr_t h = 0;
        if (Rd(arr.data + i * 4, h) && h) out.push_back(reinterpret_cast<void*>(h));
    }
    return out;
}
int Clip(void* w) { return IProp(w, "RoundsRemaining", 0); }
// Item class -> count in the player's inventories (InventoryManager.ItemInventory/ComponentInventory,
// ItemSlots of ItemStacks), as loadout.cpp reads them.
std::map<void*, int> InventoryCounts(void* pawn) {
    std::map<void*, int> out;
    void* im = GetObjectProp(pawn, "InventoryManager");
    for (const char* invName : {"ItemInventory", "ComponentInventory"}) {
        void* inv = im ? GetObjectProp(im, invName) : nullptr;
        const int off = inv ? FindPropertyOffset(inv, "ItemSlots") : -1;
        if (off < 0) continue;
        for (int i = 0; i < 120; ++i) {
            uintptr_t st = 0;
            if (!Rd(U(inv) + off + 4 * i, st) || !st) continue;
            void* cls = GetObjectProp(reinterpret_cast<void*>(st), "ItemClass");
            const int n = IProp(reinterpret_cast<void*>(st), "StackSize", 0);
            if (cls && n > 0) out[cls] += n;
        }
    }
    return out;
}
std::vector<void*> AmmoTypes(void* w) {
    std::vector<void*> out;
    const int off = FindPropertyOffset(w, "AvailableAmmoTypes");
    struct Arr { uintptr_t data; int32_t num, max; } arr{};
    if (off < 0 || !Rd(U(w) + off, arr) || arr.num <= 0 || arr.num > 8) return out;
    for (int i = 0; i < arr.num; ++i) {
        uintptr_t c = 0;
        if (Rd(arr.data + i * 4, c) && c) out.push_back(reinterpret_cast<void*>(c));
    }
    return out;
}
bool HasAmmoType(void* pawn, void* ammo) {
    bool has = false;
    return ammo && CallBool(pawn, L"HasAmmoRemaining", has, &ammo, sizeof(ammo)) && has;
}
// The ammo type a reload loads: PlayerWeapon.Reload / PlayReloadingAnimations take PendingAmmoSelection
// (set by Weapon.SelectAmmo, the ammo-switch key), then SetCurrentAmmoSelection(Pending) fills the clip
// with Min(clip, GetNumberOfItems(Pending)). CurrentAmmoSelection is only what is loaded now.
void* LoadAmmo(void* w) {
    void* pend = GetObjectProp(w, "PendingAmmoSelection");
    return pend ? pend : GetObjectProp(w, "CurrentAmmoSelection");
}
// 2026-12-25 (7-BossFight pass 2, 11:08:28): trap bolts lay a tripwire, they are no direct fire: the mortal guest
// shot them at Fontaine and was killed by its own wire (damager ShockPlayer0, TrapBoltWireStimuliSet). The host's
// crossbow with only trap bolts also kept the auto-restock away in 7-Gauntlet. Autocombat never fires them.
bool IsTrapAmmo(const void* a) { return a && ObjectName(a).find("TrapBolt") != std::string::npos; }
// Reserve of the type a reload loads.
bool Reserve(void* pawn, void* w) { return !IsTrapAmmo(LoadAmmo(w)) && HasAmmoType(pawn, LoadAmmo(w)); }
// Another ammo type of this weapon with rounds left (the user, 17:03: "do the bots really have no ammo?":
// only CurrentAmmoSelection was checked, so e.g. a pistol with armor-piercing rounds read as empty).
void* OtherAmmoWithRounds(void* pawn, void* w) {
    void* cur = LoadAmmo(w);
    for (void* a : AmmoTypes(w))
        if (a != cur && !IsTrapAmmo(a) && HasAmmoType(pawn, a)) return a;
    return nullptr;
}
bool HasAmmo(void* pawn, void* w) {
    if (GetBoolProp(w, "UsesAmmunition") == 0) return true;
    // Trap bolts loaded: not a combat weapon, unless another bolt type has rounds (SwitchAmmoIfEmpty loads it).
    // 2026-12-26 (7-Gauntlet 04:31): the host had 4 steel bolts behind loaded trap bolts and called itself gunless.
    if (IsTrapAmmo(GetObjectProp(w, "CurrentAmmoSelection"))) return OtherAmmoWithRounds(pawn, w) != nullptr;
    return Clip(w) > 0 || Reserve(pawn, w) || OtherAmmoWithRounds(pawn, w);
}
// Selected type empty (clip and reserve) but another type has rounds: switch to it.
// Shift 9 (the reload bug): this used SetCurrentAmmoSelection, which changed CurrentAmmoSelection (and the HUD,
// "0-3 Electric Buck") but left PendingAmmoSelection on the empty type. Reload then compared Current != Pending,
// started the reload state, and PlayReloadingAnimations found no rounds of the *pending* type: the clip stayed
// 0 on every call, the real R key included. Weapon.SelectAmmo sets PendingAmmoSelection, as the ammo-switch key
// does; the next reload loads it.
bool SwitchAmmoIfEmpty(void* pawn, void* w) {
    const bool trapLoaded = w && IsTrapAmmo(GetObjectProp(w, "CurrentAmmoSelection"));
    if (!w || GetBoolProp(w, "UsesAmmunition") == 0 || ((Clip(w) > 0 || Reserve(pawn, w)) && !trapLoaded)) return false;
    void* other = OtherAmmoWithRounds(pawn, w);
    if (!other) return false;
    static std::map<void*, float> triedAt;
    if (g_now - triedAt[w] < 5.f) return false;
    triedAt[w] = g_now;
    void* was = LoadAmmo(w);
    bool ok = false;
    const int size = FunctionParmsSize(w, L"SelectAmmo");
    if (size >= 4 && size <= 16) {
        uint8_t parms[16] = {};
        memcpy(parms, &other, 4);
        ok = CallFunction(w, L"SelectAmmo", parms, static_cast<size_t>(size)) && GetObjectProp(w, "PendingAmmoSelection") == other;
    }
    Log("autocombat: %s: ammo %s empty: SelectAmmo(%s) (parms %d) -> %d (current %s, pending %s)", ClassName(w).c_str(),
        was ? ObjectName(was).c_str() : "None", ObjectName(other).c_str(), size, ok,
        ObjectName(GetObjectProp(w, "CurrentAmmoSelection")).c_str(), ObjectName(GetObjectProp(w, "PendingAmmoSelection")).c_str());
    return ok;
}
// "autocombat: inventory: Pistol clip 0 [Pistol_Bullet* 0, Pistol_ArmorPiercing 5, ...]; ..." (* = loaded
// (CurrentAmmoSelection), > = pending (what the next reload loads) when it differs).
void LogInventory(void* pawn, const char* why) {
    const auto counts = InventoryCounts(pawn);
    std::string line;
    for (void* w : Holdables(pawn)) {
        if (GetBoolProp(w, "UsesAmmunition") != 1) continue;
        void* cur = GetObjectProp(w, "CurrentAmmoSelection");
        void* pend = GetObjectProp(w, "PendingAmmoSelection");
        line += " " + ClassName(w) + " clip " + std::to_string(Clip(w)) + " [";
        bool first = true;
        for (void* a : AmmoTypes(w)) {
            auto it = counts.find(a);
            line += (first ? "" : ", ") + ObjectName(a) + (a == cur ? "*" : "") + (a == pend && pend != cur ? ">" : "") + " " +
                    std::to_string(it == counts.end() ? 0 : it->second) + (HasAmmoType(pawn, a) ? "" : "(none)");
            first = false;
        }
        line += "];";
    }
    Log("autocombat: inventory (%s):%s eve %.0f", why, line.c_str(), FProp(pawn, "BioAmmo", -1.f));
}
bool Equip(void* pawn, void* w) {
    FNameValue n{};
    const std::string cls = ClassName(w);
    const std::wstring wc(cls.begin(), cls.end());
    if (!LookupName(wc.c_str(), n)) return false;
    const int size = FunctionParmsSize(pawn, L"EquipHoldableByClassName");
    if (size < 8 || size > 32) return false;
    uint8_t parms[32] = {};
    memcpy(parms, &n, sizeof(n));
    return CallFunction(pawn, L"EquipHoldableByClassName", parms, static_cast<size_t>(size));
}

// ---- plasmids (fallback when no gun has ammo) -----------------------------------------------------
// ShockPlayer.AvailableAbilities (array<class>) holds the equipped plasmids; EquipAbilityByClassName(name)
// switches the hands to one (SetActiveAbilityClass), UseActiveAbility/UseActiveAbilityRelease are the fire
// button in plasmid hands. EVE is ShockPlayer.BioAmmo.
std::vector<void*> Abilities(void* pawn) {
    std::vector<void*> out;
    const int off = FindPropertyOffset(pawn, "AvailableAbilities");
    struct Arr { uintptr_t data; int32_t num, max; } arr{};
    if (off < 0 || !Rd(U(pawn) + off, arr) || arr.num <= 0 || arr.num > 16) return out;
    for (int i = 0; i < arr.num; ++i) {
        uintptr_t c = 0;
        if (Rd(arr.data + i * 4, c) && c) out.push_back(reinterpret_cast<void*>(c));
    }
    return out;
}
// The attack plasmid to use: Electro Bolt (stuns, any target), else Incinerate.
void* AttackAbility(void* pawn) {
    void* best = nullptr;
    int rank = 9;
    for (void* a : Abilities(pawn)) {
        const std::string n = ObjectName(a);
        const int r = n.find("ElectricBolt") != std::string::npos ? 0 : n.find("Incineration") != std::string::npos ? 1 : 9;
        if (r < rank) {
            rank = r;
            best = a;
        }
    }
    return best;
}
float Eve(void* pawn) { return FProp(pawn, "BioAmmo", 0.f); }
bool InWeaponHands(void* pawn) {
    void* hands = GetObjectProp(pawn, "Hands");
    bool b = true;
    return !hands || !CallBool(hands, L"InWeaponsMode", b) || b;
}
bool EquipAbility(void* pawn, void* cls) {
    if (GrenadeAutoCatchOn()) return false;  // the grenade catch test keeps Telekinesis in hand
    FNameValue n{};
    const std::string name = ObjectName(cls);
    const std::wstring wn(name.begin(), name.end());
    if (!LookupName(wn.c_str(), n)) return false;
    const int size = FunctionParmsSize(pawn, L"EquipAbilityByClassName");
    if (size < 8 || size > 32) return false;
    uint8_t parms[32] = {};
    memcpy(parms, &n, sizeof(n));
    return CallFunction(pawn, L"EquipAbilityByClassName", parms, static_cast<size_t>(size));
}
struct PlasmidState {
    bool on = false;          // plasmid hands chosen by autocombat
    float castAt = -1e9f, releaseAt = -1e9f;
    int casts = 0;
} g_pl;
void CastPress(void* pawn) {
    CallVoid(pawn, L"UseActiveAbility");
    g_pl.castAt = g_now;
    g_pl.releaseAt = g_now + 0.25f;
    ++g_pl.casts;
}
void CastReleaseIfDue(void* pawn) {
    if (g_pl.releaseAt > 0.f && g_now >= g_pl.releaseAt) {
        CallVoid(pawn, L"UseActiveAbilityRelease");
        g_pl.releaseAt = -1e9f;
    }
}

// No gun with any ammo (clip or reserve, any type).
bool NoGunAmmo(void* pawn) {
    for (void* w : Holdables(pawn)) {
        const std::string c = ClassName(w);
        if (c == "Wrench" || c == "ResearchCamera" || GetBoolProp(w, "UsesAmmunition") != 1) continue;
        if (HasAmmo(pawn, w)) return false;
    }
    return true;
}
// Last resort (coordinator, shift 9; the user allows cheats for obstacles): every gun at 0 for over 60 s ->
// a logged CHEAT top-up of about two clips for the pistol, machine gun and shotgun. At most once per 3 min.
float g_tripAt = -1e9f;
extern std::map<std::string, int> g_clipMax;
extern std::map<std::string, float> g_emptyAt;
void* EscortSister(const LocalPlayer& p);
bool SplashWeapon(const std::string& cls);
void AmmoStarvationTopUp(const LocalPlayer& p) {
    // Shift 15 (user 22:13/22:17: restock "so combat never stalls"): every gun at or under one clip of rounds
    // (clip + all carried types) for 30 s -> a full LoadoutRestock, logged CHEAT, at most once per 3 min.
    static float lowSince = -1.f, lastAt = -1e9f, checkAt = -1e9f;
    if (!p.pawn || g_now - checkAt < 1.f) return;
    checkAt = g_now;
    const auto inv = InventoryCounts(p.pawn);
    int guns = 0, low = 0;
    std::string what;
    for (void* w : Holdables(p.pawn)) {
        const std::string c = ClassName(w);
        if (c == "Wrench" || c == "ResearchCamera" || GetBoolProp(w, "UsesAmmunition") != 1) continue;
        int total = Clip(w);
        if (IsTrapAmmo(GetObjectProp(w, "CurrentAmmoSelection"))) total = 0;  // loaded trap bolts are no rounds
        for (void* t : AmmoTypes(w)) {
            auto it = inv.find(t);
            if (it != inv.end() && !IsTrapAmmo(t)) total += it->second;
        }
        // 2026-12-26 (7-Gauntlet, 04:31): g_clipMax is learned from clips seen in combat; a gun never fired here read
        // 1, so the host's crossbow with 4 bolts (trap bolts loaded) counted as stocked, no restock came, and the
        // escorted sister died to a flying bot while every player had only the wrench. The stock clip sizes are the floor.
        static const std::map<std::string, int> kStockClip = {{"Pistol", 6},          {"MachineGun", 40},     {"Shotgun", 4},
                                                              {"GrenadeLauncher", 6}, {"ChemicalThrower", 100}, {"Crossbow", 5}};
        auto sc = kStockClip.find(c);
        const int mag = std::max({1, g_clipMax[c], sc == kStockClip.end() ? 1 : sc->second});
        ++guns;
        // Shift 20 (coordinator): during an escort the grenade launcher and the chemical thrower are no use near
        // her (03:26 the host had 578 rounds of chemicals and nothing else): they count as low.
        // 2026-12-25 (7-Gauntlet pass 2): the host had only trap bolts in the crossbow, which the reload rule treats as
        // empty for 60 s at a time (14 counted, none fired), so no restock came; it fought nothing for 10 min while
        // the BASC ambush held the escort. A gun under that rule counts as low.
        auto em = g_emptyAt.find(c);
        const bool treatedEmpty = em != g_emptyAt.end() && g_now - em->second < 60.f;
        if (total <= mag || treatedEmpty || (SplashWeapon(c) && EscortSister(p))) ++low;
        what += " " + c + " " + std::to_string(total);
    }
    if (guns == 0 || low < guns) {
        lowSince = -1.f;
        return;
    }
    if (lowSince < 0.f) lowSince = g_now;
    if (g_now - lowSince < 30.f || g_now - lastAt < 180.f) return;
    lastAt = g_now;
    lowSince = -1.f;
    Log("autocombat: every gun at or under one clip for 30 s (%s ): full restock", what.c_str());
    LoadoutRestock(p.pawn, "ammo low, auto-restock");
}
// EVE refill for the plasmid fallback: UseHypoOfType('BioAmmoHypo') on the controller (what R does without a
// gun out), at most once per 5 s.
bool UseEveHypo(const LocalPlayer& p) {
    static float at = -1e9f;
    if (g_now - at < 5.f) return false;
    at = g_now;
    FNameValue n{};
    if (!LookupName(L"BioAmmoHypo", n)) return false;
    const int size = FunctionParmsSize(p.controller, L"UseHypoOfType");
    if (size < 8 || size > 32) return false;
    uint8_t parms[32] = {};
    memcpy(parms, &n, sizeof(n));
    const float before = Eve(p.pawn);
    const bool ok = CallFunction(p.controller, L"UseHypoOfType", parms, static_cast<size_t>(size));
    Log("autocombat: EVE %.0f: UseHypoOfType(BioAmmoHypo) -> %d (EVE now %.0f)", before, ok, Eve(p.pawn));
    return ok;
}

// ---- targets --------------------------------------------------------------------------------------
struct Cand {
    void* a = nullptr;
    float dist = 0.f;
    bool attacking = false;  // its attack target is a player or a player's body
    bool protector = false;
    std::string victim;      // whom it attacks
};
struct Tracked {
    float hp = 0.f, droppedAt = -1e9f;
};
std::map<void*, Tracked> g_hp;
std::map<void*, std::string> g_rejectWhy;  // last logged reason per pawn (logged when it changes)
void Reject(void* a, float d, const char* why) {
    std::string& w = g_rejectWhy[a];
    if (w == why) return;
    w = why;
    Log("autocombat: not a target: %s (%s) %.0f uu: %s", ObjectName(a).c_str(), ClassName(a).c_str(), d, why);
}
std::vector<Cand> g_cands;
float g_scanAt = -1e9f;
std::map<void*, float> g_meleeSkip;  // targets the wrench could not hit (until)

struct State {
    void* target = nullptr;
    void* targetCls = nullptr;
    float since = 0.f, seenAt = 0.f, firedAt = -1e9f, equipAt = -1e9f, reloadAt = -1e9f, engagedSince = -1e9f;
    float cooldownUntil = -1e9f;
    bool firing = false;
    bool melee = false;
    int shots = 0;
    int hits = 0;           // health drops of the target within 0.8 s of our trigger
    float lastHp = -1.f;
    bool killed = false;
    bool meleeClear = true;     // wrench: the target is in plain reach (sight clear, height within 80 uu)
    float meleeSince = -1.f;    // in swing range since
    int meleeHits0 = 0, meleeShots0 = 0;
    int losAvoided = 0;         // trigger pulls held back: no line of sight from the eye at that moment
    float fireLosAt = -1e9f;    // last time the eye had a line to the target
    float losAvoidAt = -1e9f;
    // PvP engagement distance at the trigger pulls (user: bots stacked instead of shooting at range)
    float shotDistSum = 0.f, shotDistMin = 1e9f;
    int shotDistN = 0;
    int renderPulls = 0, wallPulls = 0;
    float strafeFlipAt = 0.f;
    int strafeSide = 1;
    // Smarter strafing (user 2026-12-22: "swaying back and forth while shooting"): moving vs standing hit rates
    bool strafing = false;
    int stillShots = 0, stillHits = 0, moveShots = 0, moveHits = 0;
    int legs = 0, legsBlocked = 0;
    float strafeTo = 0.f;  // leg length (uu)
} g_st;
float g_selfHp = -1.f, g_hurtAt = -1e9f;
float g_teamBlockAt = -1e9f;  // a teammate stood on the line of fire  // the local pawn's health / last time it dropped
FVector g_selfLoc{};  // the local pawn's location at the last tick (shot distance samples)
// 2026-12-25 (7-BossFight, guest alone): the guest fought Fontaine's fire phase with kerosene for minutes, 1 hp a hit
// (he resists it), with 200 machine-gun rounds unused. A weapon whose pulls take next to nothing off a target for 8 s
// is set aside for that kind of target for 90 s (ChooseWeapon).
struct WeaponEffect {
    void* target = nullptr;
    std::string weapon;
    float hp0 = -1.f, at = 0.f;
    int pulls = 0;
} g_eff;
std::map<std::string, float> g_ineffectiveAt;  // "<weapon class>|<target class>" -> when it was set aside
bool WeaponIneffective(const std::string& weapon, void* target) {
    if (!target) return false;
    auto it = g_ineffectiveAt.find(weapon + "|" + ClassName(target));
    return it != g_ineffectiveAt.end() && g_now - it->second < 90.f;
}
void NoteWeaponEffect() {
    void* pawn = ReadLocalPlayer().pawn;
    void* w = pawn ? GetObjectProp(pawn, "ActiveHoldable") : nullptr;
    if (!w || !g_st.target) return;
    const std::string wc = ClassName(w);
    if (wc == "Wrench") return;
    const float hp = FProp(g_st.target, "Health", -1.f);
    if (g_eff.target != g_st.target || g_eff.weapon != wc || hp < 0.f || hp > g_eff.hp0 + 200.f) g_eff = WeaponEffect{g_st.target, wc, hp, g_now, 0};
    ++g_eff.pulls;
    if (g_eff.pulls < 8 || g_now - g_eff.at < 8.f) return;
    const float maxHp = FProp(g_st.target, "MaxHealth", 0.f);
    const float lost = g_eff.hp0 - hp, enough = (std::max)(25.f, 0.02f * maxHp);
    if (lost < enough) {
        g_ineffectiveAt[wc + "|" + ClassName(g_st.target)] = g_now;
        Log("autocombat: %s barely hurts %s (%s): %.0f hp in %d pulls over %.0f s (needs %.0f): set aside for 90 s", wc.c_str(),
            ObjectName(g_st.target).c_str(), ClassName(g_st.target).c_str(), lost, g_eff.pulls, g_now - g_eff.at, enough);
    }
    g_eff = WeaponEffect{};
}
void NoteShotDist() {
    if (!g_st.target) return;
    NoteWeaponEffect();
    const FVector t = Loc(g_st.target);
    const float dx = t.X - g_selfLoc.X, dy = t.Y - g_selfLoc.Y, dz = t.Z - g_selfLoc.Z;
    const float d = sqrtf(dx * dx + dy * dy + dz * dz);
    g_st.shotDistSum += d;
    if (g_renderGated) ++g_st.renderPulls;
    if (TraceWorks(ReadLocalPlayer().pawn) == 1 && !Visible(ReadLocalPlayer().pawn, Eye(ReadLocalPlayer()), AimPoint(g_st.target), g_st.target))
        ++g_st.wallPulls;  // first impact on world geometry (metric: through-wall shots)
    g_st.shotDistMin = (std::min)(g_st.shotDistMin, d);
    ++g_st.shotDistN;
    ++(g_st.strafing ? g_st.moveShots : g_st.stillShots);
}

struct Stats {
    std::string map;
    float engaged = 0.f;
    int kills = 0, engagements = 0, shots = 0, bdKills = 0, hits = 0;
} g_stats;

void* EscortSister(const LocalPlayer& p);
// 2026-12-25: a client's replica of Fontaine keeps bInChair from the load (not replicated); there he is in the chair only
// while within 400 uu of his drain marker.
bool AtlasInChair(void* a) {
    if (!a || GetBoolProp(a, "bInChair") != 1) return false;
    if (IsHost() || WorldHostChairKnown()) return true;  // the host's word (world.cpp HostState)
    void* dm = GetObjectProp(a, "PlayerDrainPosition");
    return !dm || Dist(Loc(dm), Loc(a)) <= 400.f;
}
// Shift 20: Fontaine (SpawnedAtlas, 7-BossFight) is no Aggressor; out of his chair he is the fight.
bool g_atlasSafe = false;
bool Fighter(void* a) {
    return IsA(a, "Aggressor") || IsA(a, "SecurityBot") || IsA(a, "Turret") || (IsA(a, "Atlas") && !g_atlasSafe && !AtlasInChair(a));
}
// Pawns the route wants dead (shift 9: a story item in a living enemy's loot, e.g. a Big Daddy): fought on
// purpose, even a Big Daddy that is not attacking (autopilot.cpp's story-holder search sets this).
std::map<void*, float> g_wanted;
std::map<void*, float> g_losSkip;  // target -> until: dropped for no line of sight (overrides "attacking")
bool Wanted(void* a) {
    auto it = g_wanted.find(a);
    return it != g_wanted.end() && it->second > g_now;
}

// PvP test play (2026-12-22): during the match phase of FFA/TDM the autopilot also fights the other players'
// bodies (enemies only: TDM teammates are skipped), so test matches play out. [Autopilot] PvpTargets=0 turns it off.
// A PvP round is in its match phase (FFA/TDM): range bands and separation rules apply.
int g_rangeBands = -1;  // [Autopilot] PvpRangeBands (1), !autocombat bands on|off
float g_needIncinerateAt = -1e9f;  // see AutoCombatNeedsIncinerate
bool g_meltOn = true;   // [Autopilot] MeltIce (1), !autocombat melt on|off
// Test aid (2026-12-26, special-ammo coverage): "!autocombat prefer <WeaponClass> [ammo part]" makes this copy fight
// with that weapon while it has ammo, loading the ammo type whose name holds the part (e.g. Crossbow SuperHeated).
// "!autocombat prefer off" ends it. Logged; the usual weapon choice applies when the weapon is empty.
std::string g_preferWeapon, g_preferAmmo;
float g_preferAmmoAt = -1e9f;
bool PvpFight() {
    if (g_rangeBands < 0) g_rangeBands = GetPrivateProfileIntW(L"Autopilot", L"PvpRangeBands", 1, ConfigPath().c_str()) != 0;
    // Horde too (the 6-Slums horde 12:38-12:45 ran the campaign objective route: the hunt was FFA/TDM only).
    return g_rangeBands && (PvpModesArenaPhase() == 3 || PvpModesHordeLive());
}
// The point `keep` uu short of `to`, on the line from `from` (never the target's own position).
// Engagement band of a weapon for PvP fights (uu).
void WeaponBand(void* weapon, float& lo, float& hi) {
    lo = 600.f, hi = 1500.f;
    const std::string wc = weapon ? ClassName(weapon) : "";
    if (wc == "Shotgun") lo = 300.f, hi = 700.f;
    else if (wc == "Crossbow") lo = 800.f, hi = 2500.f;
    else if (wc == "GrenadeLauncher") lo = 700.f, hi = 2000.f;
    else if (wc == "ChemicalThrower") lo = 250.f, hi = 600.f;
}
FVector StopShort(const FVector& from, const FVector& to, float keep) {
    const float dx = from.X - to.X, dy = from.Y - to.Y;
    const float len = sqrtf(dx * dx + dy * dy);
    if (len < 1.f) return from;
    const float k = (std::min)(keep, len) / len;
    return FVector{to.X + dx * k, to.Y + dy * k, to.Z};
}
bool PvpEnemyBody(void* a) {
    static const bool on = GetPrivateProfileIntW(L"Autopilot", L"PvpTargets", 1, ConfigPath().c_str()) != 0;
    const int owner = PuppetOwnerOf(a);
    if (!on || owner < 0 || PvpModesArenaPhase() != 3) return false;
    const uint8_t me = LocalPlayerId(), them = static_cast<uint8_t>(owner);
    const uint8_t tm = PvpModesTeamOf(me), tt = PvpModesTeamOf(them);
    return tm == 0xFF || tt == 0xFF || tm != tt;
}

void Scan(const LocalPlayer& p) {
    PERF_SCOPE("ac.scan");
    g_cands.clear();
    const bool host = IsHost();
    // 2026-12-26 04:42 (7-Gauntlet, 3 clients): a flying security bot killed the escorted sister. On both guests its
    // replica was "machine not attacking a player (dormant / neutral)": a replica has no attack target here, and the
    // sister rule below asked GetAttackTarget on the host only. On a client: while her replica loses health (5 s), an
    // enemy within 1200 uu of her counts as attacking her.
    static void* sisSeen = nullptr;
    static float sisHp = -1.f, sisHurtAt = -1e9f;
    void* sisNow = host ? nullptr : EscortSister(p);
    if (sisNow) {
        const float h = FProp(sisNow, "Health", 0.f);
        if (sisNow == sisSeen && sisHp > 0.f && h < sisHp - 0.5f) {
            if (g_now - sisHurtAt > 10.f) Log("autocombat: the escorted sister %s is losing health here (%.0f -> %.0f): enemies within 1200 uu of her come first", ObjectName(sisNow).c_str(), sisHp, h);
            sisHurtAt = g_now;
        }
        sisSeen = sisNow;
        sisHp = h;
    }
    const bool sisHurt = sisNow && g_now - sisHurtAt < 5.f;
    for (void* a : FindObjectsOfClass("ShockAI", "", 4096)) {
        const bool pvpBody = PvpEnemyBody(a);
        if (a == p.pawn || Level(a) != Level(p.pawn) || !Alive(a) || IsA(a, "ShockPlayer") || (PuppetOwnerOf(a) >= 0 && !pvpBody)) continue;
        if (IsA(a, "Gatherer")) continue;
        if (IsA(a, "Atlas") && (g_atlasSafe || AtlasInChair(a))) continue;  // in his chair: drained, not shot (atlassafe: never)
        // Shift 20 (7-Gauntlet 03:0x-03:19): SpawnedDeck7SecurityCamera0, 450 uu from the escorted sister, called
        // about 42 security bots onto her ambush spot. During an escort (host) a camera within 1500 uu of her is
        // shot like an enemy; otherwise cameras are left alone (they raise the alarm as in a normal game).
        bool escortCam = false;
        if (IsA(a, "SecurityCamera")) {
            void* her = host ? EscortSister(p) : nullptr;
            if (!her || Dist(Loc(a), Loc(her)) > 1500.f) continue;
            escortCam = true;
        }
        // 2026-12-25 (7-Gauntlet escort with no cheats): 'OutsideAtriumTurret' was left alone as "dormant" at 1085 uu, then
        // killed the sister with its minigun 2 min later (and a Deck7 kerosene turret another). During an escort (host) a
        // turret within 1500 uu of her is shot pre-emptively, like a camera (hacked ones are still rejected below).
        if (!escortCam && IsA(a, "Turret")) {
            void* her = host ? EscortSister(p) : nullptr;
            if (her && Dist(Loc(a), Loc(her)) < 1500.f) escortCam = true;
        }
        const bool protector = IsA(a, "Protector");
        const float d = Dist(Loc(a), p.location);
        // Hitting a player right now (forwarded hits): a target whatever its kind, range or sight.
        auto hit = g_hits.find(a);
        const bool hitting = hit != g_hits.end() && g_now - hit->second.last < 6.f;
        bool aggressive = false;
        CallBool(a, L"IsAggressive", aggressive);
        const bool wanted = Wanted(a);
        if (!protector && !Fighter(a) && !hitting && !aggressive && !wanted && !escortCam && !pvpBody) {
            if (d < 2600.f) Reject(a, d, "not a fighting kind (neutral)");
            continue;
        }
        if (d > 4000.f) continue;
        if (AutoCombatIsPlayersFriend(a)) {
            Reject(a, d, "friend of the players (hacked)");
            continue;
        }
        // Shift 10 (19:23, user "the bots are just standing around"): a target dropped for no line of sight was
        // picked again at once because it was "attacking player 1": out of sight, attacking or not, it waits 20 s
        // (unless it is on top of us).
        if (g_losSkip.count(a) && g_losSkip[a] > g_now && d > 300.f) {
            Reject(a, d, "dropped for no line of sight: skipped 20 s (attacking or not)");
            continue;
        }
        if (g_meleeSkip.count(a) && g_meleeSkip[a] > g_now && !hitting) {
            Reject(a, d, "dropped recently (no hits, no damage or out of sight): skipped for a while");
            continue;
        }
        // Shift 15 (user 22:2x: "bots are aiming at enemies through floors and stuff, which is eating up quest time"):
        // over 160 uu up or down and over 300 uu away is another floor, unless the engine's own sight check
        // (Pawn.LineOfSightTo) sees it (an atrium, a balcony in view).
        // (13:22 horde: LosTo is unusable in this build (always -1): every enemy on the stairs was "another floor"; the
        // native sight trace decides.)
        // 2026-12-24 (7-Gauntlet): the escorted sister stood still for minutes while Repopulator (439 uu, a floor up) and
        // Mid6Ambusher (939 uu) attacked her; both were "not attacking" (their target was her, not a player) or out of
        // sight, so the host stood by her doing nothing. An enemy whose attack target is the escorted sister is a target
        // within 2600 uu whatever the floor or sight (the fight walks the nav path to get a line of sight).
        bool onSister = false;
        if (host) {
            void* peg = EscortSister(p);
            void* at = nullptr;
            onSister = peg && CallRet(a, L"GetAttackTarget", &at, sizeof(at)) && at == peg;
        } else if (sisHurt && Dist(Loc(a), Loc(sisNow)) < 1200.f) {
            onSister = true;
        }
        if (!onSister && fabsf(Loc(a).Z - p.location.Z) > 160.f && d > 300.f && LosTo(p, a) != 1 && !FireLos(p, a)) {
            Reject(a, d, "another floor (over 160 uu up/down) and not in sight");
            continue;
        }
        const bool replica = IsEnemyReplica(a);
        if (host && !replica && !pvpBody && GetBoolProp(a, "bDoNotTakeAnyDamage") == 1 && !hitting) {
            Reject(a, d, "bDoNotTakeAnyDamage (scripted)");
            continue;
        }
        Cand c;
        c.a = a;
        c.dist = d;
        c.protector = protector;
        if (hitting) {
            c.attacking = true;
            c.victim = hit->second.victim < 0 ? "me" : "player " + std::to_string(hit->second.victim);
        }
        if (host) {
            void* t = nullptr;
            if (CallRet(a, L"GetAttackTarget", &t, sizeof(t)) && t) {
                const int owner = PuppetOwnerOf(t);
                if (t == p.pawn) c.victim = "me";
                else if (owner >= 0) c.victim = "player " + std::to_string(owner);
                c.attacking = !c.victim.empty();
            }
        }
        if (onSister) {
            c.attacking = true;
            if (c.victim.empty()) c.victim = "the escorted sister";
        }
        Tracked& tr = g_hp[a];
        const float hp = FProp(a, "Health", 0.f);
        if (tr.hp > 0.f && hp < tr.hp - 0.5f) tr.droppedAt = g_now;
        tr.hp = hp;
        if (protector && !c.attacking && g_now - tr.droppedAt < 8.f) c.attacking = true;  // someone is fighting it
        if (wanted || pvpBody) c.attacking = true;  // engage on purpose: holds a story item / PvP enemy
        if (protector && !c.attacking) {
            Reject(a, d, "Big Daddy not fighting us");
            continue;
        }
        // 2026-12-23 (user: "the host is shooting at a friendly (neutral) sec bot instead of the enemy target"; 1-Medical
        // 20:11:27 the host picked the dormant 'DormantBot' before its hack): a machine (security bot, turret, camera)
        // is a target only while it attacks a player, hits one, or is aggressive; a dormant, neutral or hacked one is
        // left alone (hacked ones are rejected above).
        if ((IsA(a, "SecurityBot") || IsA(a, "Turret")) && !c.attacking && !hitting && !aggressive && !escortCam && !wanted) {
            Reject(a, d, "machine not attacking a player (dormant / neutral)");
            continue;
        }
        if (!hitting && d > (c.attacking ? 2600.f : 1800.f)) {
            Reject(a, d, c.attacking ? "attacking but over 2600 uu" : "over 1800 uu, not attacking");
            continue;
        }
        if (!hitting && !onSister && !Sees(p, a)) {
            Reject(a, d, c.attacking ? "attacking but no line of sight" : "no line of sight");
            continue;
        }
        g_rejectWhy.erase(a);
        g_cands.push_back(c);
    }
}

void Cease(const LocalPlayer& p) {
    if (!g_st.firing) return;
    g_st.firing = false;
    uint8_t parms[16] = {};
    const int size = FunctionParmsSize(p.controller, L"CeaseFiring");
    if (size >= 0 && size <= 16) CallFunction(p.controller, L"CeaseFiring", size ? parms : nullptr, static_cast<size_t>(size));
}
bool Begin(const LocalPlayer& p) {
    uint8_t parms[16] = {};
    const int size = FunctionParmsSize(p.controller, L"BeginFiring");
    if (size < 0 || size > 16) return false;
    const bool ok = CallFunction(p.controller, L"BeginFiring", size ? parms : nullptr, static_cast<size_t>(size));
    if (ok) {
        g_st.firing = true;
        ++g_st.shots; NoteShotDist();
        ++g_stats.shots;
    }
    return ok;
}

void DropTarget(const LocalPlayer& p, const char* why) {
    if (!g_st.target) return;
    Cease(p);
    char dist[160] = "";
    if (g_st.shotDistN)
        snprintf(dist, sizeof(dist), ", engagement distance min %.0f avg %.0f uu (%d pulls; %d render-gated, %d into a wall)",
                 g_st.shotDistMin, g_st.shotDistSum / g_st.shotDistN, g_st.shotDistN, g_st.renderPulls, g_st.wallPulls);
    g_st.renderPulls = g_st.wallPulls = 0;
    if (g_st.stillShots + g_st.moveShots)
        Log("autocombat: movement while firing on %s: standing %d pulls %d hits (%.0f%%), strafing %d pulls %d hits (%.0f%%); "
            "%d strafe legs (%d turned back by a wall/ledge)",
            ObjectName(g_st.target).c_str(), g_st.stillShots, g_st.stillHits, g_st.stillShots ? 100.f * g_st.stillHits / g_st.stillShots : 0.f,
            g_st.moveShots, g_st.moveHits, g_st.moveShots ? 100.f * g_st.moveHits / g_st.moveShots : 0.f, g_st.legs, g_st.legsBlocked);
    g_st.stillShots = g_st.stillHits = g_st.moveShots = g_st.moveHits = g_st.legs = g_st.legsBlocked = 0;
    g_st.strafing = false;
    Log("autocombat: done with %s after %.1f s, %d trigger pulls, %d hits (%.0f%%), %d LOS-blocked pulls avoided (%s)%s%s",
        ObjectName(g_st.target).c_str(), g_now - g_st.since, g_st.shots, g_st.hits, g_st.shots ? 100.f * g_st.hits / g_st.shots : 0.f,
        g_st.losAvoided, why, PuppetOwnerOf(g_st.target) >= 0 ? " [player body]" : "", dist);
    g_st.shotDistSum = 0.f;
    g_st.shotDistMin = 1e9f;
    g_st.shotDistN = 0;
    g_st.losAvoided = 0;
    g_st.fireLosAt = -1e9f;
    g_st.hits = 0;
    g_st.lastHp = -1.f;
    g_st.target = nullptr;
    g_st.targetCls = nullptr;
}

// Draw a weapon when none is held (after Continue the players held nothing: "combat: local weapon none").
void EnsureWeapon(const LocalPlayer& p) {
    static float at = -1e9f;
    if (g_now - at < 3.f) return;
    at = g_now;
    if (GetObjectProp(p.pawn, "ActiveHoldable") || GetObjectProp(p.pawn, "PendingHoldable")) return;
    void* best = nullptr;
    int bestRank = 99;
    for (void* w : Holdables(p.pawn)) {
        const WeaponInfo* i = InfoOf(ClassName(w));
        if (!i) continue;
        const int r = i == &kWrench ? 8 : (HasAmmo(p.pawn, w) ? i->rank : 20);
        if (r < bestRank) {
            bestRank = r;
            best = w;
        }
    }
    if (!best) return;
    const bool ok = Equip(p.pawn, best);
    Log("autocombat: no weapon drawn: equipping %s -> %d", ClassName(best).c_str(), ok);
}

// Guns found empty in hand (class -> time). A holstered gun's ammo reads as available although it
// was just emptied (14:20: ChemicalThrower -> Wrench "out of ammo", then back to the same empty
// ChemicalThrower), so one found empty is skipped for 60 s or until the player picks up something.
std::map<std::string, float> g_emptyAt;
int g_lastLootCount = -1;
// The weapon for a target at distance d (nullptr: keep the current one).
// Reload (the user, 17:21: "the bots don't know how to reload"). Controller.Reload resolves to the
// controller's 'Reload' hands *state* here, not a function, so the call returned 1 and did nothing (17:20:
// "Shotgun clip empty: Reload -> 1" every 3 s with 2 IonicBuck + 5 HighExplosiveBuck in the pack, 0 pulls).
// Weapon.Reload (no parameters) is the real one. The fullest clip seen per class stands in for the clip size.
std::map<std::string, int> g_clipMax;
struct ReloadWatch {
    void* w = nullptr;
    int clip0 = 0;
    float at = -1e9f;
    int fails = 0;
    int method = 0;      // the one tried last
    int good = 0;        // the one that filled a clip (shift 9: HandleReloadAndBioAmmo, the R key, works once the ammo is pending)
} g_rw;
// 17:26: Weapon.Reload and ShockPlayerController.Reload both returned 1 and left the clip at 0. The R key
// runs ShockPlayerController.HandleReloadAndBioAmmo; the three are tried in turn until one fills a clip.
const wchar_t* const kReloadFns[] = {L"HandleReloadAndBioAmmo", L"Weapon.Reload", L"Reload"};
bool ReloadWeapon(const LocalPlayer& p, void* w, const char* why) {
    if (!w || GetBoolProp(w, "UsesAmmunition") != 1) return false;
    SwitchAmmoIfEmpty(p.pawn, w);
    if (!Reserve(p.pawn, w)) return false;
    const auto counts = InventoryCounts(p.pawn);
    void* ammo = LoadAmmo(w);
    auto it = counts.find(ammo);
    const int clip = Clip(w), mx = g_clipMax[ClassName(w)];
    const int m = g_rw.good >= 0 ? g_rw.good : g_rw.method;
    bool ok = false;
    if (m == 1) ok = FunctionParmsSize(w, L"Reload") == 0 && CallFunction(w, L"Reload", nullptr, 0);
    else ok = CallVoid(p.controller, kReloadFns[m]);
    g_rw.method = m;
    g_rw.w = w;
    g_rw.clip0 = clip;
    g_rw.at = g_now;
    Log("autocombat: reload %s (%s): clip %d/%s, reserve %d %s; %ls -> %d", ClassName(w).c_str(), why, clip,
        mx > 0 ? std::to_string(mx).c_str() : "?", it == counts.end() ? 0 : it->second, ammo ? ObjectName(ammo).c_str() : "-",
        kReloadFns[m], ok);
    return ok;
}
// 3 s after a reload: did the clip fill? Two failed reloads in a row: the weapon counts as empty for 60 s.
void CheckReload(const LocalPlayer& p) {
    for (void* w : Holdables(p.pawn)) {
        const int c = Clip(w);
        int& m = g_clipMax[ClassName(w)];
        if (c > m) m = c;
    }
    if (!g_rw.w || g_now - g_rw.at < 3.f) return;
    const int c = Clip(g_rw.w);
    if (c > g_rw.clip0) {
        Log("autocombat: reload %s done: clip %d -> %d (%ls)", ClassName(g_rw.w).c_str(), g_rw.clip0, c, kReloadFns[g_rw.method]);
        g_rw.fails = 0;
        g_rw.good = g_rw.method;
    } else if (g_rw.good < 0 && (g_rw.method = (g_rw.method + 1) % 3) != 0) {
        Log("autocombat: reload %s: clip still %d after %ls; trying %ls next", ClassName(g_rw.w).c_str(), c,
            kReloadFns[(g_rw.method + 2) % 3], kReloadFns[g_rw.method]);
    } else if (++g_rw.fails >= 2) {
        Log("autocombat: reload %s did not fill the clip twice: treating it as empty for 60 s", ClassName(g_rw.w).c_str());
        g_emptyAt[ClassName(g_rw.w)] = g_now;
        g_rw.fails = 0;
    }
    g_rw.w = nullptr;
}
// A weak target the wrench may finish at point-blank range while guns have ammo: not a Big Daddy, low health.
bool WeakTarget(void* t) { return t && !IsA(t, "Protector") && FProp(t, "Health", 0.f) <= 150.f; }
// Shift 19: the escorted sister (SpawnedPlayerEscortedGatherer) in this level, cached 1 s.
void* EscortSister(const LocalPlayer& p) {
    static void* peg = nullptr;
    static float at = -1e9f;
    if (g_now - at > 1.f) {
        at = g_now;
        peg = nullptr;
        for (void* g : FindObjectsOfClass("SpawnedPlayerEscortedGatherer", "", 16))
            if (Level(g) == Level(p.pawn) && Alive(g) && !RepIsSuppressed(g)) peg = g;  // shift 20: not a stale copy
    }
    return peg && Alive(peg) ? peg : nullptr;
}
float g_splashSisterAt = -1e9f;  // last switch away from a splash weapon for the escorted sister
bool SplashWeapon(const std::string& cls) { return cls == "GrenadeLauncher" || cls == "ChemicalThrower"; }
// The target stands within 400 uu of the escorted sister: no splash weapon (02:58 the host held fire for minutes with
// the grenade launcher in hand while thugs hit her; its shotgun had 26 shells).
// 03:04:54 (8fad350): the target was 1286 uu off, she stood by the host, so the shot line passed her: same geometry as
// SisterNearShot (300 uu of the line from the eye), else the grenade launcher came back and held fire for 50 s.
// Shift 20 (7-Gauntlet 03:26-03:28): the host's only gun ammo was the chemical thrower; near her it was always
// set aside, the host had the wrench only, and turret OutsideAtriumTurret killed her. The chemical thrower's stream
// is narrow: it is held back only with her within 300 uu of the target or 150 uu of the line (coordinator rule).
bool SplashNearSister(const LocalPlayer& p, void* target, const std::string& cls = std::string()) {
    void* peg = target ? EscortSister(p) : nullptr;
    if (!peg) return false;
    const bool chem = cls == "ChemicalThrower";
    const FVector a = Eye(p), b = Loc(target), c = Loc(peg);
    if (Dist(b, c) < (chem ? 300.f : 400.f)) return true;
    const FVector ab{b.X - a.X, b.Y - a.Y, b.Z - a.Z}, ac{c.X - a.X, c.Y - a.Y, c.Z - a.Z};
    const float l2 = ab.X * ab.X + ab.Y * ab.Y + ab.Z * ab.Z;
    float u = l2 > 1.f ? (ac.X * ab.X + ac.Y * ab.Y + ac.Z * ab.Z) / l2 : 0.f;
    u = (std::max)(0.f, (std::min)(1.f, u));
    const FVector q{a.X + ab.X * u, a.Y + ab.Y * u, a.Z + ab.Z * u};
    return Dist(c, q) < (chem ? 150.f : 300.f);
}
void* ChooseWeapon(const LocalPlayer& p, float d, void* target = nullptr) {
    std::vector<void*> hs = Holdables(p.pawn);
    void* wrench = nullptr;
    for (void* w : hs)
        if (ClassName(w) == "Wrench") wrench = w;
    // Guns first at any range (the user, 17:03: "use guns close range too"); the wrench only with no gun
    // ammo, or for a weak target within 150 uu.
    if (wrench && d < 150.f && WeakTarget(target)) return wrench;
    if (!g_preferWeapon.empty())
        for (void* w : hs)
            if (ClassName(w) == g_preferWeapon && (g_preferWeapon == "Wrench" || HasAmmo(p.pawn, w))) return w;
    void* inRange = nullptr;
    void* any = nullptr;
    int rIn = 99, rAny = 99;
    for (void* w : hs) {
        const WeaponInfo* i = InfoOf(ClassName(w));
        if (!i || i == &kWrench || !HasAmmo(p.pawn, w)) continue;
        if (SplashWeapon(ClassName(w)) && SplashNearSister(p, target, ClassName(w))) continue;
        if (WeaponIneffective(ClassName(w), target)) continue;
        auto e = g_emptyAt.find(ClassName(w));
        if (e != g_emptyAt.end() && g_now - e->second < 60.f) continue;
        int rank = i->rank;
        // Close range: the shotgun, then the chemical thrower, before the rest.
        if (d < 600.f && ClassName(w) == "Shotgun") rank = -2;
        else if (d < 500.f && ClassName(w) == "ChemicalThrower") rank = -1;
        if (i->range >= d && rank < rIn) {
            rIn = rank;
            inRange = w;
        }
        if (rank < rAny) {
            rAny = rank;
            any = w;
        }
    }
    if (inRange) return inRange;
    if (any) return any;
    return wrench;
}

std::string MapNow() { return CurrentMapName(); }
void StatsForMap() {
    const std::string m = MapNow();
    if (m == g_stats.map) return;
    if (!g_stats.map.empty() && (g_stats.engagements || g_stats.shots))
        Log("autocombat: level %s summary: %d engagements, %.0f s in combat, %d trigger pulls, %d hits, %d kills seen, %d Big Daddy console kills",
            g_stats.map.c_str(), g_stats.engagements, g_stats.engaged, g_stats.shots, g_stats.hits, g_stats.kills, g_stats.bdKills);
    g_stats = Stats{};
    g_stats.map = m;
    g_hp.clear();
    g_st = State{};
}

// One enemy hitting a player over and over (4-Recreation 14:03-14:04: Finnegan's icicles kept the
// guest frozen; god mode means it never ends): host, after 60 s of hits with no 10 s gap, console
// kill (an allowed obstacle cheat, logged). Any copy: a freeze that outlives the freezing hits by
// 8 s is cleared (the guest's frozen first-person hands stayed after the attacks stopped).
void LoopKillAndThaw(const LocalPlayer& p) {
    for (auto it = g_hits.begin(); it != g_hits.end();) {
        void* a = it->first;
        HitTrack& h = it->second;
        if (!Alive(a) || g_now - h.last > 30.f) {
            it = g_hits.erase(it);
            continue;
        }
        // Shift 19 (coordinator): no console kill of an attacker during an escort; god mode lets the players fight it.
        if (IsHost() && !IsEnemyReplica(a) && g_now - h.last < 10.f && h.last - h.first > 60.f && !AutopilotEscortActive()) {
            const bool ok = CombatKillPawn(a, "StandardBulletStimuliSet");
            Log("autocombat: CHEAT %s (%s) kept hitting player %d for %.0f s (%d hits, '%s'): console kill -> %d",
                ObjectName(a).c_str(), ClassName(a).c_str(), h.victim, h.last - h.first, h.n, h.set.c_str(), ok);
            it = g_hits.erase(it);
            continue;
        }
        ++it;
    }
    bool frozen = false;
    if (CallBool(p.pawn, L"IsFrozen", frozen) && frozen && g_now - g_freezeHitAt > 8.f) {
        CallVoid(p.pawn, L"ClearFrozen");
        bool still = false;
        CallBool(p.pawn, L"IsFrozen", still);
        Log("autocombat: frozen with no freezing hit for %.0f s: ClearFrozen -> still frozen %d", g_now - g_freezeHitAt, still);
    }
}

void LogThreats(const LocalPlayer& p) {
    static float at = -1e9f;
    if (!IsHost() || g_now - at < 20.f) return;
    std::string s;
    int n = 0;
    for (const Cand& c : g_cands)
        if (!c.victim.empty() && n++ < 8) {
            char buf[160];
            snprintf(buf, sizeof(buf), "%s%s->%s (%.0f uu from me)", s.empty() ? "" : ", ", ObjectName(c.a).c_str(), c.victim.c_str(), c.dist);
            s += buf;
        }
    if (s.empty()) return;
    at = g_now;
    Log("autocombat: threats: %s", s.c_str());
}
}  // namespace

std::map<void*, int> PlayerInventoryCounts(void* pawn) { return pawn ? InventoryCounts(pawn) : std::map<void*, int>{}; }

void AutoCombatLooted() {
    if (!g_emptyAt.empty()) Log("autocombat: looted something: empty-gun memory cleared (%u)", static_cast<unsigned>(g_emptyAt.size()));
    g_emptyAt.clear();
}
bool TraceClear(void* pawn, const FVector& from, const FVector& to, void* target) {
    return TraceWorks(pawn) == 1 && Visible(pawn, from, to, target);
}
bool AutoCombatDamaging(void* a, float window) {
    auto it = g_hp.find(a);
    return it != g_hp.end() && g_now - it->second.droppedAt < window;
}
bool AutoCombatDamagingAny(float window) {
    for (const auto& kv : g_hp)
        if (g_now - kv.second.droppedAt < window) return true;
    return false;
}
void AutoCombatWant(void* pawn, float secs) {
    if (pawn) g_wanted[pawn] = g_now + secs;
}
bool AutoCombatNoGunAmmo(const LocalPlayer& p) { return p.pawn && NoGunAmmo(p.pawn); }
// 2026-12-23 (1-Medical IceBlockage before Incinerate): true for 60 s after meltable ice blocked this player's route
// while it had no Incinerate; the autopilot then goes for the level's Incinerate pickup first.
void AutoCombatSetAtlasSafe(bool on) { g_atlasSafe = on; }
bool AutoCombatAtlasSafe() { return g_atlasSafe; }
bool AutoCombatNeedsIncinerate() { return g_now - g_needIncinerateAt < 60.f; }
void AutoCombatResupplyTrip() { g_tripAt = g_now; }
bool AutoCombatIsPlayersFriend(void* a) {
    if (!a) return false;
    // Shift 14: unhacked turrets/cameras/bots report IsPlayersFriend true on the host (seen with bIsHacked 0 on
    // 5-Hephaestus Deck5 turrets), so their hits on puppets were dropped and the bots never fought them. A
    // hackable machine is the players' friend only when it is hacked.
    const int hacked = GetBoolProp(a, "bIsHacked");
    if (hacked >= 0) return hacked == 1 || WorldHackedSeen(a);
    // Shift 14 (6-Resi 21:55-21:57, user: a hostile security bot shooting the co-op bots): SecurityBot has no
    // bIsHacked, and alarm-summoned bots read IsPlayersFriend true. A security bot is a friend only when it started
    // pre-hacked or a hack of it was seen on some copy.
    if (IsA(a, "SecurityBot")) return GetBoolProp(a, "StartPreHacked") == 1 || WorldHackedSeen(a);
    bool f = false;
    return CallBool(a, L"IsPlayersFriend", f) && f;
}
// No round for any bullet gun (pistol, machine gun, shotgun, crossbow): splash weapons alone are no use by the sister.
bool AutoCombatNoBulletAmmo(const LocalPlayer& p) {
    if (!p.pawn) return false;
    for (void* w : Holdables(p.pawn)) {
        const WeaponInfo* i = InfoOf(ClassName(w));
        if (!i || i == &kWrench || SplashWeapon(ClassName(w))) continue;
        if (HasAmmo(p.pawn, w) && (Clip(w) > 0 || Reserve(p.pawn, w))) return false;
    }
    return true;
}
bool AutoCombatAmmoLow(const LocalPlayer& p) {
    if (!p.pawn) return false;
    int guns = 0, dry = 0;
    for (void* w : Holdables(p.pawn)) {
        const WeaponInfo* i = InfoOf(ClassName(w));
        if (!i || i == &kWrench) continue;
        ++guns;
        if (!HasAmmo(p.pawn, w) || (Clip(w) <= 0 && !Reserve(p.pawn, w))) ++dry;
    }
    return guns == 0 || dry * 2 >= guns;  // half or more of the guns are empty
}

void AutoCombatNoteHit(void* attacker, int victim, const char* set) {
    if (!attacker) return;
    HitTrack& h = g_hits[attacker];
    if (g_now - h.last > 10.f) {
        h.first = g_now;
        h.n = 0;
    }
    h.last = g_now;
    ++h.n;
    h.victim = victim;
    h.set = set ? set : "";
    if (victim < 0 && set && (strstr(set, "Icicle") || strstr(set, "Freez") || strstr(set, "Winter") || strstr(set, "Ice")))
        g_freezeHitAt = g_now;
}

void AutoCombatLoadSettings() {
    {
        static bool reg = false;
        if (!reg) RegisterMsgHandler(kMsgIceMelt, &OnIceMelt), reg = true;
        g_meltOn = GetPrivateProfileIntW(L"Autopilot", L"MeltIce", 1, ConfigPath().c_str()) != 0;
    }
    const std::wstring ini = ConfigPath();
    g_enabled = GetPrivateProfileIntW(L"Coop", L"AutopilotCombat", 0, ini.c_str()) != 0;
    Log("autocombat: setting AutopilotCombat=%d", g_enabled);
}
bool AutoCombatEnabled() { return g_enabled; }

float g_holdOffUntil = 0.f;
// Shift 20 (7-BossFight 04:29:41): drawing a gun 3 s into the Fontaine drain (the player holds the harvesting
// needle in him for Atlas.AdamDrainDuration, 4 s) broke it off; the drain counted but no phase passed.
// While draining: no weapon change, no shot, even under fire.
float g_drainUntil = 0.f;
void AutoCombatDrainHold(float secs) {
    g_drainUntil = g_now + secs;
    Log("autocombat: holding the drain for %.0f s (no weapon, no shot)", secs);
}
void AutoCombatHoldOff(float secs, const char* why) {
    g_holdOffUntil = g_now + secs;
    Log("autocombat: standing down for %.0f s: %s", secs, why);
}

namespace {
// ---- ice melting (user 2026-12-22, Medical: "make a bot actually use the fire plasmid to melt it") -------------------
// Meltable ice: a visible ReactiveActor named/labelled Ice (IceBlockage, IceMeltable_*, IceBulge*, TWIICE). A bot whose
// route runs into it (within 450 uu) or whose line to its target is blocked by it walks into Incinerate range with a
// clear line, casts Incinerate at it until it is gone (EVE hypo, else a logged CHEAT refill), then back to the gun. The
// caster tells everyone (message 94): each copy melts its own copy of that ice (the same Incineration damage).
std::string LabelOfActor(void* a) { return GetNameProp(a, "Label"); }
bool MeltableIce(void* a) {
    if (!a || !ClassOf(a) || !IsA(a, "ReactiveActor") || IsA(a, "Pawn")) return false;
    if (GetBoolProp(a, "bDeleteMe") == 1 || GetBoolProp(a, "bHidden") == 1) return false;
    const std::string n = ObjectName(a), l = LabelOfActor(a), c = ClassName(a);
    auto has = [](const std::string& h) { return h.find("Ice") != std::string::npos || h.find("ICE") != std::string::npos; };
    return has(n) || has(l) || has(c);
}
bool IceGone(void* a) {
    if (!a || !ClassOf(a) || GetBoolProp(a, "bDeleteMe") == 1 || GetBoolProp(a, "bHidden") == 1) return true;
    const float hp = FProp(a, "Health", 1.f);
    return hp <= 0.f;
}
void* g_iceHint = nullptr;
float g_iceHintAt = -1e9f;
void NoteIceBlocking(void* ice) {
    g_iceHint = ice;
    g_iceHintAt = g_now;
}
struct MeltTask {
    void* ice = nullptr;
    std::string path, why;
    float since = 0.f, castAt = -1e9f, equipAt = -1e9f, logAt = -1e9f;
    bool equipped = false, aim = false;
    int casts = 0;
} g_melt;
std::map<void*, float> g_meltSkip;
std::vector<void*> g_iceList;
float g_iceScanAt = -1e9f;
void* IncinerateAbility(void* pawn) {
    for (void* a : Abilities(pawn))
        if (ObjectName(a).find("Incineration") != std::string::npos) return a;
    return nullptr;
}
FVector IceCenter(void* ice) {
    FVector c = Loc(ice);
    c.Z += 30.f;
    return c;
}
void* NearestIce(const LocalPlayer& p, float r) {
    if (g_now - g_iceScanAt > 3.f) {
        g_iceScanAt = g_now;
        g_iceList.clear();
        for (void* a : FindObjectsOfClass("ReactiveActor", "", 4000))
            if (Level(a) == Level(p.pawn) && MeltableIce(a)) g_iceList.push_back(a);
    }
    void* best = nullptr;
    float bd = r;
    int bestRank = 9;
    for (void* a : g_iceList) {
        if (!MeltableIce(a)) continue;
        auto sk = g_meltSkip.find(a);
        if (sk != g_meltSkip.end() && g_now < sk->second) continue;
        const float d = Dist(Loc(a), p.location);
        if (d > r) continue;
        // The blockage itself first (it takes the damage); the bulge meshes only melt with it.
        const int rank = LabelOfActor(a).find("Block") != std::string::npos ? 0 : FProp(a, "Health", -1.f) > 0.f ? 1 : 2;
        if (rank < bestRank || (rank == bestRank && d < bd)) best = a, bd = d, bestRank = rank;
    }
    return best;
}
void EndMelt(const LocalPlayer& p, const char* how) {
    if (!g_melt.ice) return;
    Log("autocombat: melt: %s %s after %.1f s, %d Incinerate casts", ObjectName(g_melt.ice).c_str(), how, g_now - g_melt.since, g_melt.casts);
    if (g_melt.equipped) {
        const bool ok = CallVoid(p.pawn, L"SwitchToWeapons");
        Log("autocombat: melt: back to the gun (SwitchToWeapons -> %d)", ok);
    }
    g_melt = MeltTask{};
}
void BroadcastIceMelt(void* ice, const std::string& path) {
    // Neighbours (the bulge meshes of the same blockage) go with it.
    if (!IsNetActive()) return;
    std::string payload = CurrentMapName();
    payload.push_back('\0');
    payload += path;
    SendMsg(kMsgIceMelt, payload.data(), payload.size(), kToAll, true);
    Log("autocombat: melt: told the others that %s melted", path.c_str());
    (void)ice;
}
void OnIceMelt(uint8_t from, const uint8_t* pl, size_t n) {
    const std::string all(reinterpret_cast<const char*>(pl), n);
    const size_t z = all.find('\0');
    if (z == std::string::npos) return;
    const std::string map = all.substr(0, z), path = all.substr(z + 1);
    if (map != CurrentMapName()) return;
    void* ice = ResolvePath(path);
    LocalPlayer p = ReadLocalPlayer();
    if (!ice || !p.pawn || !MeltableIce(ice)) {
        Log("autocombat: melt: player %u melted %s: %s here", from, path.c_str(), ice ? "already gone" : "not found");
        return;
    }
    std::string r;
    for (int i = 0; i < 3 && !IceGone(ice); ++i) r = AutopilotDamageActor(ice, "IncinerationStimuliSet", 4.f);
    if (!IceGone(ice)) {
        ActorSetCollision(ice, false, false);
        uint32_t hidden = 1;
        CallFunction(ice, L"SetHidden", &hidden, sizeof(hidden));
    }
    Log("autocombat: melt: player %u melted %s: melted here too (%s)%s", from, path.c_str(), r.c_str(), IceGone(ice) ? "" : ", hidden");
}
bool StartMelt(const LocalPlayer& p, void* ice, const char* why) {
    if (!ice || g_melt.ice) return false;
    auto sk = g_meltSkip.find(ice);
    if (sk != g_meltSkip.end() && g_now < sk->second) return false;
    if (!IncinerateAbility(p.pawn)) {
        static float said = -1e9f;
        if (g_now - said > 60.f) Log("autocombat: melt: %s blocks (%s) but there is no Incinerate", ObjectName(ice).c_str(), why), said = g_now;
        g_meltSkip[ice] = g_now + 30.f;
        g_needIncinerateAt = g_now;
        return false;
    }
    if (g_st.target) DropTarget(p, "melting ice in the way");
    Cease(p);
    g_melt = MeltTask{};
    g_melt.ice = ice;
    g_melt.path = ObjectPath(ice);
    g_melt.why = why;
    g_melt.since = g_now;
    Log("autocombat: melt: %s (%s, label '%s') at %.0f uu: %s", ObjectName(ice).c_str(), ClassName(ice).c_str(), LabelOfActor(ice).c_str(),
        Dist(Loc(ice), p.location), why);
    return true;
}
// True: the melt task owns this frame (movement in o).
bool MeltTick(const LocalPlayer& p, CombatOrder& o) {
    if (!g_melt.ice) {
        static float lookAt = -1e9f;
        if (g_now - lookAt < 1.f) return false;
        lookAt = g_now;
        if (g_iceHint && g_now - g_iceHintAt < 1.5f && MeltableIce(g_iceHint) && Dist(Loc(g_iceHint), p.location) < 2500.f)
            StartMelt(p, g_iceHint, "it blocks the line to the target");
        else if (void* nearIce = NearestIce(p, 450.f))
            StartMelt(p, nearIce, "it blocks the route (within 450 uu)");
        if (!g_melt.ice) return false;
    }
    void* ice = g_melt.ice;
    if (IceGone(ice)) {
        BroadcastIceMelt(ice, g_melt.path);
        for (void* a : g_iceList)  // the bulge meshes of the same blockage
            if (a != ice && ClassOf(a) && Dist(Loc(a), Loc(ice)) < 200.f) g_meltSkip[a] = g_now + 600.f;
        EndMelt(p, "melted");
        return false;
    }
    if (g_now - g_melt.since > 40.f) {
        g_meltSkip[ice] = g_now + 60.f;
        EndMelt(p, "NOT melted (gave up after 40 s; skipped 60 s)");
        return false;
    }
    o.engaged = true;
    const FVector c = IceCenter(ice), eye = Eye(p);
    const float d = Dist(c, eye);
    const bool los = Visible(p.pawn, eye, c, ice);
    if (d > 700.f || !los) {
        g_melt.aim = false;
        o.move = true;
        o.path = true;
        o.moveTo = Loc(ice);
        if (g_now - g_melt.logAt > 5.f) {
            g_melt.logAt = g_now;
            Log("autocombat: melt: walking into range of %s (%.0f uu, line %s)", ObjectName(ice).c_str(), d, los ? "clear" : "blocked");
        }
        return true;
    }
    if (d < 200.f) {  // too close to aim at it: one step back
        FVector away{eye.X - c.X, eye.Y - c.Y, 0.f};
        const float l = sqrtf(away.X * away.X + away.Y * away.Y);
        if (l > 1.f) {
            o.move = true;
            o.path = false;
            o.moveTo = FVector{p.location.X + away.X / l * 250.f, p.location.Y + away.Y / l * 250.f, p.location.Z};
        }
    }
    g_melt.aim = true;
    if (!g_melt.equipped) {
        const bool ok = EquipAbility(p.pawn, IncinerateAbility(p.pawn));
        g_melt.equipped = true;
        g_melt.equipAt = g_now;
        Log("autocombat: melt: Incinerate in hand (EVE %.0f) -> %d", Eve(p.pawn), ok);
    }
    if (Eve(p.pawn) < 15.f && !UseEveHypo(p) && Eve(p.pawn) < 15.f) {
        const int off = FindPropertyOffset(p.pawn, "BioAmmo");
        if (off >= 0) {
            const float before = Eve(p.pawn), full = 100.f;
            uint32_t bits = 0;
            memcpy(&bits, &full, 4);
            SafeWriteU32(reinterpret_cast<uint8_t*>(p.pawn) + off, bits);
            Log("autocombat: melt: CHEAT (logged): EVE %.0f -> %.0f to melt %s (no EVE hypo)", before, Eve(p.pawn), ObjectName(ice).c_str());
        }
    }
    return true;
}
// Aim at the ice (eased like target aim) and cast once per 1.2 s when on it.
void MeltAim(const LocalPlayer& p, float dt) {
    const FVector eye = Eye(p), tp = IceCenter(g_melt.ice);
    const float dx = tp.X - eye.X, dy = tp.Y - eye.Y, dz = tp.Z - eye.Z;
    const float d2 = sqrtf(dx * dx + dy * dy);
    const int32_t wantYaw = static_cast<int32_t>(atan2f(dy, dx) * kR2U) & 0xFFFF;
    const int32_t wantPitch = static_cast<int32_t>(atan2f(dz, d2 > 1.f ? d2 : 1.f) * kR2U) & 0xFFFF;
    FRotator cur{};
    const int off = FindPropertyOffset(p.controller, "Rotation");
    if (off < 0 || !Rd(U(p.controller) + off, cur)) return;
    auto delta = [](int32_t want, int32_t have) {
        int32_t dd = (want - have) & 0xFFFF;
        if (dd >= 32768) dd -= 65536;
        return dd;
    };
    const float k = std::min(1.f, 12.f * (dt > 0.1f ? 0.1f : dt));
    const int32_t dyaw = delta(wantYaw, cur.Yaw), dpitch = delta(wantPitch, cur.Pitch);
    FRotator r{(cur.Pitch + static_cast<int32_t>(dpitch * k)) & 0xFFFF, (cur.Yaw + static_cast<int32_t>(dyaw * k)) & 0xFFFF, 0};
    SetViewRotation(r);
    SetActorRotation(p.pawn, FRotator{0, r.Yaw, 0});
    const float errDeg = sqrtf(static_cast<float>(delta(wantYaw, r.Yaw)) * delta(wantYaw, r.Yaw) +
                               static_cast<float>(delta(wantPitch, r.Pitch)) * delta(wantPitch, r.Pitch)) * 360.f / 65536.f;
    if (errDeg < 4.f && g_now - g_melt.equipAt > 0.9f && g_now - g_melt.castAt > 1.2f && Eve(p.pawn) >= 10.f) {
        CastPress(p.pawn);
        g_melt.castAt = g_now;
        ++g_melt.casts;
        if (g_melt.casts <= 3 || g_melt.casts % 5 == 0)
            Log("autocombat: melt: Incinerate cast #%d at %s (%.0f uu, EVE %.0f)", g_melt.casts, ObjectName(g_melt.ice).c_str(), Dist(tp, eye), Eve(p.pawn));
    }
}
// ---- shock before a hack (2026-12-25, coordinator: escort hacks the game's way) ----------------------------------
// Turret.CanBeHackedNow refuses a turret whose attack target is this player unless it IsShocked() or IsFrozen(). A
// player shocks it with Electro Bolt (or freezes it with Winter Blast) and hacks it while it is stunned. The autopilot
// asks for that (AutoCombatShock); this walks into range with a clear line, aims, casts until the turret reads shocked
// or frozen (or 15 s), then goes back to the gun.
struct ShockTask {
    void* target = nullptr;
    void* ability = nullptr;
    std::string why;
    float since = 0.f, castAt = -1e9f, equipAt = -1e9f, logAt = -1e9f;
    bool equipped = false, aim = false;
    int casts = 0;
} g_shock;
void* StunAbility(void* pawn) {
    void* best = nullptr;
    int rank = 9;
    for (void* a : Abilities(pawn)) {
        const std::string n = ObjectName(a);
        const int r = n.find("ElectricBolt") != std::string::npos ? 0
                      : (n.find("Freez") != std::string::npos || n.find("Winter") != std::string::npos || n.find("IceBlast") != std::string::npos) ? 1 : 9;
        if (r < rank) rank = r, best = a;
    }
    return best;
}
bool Stunned(void* t) {
    bool s = false, f = false;
    CallBool(t, L"IsShocked", s);
    CallBool(t, L"IsFrozen", f);
    return s || f;
}
FVector ShockCenter(void* t) {
    FVector c = Loc(t);
    return c;
}
void EndShock(const LocalPlayer& p, const char* how) {
    if (!g_shock.target) return;
    Log("autocombat: shock: %s %s after %.1f s, %d casts of %s", ObjectName(g_shock.target).c_str(), how, g_now - g_shock.since, g_shock.casts,
        g_shock.ability ? ObjectName(g_shock.ability).c_str() : "?");
    if (g_shock.equipped && p.pawn) {
        const bool ok = CallVoid(p.pawn, L"SwitchToWeapons");
        Log("autocombat: shock: back to the gun (SwitchToWeapons -> %d)", ok);
    }
    g_shock = ShockTask{};
}
bool ShockTick(const LocalPlayer& p, CombatOrder& o) {
    if (!g_shock.target) return false;
    void* t = g_shock.target;
    if (!ClassOf(t) || FProp(t, "Health", 0.f) <= 0.f) {
        EndShock(p, "is gone");
        return false;
    }
    if (Stunned(t)) {
        EndShock(p, "is stunned (shocked or frozen)");
        return false;
    }
    if (g_now - g_shock.since > 15.f) {
        EndShock(p, "NOT stunned (gave up after 15 s)");
        return false;
    }
    o.engaged = true;
    const FVector c = ShockCenter(t), eye = Eye(p);
    const float d = Dist(c, eye);
    const bool los = Visible(p.pawn, eye, c, t);
    if (d > 900.f || !los) {
        g_shock.aim = false;
        o.move = true;
        o.path = true;
        o.moveTo = Loc(t);
        if (g_now - g_shock.logAt > 5.f) {
            g_shock.logAt = g_now;
            Log("autocombat: shock: walking into range of %s (%.0f uu, line %s)", ObjectName(t).c_str(), d, los ? "clear" : "blocked");
        }
        return true;
    }
    g_shock.aim = true;
    if (!g_shock.equipped) {
        const bool ok = EquipAbility(p.pawn, g_shock.ability);
        g_shock.equipped = true;
        g_shock.equipAt = g_now;
        Log("autocombat: shock: %s in hand for %s (EVE %.0f) -> %d", ObjectName(g_shock.ability).c_str(), ObjectName(t).c_str(), Eve(p.pawn), ok);
    }
    if (Eve(p.pawn) < 15.f) UseEveHypo(p);
    return true;
}
void ShockAim(const LocalPlayer& p, float dt) {
    const FVector eye = Eye(p), tp = ShockCenter(g_shock.target);
    const float dx = tp.X - eye.X, dy = tp.Y - eye.Y, dz = tp.Z - eye.Z;
    const float d2 = sqrtf(dx * dx + dy * dy);
    const int32_t wantYaw = static_cast<int32_t>(atan2f(dy, dx) * kR2U) & 0xFFFF;
    const int32_t wantPitch = static_cast<int32_t>(atan2f(dz, d2 > 1.f ? d2 : 1.f) * kR2U) & 0xFFFF;
    FRotator cur{};
    const int off = FindPropertyOffset(p.controller, "Rotation");
    if (off < 0 || !Rd(U(p.controller) + off, cur)) return;
    auto delta = [](int32_t want, int32_t have) {
        int32_t dd = (want - have) & 0xFFFF;
        if (dd >= 32768) dd -= 65536;
        return dd;
    };
    const float k = std::min(1.f, 12.f * (dt > 0.1f ? 0.1f : dt));
    const int32_t dyaw = delta(wantYaw, cur.Yaw), dpitch = delta(wantPitch, cur.Pitch);
    FRotator r{(cur.Pitch + static_cast<int32_t>(dpitch * k)) & 0xFFFF, (cur.Yaw + static_cast<int32_t>(dyaw * k)) & 0xFFFF, 0};
    SetViewRotation(r);
    SetActorRotation(p.pawn, FRotator{0, r.Yaw, 0});
    const float errDeg = sqrtf(static_cast<float>(delta(wantYaw, r.Yaw)) * delta(wantYaw, r.Yaw) +
                               static_cast<float>(delta(wantPitch, r.Pitch)) * delta(wantPitch, r.Pitch)) * 360.f / 65536.f;
    if (errDeg < 4.f && g_now - g_shock.equipAt > 0.9f && g_now - g_shock.castAt > 1.5f && Eve(p.pawn) >= 10.f) {
        CastPress(p.pawn);
        g_shock.castAt = g_now;
        ++g_shock.casts;
        Log("autocombat: shock: %s cast #%d at %s (%.0f uu, EVE %.0f)", ObjectName(g_shock.ability).c_str(), g_shock.casts,
            ObjectName(g_shock.target).c_str(), Dist(tp, eye), Eve(p.pawn));
    }
}
}  // namespace

namespace {
// ---- plasmid-vs-player test (user 2026-12-22: "confirm that objects tossed with telekinesis can still do damage and
// all plasmids work against players"). !autocombat plasmidtest <ability part> <player id> [casts]: equips that plasmid,
// aims at the player's body and casts (Telekinesis: grabs the nearest loose physics prop within 1500 uu, then throws it
// at the body). The hits, statuses and kills are logged by pvp.cpp on both sides. !autocombat hold on|off: no
// fighting (bystanders and victims stand still during the test).
bool g_hold = false;
struct PlasmidTest {
    bool on = false;
    std::string ab;
    int victim = -1, casts = 3, done = 0, stage = 0;
    float next = 0.f, since = 0.f, equipAt = -1e9f, endAt = -1.f;
    void* prop = nullptr;
    bool equipped = false;
    std::string actor;  // 2026-12-24 TK parity: a non-player victim (enemy actor name), when set
    // "assist" (test, logged CHEAT): right after a Telekinesis throw the thrown prop is placed 150 uu in front of the
    // victim and sent at it (2500 uu/s), so the hit itself (the game's own collision damage) is certain.
    bool assist = false;
    float assistAt = -1.f;
    // 2026-12-25 cast-at-target aid: "near:<class part>" = the nearest live non-player pawn of that class (resolved every
    // tick, so a replica on a guest works too); " feet" aims at its feet (Cyclone Trap); a plasmid this player does not
    // have is put in its last slot first (logged CHEAT).
    std::string nearPart;
    bool feet = false;
    bool gave = false;
    float close = 0.f;  // " close=<uu>": before each cast, a target farther than this -> the caster is moved to that
                        // distance from it on the line between them (logged CHEAT; travel only, e.g. Sonic Boom range)
} g_pt;
void* AbilityNamed(void* pawn, const std::string& part) {
    for (void* a : Abilities(pawn))
        if (ContainsNoCase(ObjectName(a), part)) return a;
    // Not in AvailableAbilities (6-Resi save: only 3 listed while 7 are equipped): any ability object of this player.
    for (void* a : FindObjectsOfClass("Object", "Ability", 20000))
        if (a && ContainsNoCase(ObjectName(a), part) && ObjectName(a).find("Default__") == std::string::npos &&
            (GetObjectProp(a, "Player") == pawn || GetObjectProp(a, "PawnOwner") == pawn)) {
            Log("autocombat: ability %s (%s) found outside AvailableAbilities", ObjectName(a).c_str(), ClassName(a).c_str());
            return a;
        }
    return nullptr;
}
void* PtBody() {
    if (!g_pt.nearPart.empty()) {
        LocalPlayer me = ReadLocalPlayer();
        void* best = nullptr;
        float bd = 3000.f;
        for (auto& [d, a] : FindNearestActors("Pawn", me.location, 200))
            if (d < bd && a && a != me.pawn && PuppetOwnerOf(a) < 0 && !IsA(a, "ShockPlayer") && Alive(a) &&
                ContainsNoCase(ClassName(a), g_pt.nearPart))
                best = a, bd = d;
        return best;
    }
    if (!g_pt.actor.empty()) {
        for (void* a : FindObjectsOfClass("Pawn", "", 4000))
            if (a && GetBoolProp(a, "bDeleteMe") != 1 && _stricmp(ObjectName(a).c_str(), g_pt.actor.c_str()) == 0)
                return g_atlasSafe && IsA(a, "Atlas") ? nullptr : a;
        return nullptr;
    }
    for (auto& [id, b] : PuppetBodies())
        if (id == g_pt.victim && b) return b;
    return nullptr;
}
void* LooseProp(const LocalPlayer& p) {
    void* best = nullptr;
    float bd = 1500.f;
    for (auto& [d, a] : FindNearestActors("Actor", p.location, 400)) {
        if (d > bd || !a || a == p.pawn || IsA(a, "Pawn") || GetBoolProp(a, "bHidden") == 1 || GetBoolProp(a, "bDeleteMe") == 1) continue;
        const int off = FindPropertyOffset(a, "Physics");
        uint32_t ph = 0;
        if (off < 0 || !SafeReadU32(reinterpret_cast<uint8_t*>(a) + off, ph) || (ph & 0xFF) != 1) continue;  // PHYS_Havok
        if (!Visible(p.pawn, Eye(p), Loc(a), a)) continue;
        best = a, bd = d;
    }
    return best;
}
void EndPlasmidTest(const LocalPlayer& p, const char* how) {
    Log("autocombat: plasmidtest: %s on player %d: %s (%d casts, %.1f s)", g_pt.ab.c_str(), g_pt.victim, how, g_pt.done, g_now - g_pt.since);
    if (g_pt.equipped) CallVoid(p.pawn, L"SwitchToWeapons");
    g_pt = PlasmidTest{};
}
FVector g_ptAim{};
bool g_ptAimOn = false;
void PlasmidTestAssist(const LocalPlayer& p) {
    if (g_pt.assistAt < 0.f || g_now < g_pt.assistAt) return;
    g_pt.assistAt = -1.f;
    bool thrown = false;
    void* prop = TkPropOwned(&thrown);
    void* body = PtBody();
    if (!prop || !body) {
        Log("autocombat: plasmidtest: assist: %s", !prop ? "no prop held/thrown by Telekinesis" : "no victim");
        return;
    }
    const FVector t = AimPoint(body), e = Eye(p);
    FVector d{t.X - e.X, t.Y - e.Y, t.Z - e.Z};
    const float len = sqrtf(d.X * d.X + d.Y * d.Y + d.Z * d.Z);
    if (len < 1.f) return;
    d = FVector{d.X / len, d.Y / len, d.Z / len};
    const FVector at{t.X - d.X * 150.f, t.Y - d.Y * 150.f, t.Z - d.Z * 150.f};
    const bool moved = MoveActorTo(prop, at, true);
    uint8_t parms[32] = {};
    const FVector v{d.X * 2500.f, d.Y * 2500.f, d.Z * 2500.f};
    memcpy(parms, &v, sizeof(v));
    const int vsz = FunctionParmsSize(prop, L"HavokSetLinearVelocity");
    const bool vel = vsz >= static_cast<int>(sizeof(FVector)) && vsz <= 32 && CallFunction(prop, L"HavokSetLinearVelocity", parms, static_cast<size_t>(vsz));
    Log("autocombat: plasmidtest: CHEAT (logged) assist: thrown %d %s placed 150 uu before %s and sent at it (move %d, velocity %d)",
        thrown, ObjectName(prop).c_str(), ObjectName(body).c_str(), moved, vel);
}
// "!autocombat fireat <actor> <weapon> [ammo part] [shots]": test CHEAT (logged). Equips that weapon (and ammo), aims
// the view at the actor and pulls the trigger once every 1.8 s, n times: a real shot of the player's weapon, for the
// sync rows the auto-fighter's own choices never stage (3-Market host RPG, Shift 42).
struct FireAt { bool on = false; std::string who, weapon, ammo; int left = 0; float nextAt = 0.f, pulledAt = -1.f, startAt = 0.f; } g_fa;
void FireAtTick(const LocalPlayer& p) {
    static void* t = nullptr;
    static std::string s_who;
    if (s_who != g_fa.who || !t || !ActorLive(t)) {
        s_who = g_fa.who;
        t = nullptr;
        for (void* a : FindObjectsOfClass("Actor", g_fa.who.c_str(), 64))
            if (ObjectName(a) == g_fa.who && Level(a) == Level(p.pawn)) { t = a; break; }
    }
    if (!t || g_fa.left <= 0 || g_now - g_fa.startAt > 40.f) {
        Cease(p);
        Log("autocombat: fireat: done (%s)", !t ? "target gone" : g_fa.left <= 0 ? "all shots fired" : "40 s");
        g_fa.on = false;
        return;
    }
    void* w = GetObjectProp(p.pawn, "ActiveHoldable");
    if (!w || ClassName(w) != g_fa.weapon) {
        static float s_eqAt = -100.f;
        if (g_now - s_eqAt > 2.f) {
            s_eqAt = g_now;
            std::string have;
            int ok = -1;
            void* pend = GetObjectProp(p.pawn, "PendingHoldable");
            for (void* h : Holdables(p.pawn)) {
                have += " " + ClassName(h);
                if (ClassName(h) == g_fa.weapon && ok < 0) ok = Equip(p.pawn, h);
            }
            if (ok < 0) {  // not among the holdables: by class name (the weapon the loadout gave)
                FNameValue n{};
                const std::wstring wc(g_fa.weapon.begin(), g_fa.weapon.end());
                const int size = FunctionParmsSize(p.pawn, L"EquipHoldableByClassName");
                if (LookupName(wc.c_str(), n) && size >= 8 && size <= 32) {
                    uint8_t parms[32] = {};
                    memcpy(parms, &n, sizeof(n));
                    ok = CallFunction(p.pawn, L"EquipHoldableByClassName", parms, static_cast<size_t>(size)) ? 2 : 0;
                }
            }
            Log("autocombat: fireat: in hand %s, pending %s; equip %s -> %d (holdables:%s)", w ? ClassName(w).c_str() : "none",
                pend ? ClassName(pend).c_str() : "none", g_fa.weapon.c_str(), ok, have.c_str());
        }
        return;
    }
    if (!g_fa.ammo.empty()) {
        static float s_ammoAt = -100.f;
        for (void* am : AmmoTypes(w))
            if (ObjectName(am).find(g_fa.ammo) != std::string::npos && HasAmmoType(p.pawn, am) &&
                GetObjectProp(w, "CurrentAmmoSelection") != am && g_now - s_ammoAt > 3.f) {
                s_ammoAt = g_now;
                const int size = FunctionParmsSize(w, L"SelectAmmo");
                uint8_t parms[16] = {};
                memcpy(parms, &am, 4);
                const bool ok = size >= 4 && size <= 16 && CallFunction(w, L"SelectAmmo", parms, static_cast<size_t>(size));
                Log("autocombat: fireat: SelectAmmo(%s) -> %d, reload -> %d", ObjectName(am).c_str(), ok, ReloadWeapon(p, w, "fireat"));
                g_fa.nextAt = g_now + 2.5f;
                return;
            }
    }
    const FVector e = Eye(p), c = AimPoint(t);
    const float dx = c.X - e.X, dy = c.Y - e.Y, dz = c.Z - e.Z;
    FRotator r{};
    r.Yaw = static_cast<int32_t>(atan2f(dy, dx) * 32768.f / 3.14159265f) & 0xFFFF;
    r.Pitch = static_cast<int32_t>(atan2f(dz, sqrtf(dx * dx + dy * dy)) * 32768.f / 3.14159265f) & 0xFFFF;
    SetViewRotation(r);
    SetActorRotation(p.pawn, FRotator{0, r.Yaw, 0});
    if (g_st.firing && g_now - g_fa.pulledAt > 0.15f) {
        Cease(p);
        g_fa.nextAt = g_now + 1.8f;
    } else if (!g_st.firing && g_now >= g_fa.nextAt) {
        g_fa.pulledAt = g_now;
        const bool ok = Begin(p);
        --g_fa.left;
        Log("autocombat: fireat: CHEAT (test) %s pulled at %s (%.0f uu, hp %.0f, clip %d) -> %d; %d left", g_fa.weapon.c_str(),
            ObjectName(t).c_str(), Dist(e, c), FProp(t, "Health", -1.f), Clip(w), ok, g_fa.left);
    }
}
void PlasmidTestTick(const LocalPlayer& p, CombatOrder& o) {
    o.engaged = true;
    PlasmidTestAssist(p);
    g_ptAimOn = false;
    if (g_st.target) DropTarget(p, "plasmid test");
    void* body = PtBody();
    void* ab = AbilityNamed(p.pawn, g_pt.ab);
    if (!ab && !g_pt.gave) {  // not equipped: put the ability class in the last slot (logged CHEAT, test aid)
        g_pt.gave = true;
        void* cls = nullptr;
        for (void* c : FindObjectsOfClass("Class", g_pt.ab.c_str(), 64)) {
            const std::string n = ObjectName(c);
            if (ContainsNoCase(n, g_pt.ab) && n.size() > 7 && n.compare(n.size() - 7, 7, "Ability") == 0 &&
                (!cls || n.size() < ObjectName(cls).size()))
                cls = c;
        }
        const int off = FindPropertyOffset(p.pawn, "AvailableAbilities");
        struct Arr { uintptr_t data; int32_t num, max; } arr{};
        bool done = false;
        if (cls && off >= 0 && Rd(U(p.pawn) + off, arr) && arr.num > 0 && arr.num <= 16) {
            *reinterpret_cast<uintptr_t*>(arr.data + (arr.num - 1) * 4) = reinterpret_cast<uintptr_t>(cls);
            done = true;
        }
        Log("autocombat: plasmidtest: CHEAT (logged) %s not equipped: class %s put in slot %d -> %d", g_pt.ab.c_str(),
            cls ? ObjectName(cls).c_str() : "not found", arr.num - 1, done);
        ab = AbilityNamed(p.pawn, g_pt.ab);
    }
    if (!body || !ab) {
        std::string have;
        for (void* a : Abilities(p.pawn)) have += ObjectName(a) + " ";
        EndPlasmidTest(p, !body ? "no body of that player here" : ("not equipped; have: " + have).c_str());
        return;
    }
    if (!g_pt.equipped) {
        const bool ok = EquipAbility(p.pawn, ab);
        g_pt.equipped = true;
        g_pt.equipAt = g_now;
        Log("autocombat: plasmidtest: %s in hand -> %d (EVE %.0f), victim player %d at %.0f uu", ObjectName(ab).c_str(), ok, Eve(p.pawn),
            g_pt.victim, Dist(Loc(body), p.location));
    }
    if (Eve(p.pawn) < 60.f && !UseEveHypo(p) && Eve(p.pawn) < 60.f) {
        const int off = FindPropertyOffset(p.pawn, "BioAmmo");
        const float full = 100.f;
        uint32_t bits = 0;
        memcpy(&bits, &full, 4);
        if (off >= 0 && SafeWriteU32(reinterpret_cast<uint8_t*>(p.pawn) + off, bits))
            Log("autocombat: plasmidtest: CHEAT (logged): EVE refilled to 100 for the test");
    }
    if (g_pt.endAt > 0.f) {
        if (g_now >= g_pt.endAt) EndPlasmidTest(p, "done");
        return;
    }
    static float s_closeAt = -1e9f;
    if (g_pt.close > 0.f && g_now - s_closeAt > 2.f) {
        const FVector b = Loc(body);
        const float d = Dist(b, p.location);
        if (d > g_pt.close + 150.f) {
            s_closeAt = g_now;
            g_pt.equipAt = g_now - 0.5f;  // re-aim before the cast
            const FVector at{b.X + (p.location.X - b.X) * g_pt.close / d, b.Y + (p.location.Y - b.Y) * g_pt.close / d,
                             b.Z + (p.location.Z - b.Z) * g_pt.close / d + 20.f};
            const bool ok = MoveActorTo(p.pawn, at, false);
            Log("autocombat: plasmidtest: CHEAT (logged, travel) moved %.0f -> %.0f uu from %s: %d", d, g_pt.close, ObjectName(body).c_str(), ok);
        }
    }
    const bool tk = ContainsNoCase(g_pt.ab, "Telekinesis");
    if (tk && g_pt.stage == 0) {  // grab a prop
        if (!g_pt.prop || GetBoolProp(g_pt.prop, "bDeleteMe") == 1) g_pt.prop = LooseProp(p);
        if (!g_pt.prop) {
            EndPlasmidTest(p, "no loose physics prop in sight within 1500 uu");
            return;
        }
        g_ptAim = Loc(g_pt.prop);
    } else {
        g_ptAim = AimPoint(body);
        if (g_pt.feet) g_ptAim = Loc(body), g_ptAim.Z -= FProp(body, "CollisionHeight", 40.f) * 0.9f;
    }
    g_ptAimOn = true;
}
void PlasmidTestAim(const LocalPlayer& p, float dt) {
    if (!g_ptAimOn) return;
    const FVector eye = Eye(p), tp = g_ptAim;
    const float dx = tp.X - eye.X, dy = tp.Y - eye.Y, dz = tp.Z - eye.Z;
    const float d2 = sqrtf(dx * dx + dy * dy);
    const int32_t wantYaw = static_cast<int32_t>(atan2f(dy, dx) * kR2U) & 0xFFFF;
    const int32_t wantPitch = static_cast<int32_t>(atan2f(dz, d2 > 1.f ? d2 : 1.f) * kR2U) & 0xFFFF;
    FRotator cur{};
    const int off = FindPropertyOffset(p.controller, "Rotation");
    if (off < 0 || !Rd(U(p.controller) + off, cur)) return;
    auto delta = [](int32_t want, int32_t have) {
        int32_t dd = (want - have) & 0xFFFF;
        if (dd >= 32768) dd -= 65536;
        return dd;
    };
    const float k = std::min(1.f, 12.f * (dt > 0.1f ? 0.1f : dt));
    FRotator r{(cur.Pitch + static_cast<int32_t>(delta(wantPitch, cur.Pitch) * k)) & 0xFFFF,
               (cur.Yaw + static_cast<int32_t>(delta(wantYaw, cur.Yaw) * k)) & 0xFFFF, 0};
    SetViewRotation(r);
    SetActorRotation(p.pawn, FRotator{0, r.Yaw, 0});
    const float err = sqrtf(static_cast<float>(delta(wantYaw, r.Yaw)) * delta(wantYaw, r.Yaw) +
                            static_cast<float>(delta(wantPitch, r.Pitch)) * delta(wantPitch, r.Pitch)) * 360.f / 65536.f;
    if (err > 3.f || g_now - g_pt.equipAt < 1.f || g_now < g_pt.next) return;
    const bool tk = ContainsNoCase(g_pt.ab, "Telekinesis");
    CastPress(p.pawn);
    if (tk && g_pt.stage == 0) {
        Log("autocombat: plasmidtest: Telekinesis grab %s (%s) at %.0f uu", ObjectName(g_pt.prop).c_str(), ClassName(g_pt.prop).c_str(), Dist(tp, eye));
        g_pt.stage = 1;
        g_pt.next = g_now + 1.6f;
        return;
    }
    if (tk && g_pt.assist) g_pt.assistAt = g_now + 0.15f;  // after the throw has started
    ++g_pt.done;
    {
        void* b = PtBody();
        Log("autocombat: plasmidtest: %s cast #%d at %s (%s, player %d, %.0f uu, hp %.0f, EVE %.0f)", g_pt.ab.c_str(), g_pt.done,
            b ? ObjectName(b).c_str() : "?", b ? ClassName(b).c_str() : "-", g_pt.victim, Dist(tp, eye), b ? FProp(b, "Health", -1.f) : -1.f,
            Eve(p.pawn));
    }
    g_pt.stage = 0;
    g_pt.prop = nullptr;
    const bool slow = ContainsNoCase(g_pt.ab, "Incinerat") || ContainsNoCase(g_pt.ab, "Icicle");
    g_pt.next = g_now + (slow ? 3.5f : 2.0f);
    if (g_pt.done >= g_pt.casts) g_pt.endAt = g_now + 5.f;
}
}  // namespace

CombatOrder AutoCombatTick(const LocalPlayer& p, float dt, bool allowed) {
    PERF_SCOPE("autocombat");
    g_now += dt;
    CombatOrder o;
    if (!p.pawn || !p.controller) return o;
    g_selfLoc = p.location;
    StatsForMap();
    CheckReload(p);
    if (p.pawn) CastReleaseIfDue(p.pawn);
    if (p.pawn) AmmoStarvationTopUp(p);
    if (!allowed) {
        Cease(p);
        return o;
    }
    if (g_now < g_drainUntil) {
        if (g_st.target) DropTarget(p, "draining Fontaine");
        return o;
    }
    if (p.pawn) {
        const float hp = FProp(p.pawn, "Health", 0.f);
        if (g_selfHp > 0.f && hp < g_selfHp - 0.5f) g_hurtAt = g_now;
        g_selfHp = hp;
    }
    if (g_fa.on) {
        o.engaged = true;
        FireAtTick(p);
        return o;
    }
    if (g_pt.on) {
        PlasmidTestTick(p, o);
        return o;
    }
    if (g_hold) {
        if (g_st.target) DropTarget(p, "hold (test)");
        Cease(p);
        o.engaged = true;  // stand still: no route, no fight
        return o;
    }
    if (g_meltOn) {
        PERF_SCOPE("ac.melt");
        if (MeltTick(p, o)) return o;
    }
    if (g_shock.target && ShockTick(p, o)) return o;
    // Shift 20 (7-BossFight 04:45:15, 04:46:34): the host fought security bots while Fontaine sat in his chair for his
    // ~12 s drain window and missed it. On the host, while he is in the chair (and has ADAM left), no fighting: the
    // autopilot walks to his drain marker.
    if (IsHost()) {
        static float at = -10.f;
        static bool inChair = false;
        if (g_now - at > 0.5f) {
            at = g_now;
            bool was = inChair;
            inChair = false;
            for (void* a : FindObjectsOfClass("Atlas", "", 8))
                if (Level(a) == Level(p.pawn) && Alive(a) && AtlasInChair(a) && FProp(a, "AdamPercentage", 0.f) > 0.f) inChair = true;
            if (inChair != was) Log("autocombat: Fontaine %s his chair: %s", inChair ? "is in" : "has left", inChair ? "standing down for the drain" : "fighting again");
        }
        // atlassafe (test aid): he is never drained, so no stand-down either (7-BossFight staged host fights, Shift 40)
        if (inChair && !g_atlasSafe) {
            if (g_st.target) DropTarget(p, "Fontaine is in his chair: drain first");
            return o;
        }
    }
    EnsureWeapon(p);
    if (g_now < g_holdOffUntil) {
        // Shift 15 (22:13, 6-Resi): the guest stood down ("the leader is over 1500 uu away: following") while
        // two security bots shot it for over a minute, 0 trigger pulls. Something hitting me in the last 2 s
        // ends the stand-down: fight back.
        bool underFire = false;
        for (auto& h : g_hits)
            if (h.second.victim == -1 && g_now - h.second.last < 2.f && h.second.n >= 3) underFire = true;
        if (underFire) {
            g_holdOffUntil = 0.f;
            Log("autocombat: stand-down ended: under fire");
        } else {
            if (g_st.target) DropTarget(p, "route released (combat stalled)");
            return o;
        }
    }
    if (!g_enabled) {
        if (g_st.target) DropTarget(p, "combat off");
        return o;
    }
    if (g_now - g_scanAt >= 0.5f) {
        g_scanAt = g_now;
        Scan(p);
        LogThreats(p);
        LoopKillAndThaw(p);
    }
    if (g_now < g_st.cooldownUntil) {
        if (g_st.target) DropTarget(p, "cool-down");
        return o;
    }
    // Current target still good?
    void* t = g_st.target;
    if (t) {
        const char* why = nullptr;
        if (ClassOf(t) != g_st.targetCls || GetBoolProp(t, "bDeleteMe") == 1 || FProp(t, "Health", 0.f) <= 0.f) {
            why = "dead";
            ++g_stats.kills;
        } else {
            const bool prot = IsA(t, "Protector");
            auto ht = g_hits.find(t);
            if (Sees(p, t) || (ht != g_hits.end() && g_now - ht->second.last < 6.f)) g_st.seenAt = g_now;
            if (g_now - g_st.seenAt > 3.f) why = "out of sight 3 s";
            else if (g_now - (std::max)(g_st.fireLosAt, g_st.since) > 10.f) why = "out of sight: no line of sight to fire for 10 s";
            else if (Dist(Loc(t), p.location) > 3000.f) why = "too far";
            else if (ClassName(t).find("SecurityBot") != std::string::npos && EscortSister(p) && Dist(Loc(t), Loc(EscortSister(p))) < 150.f)
                why = "out of sight: security bot by the escorted sister (explodes on death)";
            else if (prot && IsHost() && g_now - g_st.since > 60.f) {
                const bool ok = CombatKillPawn(t, "StandardBulletStimuliSet");
                ++g_stats.bdKills;
                Log("autocombat: CHEAT Big Daddy %s not beaten in 60 s: console kill -> %d", ObjectName(t).c_str(), ok);
                why = "console kill";
            } else if (g_now - g_st.since > (prot ? 75.f : 30.f)) why = "timeout";
            else if (!prot && g_st.shots >= 3 && g_st.hits == 0 && g_now - g_st.since > 4.f &&
                     g_now - (std::max)(g_hp[t].droppedAt, g_st.since) > 4.f)
                why = "no line of sight: 4 s of fire, 0 hits (set aside 20 s)";  // Shift 15: un-hittable through floors
            else if (!prot && g_now - g_st.since > 12.f && g_now - (std::max)(g_hp[t].droppedAt, g_st.since) > 12.f)
                why = "no damage in 12 s (probably no line of sight)";
        }
        if (why) {
            // Shift 9: dropped for no damage / out of sight, it was picked again at once (guest 17:53, the same
            // thug every 12 s, 0 hits). Skip it for 20 s unless it is hitting us.
            if (strncmp(why, "no damage", 9) == 0 || strncmp(why, "out of sight", 12) == 0) g_meleeSkip[t] = g_now + 20.f;
            if (strncmp(why, "out of sight", 12) == 0 || strncmp(why, "no line of sight", 16) == 0) g_losSkip[t] = g_now + 20.f;
            // 19:32:24 SpawnedRangedAggressorSMG8 (attacking, 3000-4000 uu) was picked and dropped "too far" every frame.
            if (strcmp(why, "too far") == 0) g_losSkip[t] = g_now + 10.f;
            DropTarget(p, why);
            t = nullptr;
        }
    }
    // Choose: attacking a player first, then nearest; keep the current one at least 2 s.
    // With no gun ammo, only targets in wrench reach (500 uu) or attacking us: 15:06 the host chased Cobb
    // on his balcony 1,545 uu away with the wrench and never moved (loot for ammo comes first then).
    void* bestGun = ChooseWeapon(p, 900.f);
    const bool gunless = !bestGun || ClassName(bestGun) == "Wrench";
    {
        static float invAt = -1e9f;
        if (g_now - invAt > 60.f || (gunless && !g_cands.empty() && g_now - invAt > 10.f)) {
            invAt = g_now;
            LogInventory(p.pawn, gunless ? "no gun ammo" : "every 60 s");
        }
    }
    const Cand* best = nullptr;
    // Shift 19 (coordinator): with an escorted sister in this level, enemies within 800 uu of her come first,
    // the closest to her first.
    static void* peg = nullptr;
    static float pegAt = -1e9f;
    if (g_now - pegAt > 1.f) {
        pegAt = g_now;
        peg = nullptr;
        for (void* g : FindObjectsOfClass("SpawnedPlayerEscortedGatherer", "", 16))
            if (Level(g) == Level(p.pawn) && Alive(g) && !RepIsSuppressed(g)) peg = g;
    }
    auto herD = [&](void* a) { return peg && Alive(peg) ? Dist(Loc(a), Loc(peg)) : 1e9f; };
    // User rule (22:14): "run to the next objective if the only threat is a flying security bot and all they have
    // is a wrench". No gun with ammo and no attack plasmid with EVE: a flying security bot, or a turret/camera over
    // 150 uu up, is out of reach. It is set aside and the route runs on at full speed.
    const bool noMeans = gunless && !(AttackAbility(p.pawn) && Eve(p.pawn) >= 15.f);
    auto outOfReach = [&](void* a) {
        const std::string cn = ClassName(a);
        if (cn.find("SecurityBot") != std::string::npos) return true;
        return (cn.find("Turret") != std::string::npos || cn.find("Camera") != std::string::npos) && Loc(a).Z - p.location.Z > 150.f;
    };
    bool skippedNoMeans = false;
    if (t && noMeans && outOfReach(t)) {
        DropTarget(p, "no means (wrench only)");
        t = nullptr;
    }
    for (const Cand& c : g_cands) {
        if (!Alive(c.a)) continue;
        // Shift 15: the candidate list is from the last scan; a target dropped for no line of sight since then was
        // picked again at once (22:22:56 Molotov4: dropped "out of sight", re-targeted the same frame).
        {
            auto ls = g_losSkip.find(c.a);
            if (ls != g_losSkip.end() && ls->second > g_now && Dist(Loc(c.a), p.location) > 300.f) continue;
        }
        if (noMeans && outOfReach(c.a)) {
            static std::map<void*, float> said;
            if (g_now - said[c.a] > 30.f) {
                said[c.a] = g_now;
                Log("autocombat: no means vs %s (%s, wrench only): running to the objective", ObjectName(c.a).c_str(),
                    ClassName(c.a).find("SecurityBot") != std::string::npos ? "flying" : "out of melee reach");
            }
            skippedNoMeans = true;
            continue;
        }
        // Never a Big Daddy with the wrench (17:00 5-Hephaestus: both players swung at a Bouncer Elite).
        if (gunless && c.protector && !(AttackAbility(p.pawn) && Eve(p.pawn) >= 15.f)) {
            Reject(c.a, c.dist, "Big Daddy and no gun ammo or EVE: no melee on a Big Daddy");
            continue;
        }
        if (Wanted(c.a)) {  // a story-item holder comes first
            best = &c;
            break;
        }
        // Shift 20 (coordinator; 7-Gauntlet EscortPart4Mid sends OutsideAtriumTurret at her, 03:28 it killed her):
        // during an escort a turret within 2000 uu of her with a line to her comes first.
        if (peg && Alive(peg) && ClassName(c.a).find("Turret") != std::string::npos && herD(c.a) < 2000.f &&
            Visible(p.pawn, FVector{Loc(peg).X, Loc(peg).Y, Loc(peg).Z + 40.f}, Loc(c.a), c.a)) {
            static std::map<void*, float> said;
            if (g_now - said[c.a] > 30.f) {
                said[c.a] = g_now;
                Log("autocombat: %s has a line to the escorted sister (%.0f uu from her): first", ObjectName(c.a).c_str(), herD(c.a));
            }
            best = &c;
            break;
        }
        if (gunless && c.dist > 500.f && !c.attacking && herD(c.a) >= 800.f) {  // shift 19: her attackers are walked to
            Reject(c.a, c.dist, "no gun ammo: too far for the wrench");
            continue;
        }
        const float hd = herD(c.a), bhd = best ? herD(best->a) : 1e9f;
        // Shift 19 (coordinator): a security bot explodes when it dies (02:40:53 one killed the sister): not shot
        // within 350 uu of her.
        // Shift 20 (coordinator): a blast costs her about 12 hp of 672 (03:14-03:17, 8 bots killed around her), so
        // only 150 uu now.
        if (hd < 150.f && ClassName(c.a).find("SecurityBot") != std::string::npos) {
            Reject(c.a, c.dist, "security bot within 150 uu of the escorted sister (explodes on death)");
            continue;
        }
        if (hd < 800.f || bhd < 800.f) {
            if (!best || hd < bhd) best = &c;
            continue;
        }
        if (!best || (c.attacking && !best->attacking) || (c.attacking == best->attacking && c.dist < best->dist)) best = &c;
    }
    if (best && best->a != t) {
        bool switchOk = !t || g_now - g_st.since > 2.f;
        if (t && switchOk) {
            // Only for a clearly better one: an attacker over a non-attacker, or much closer.
            bool curAtt = false;
            float curD = Dist(Loc(t), p.location);
            for (const Cand& c : g_cands)
                if (c.a == t) curAtt = c.attacking;
            switchOk = (best->attacking && !curAtt) || best->dist < curD * 0.5f || (herD(best->a) < 800.f && herD(best->a) < herD(t) * 0.7f);
        }
        if (switchOk) {
            if (t) DropTarget(p, "a better target");
            g_st.target = best->a;
            g_st.targetCls = ClassOf(best->a);
            g_st.since = g_st.seenAt = g_now;
            g_st.shots = 0;
            if (g_st.engagedSince < 0.f) {
                g_st.engagedSince = g_now;
                ++g_stats.engagements;
            }
            Log("autocombat: target %s (%s, '%s', %.0f hp, %.0f uu%s%s)", ObjectName(best->a).c_str(), ClassName(best->a).c_str(),
                GetNameProp(best->a, "Label").c_str(), FProp(best->a, "Health", 0.f), best->dist,
                best->attacking ? ", attacking " : "", best->victim.c_str());
            t = best->a;
        }
    }
    if (!t) {
        o.run = skippedNoMeans;
        if (g_st.engagedSince >= 0.f) {
            Log("autocombat: back to the route after %.0f s of combat", g_now - g_st.engagedSince);
            g_st.engagedSince = -1e9f;
        }
        Cease(p);
        if (g_pl.on) {
            g_pl.on = false;
            Log("autocombat: plasmid off (out of combat, %d casts): SwitchToWeapons -> %d", g_pl.casts, CallVoid(p.pawn, L"SwitchToWeapons"));
        }
        // Out of combat: top up the weapon in hand when its clip is under half (of the fullest seen).
        void* w = GetObjectProp(p.pawn, "ActiveHoldable");
        if (w && g_now - g_st.reloadAt > 5.f && !GetObjectProp(p.pawn, "PendingHoldable") && GetBoolProp(w, "UsesAmmunition") == 1) {
            const int c = Clip(w), mx = g_clipMax[ClassName(w)];
            // The chemical thrower feeds from its tank (its "clip" equals the reserve): never topped up.
            if (ClassName(w) != "ChemicalThrower" && (c <= 0 || (mx > 1 && c * 2 < mx)) && (Reserve(p.pawn, w) || OtherAmmoWithRounds(p.pawn, w))) {
                g_st.reloadAt = g_now;
                ReloadWeapon(p, w, "out of combat, clip low");
            }
        }
        return o;
    }
    g_stats.engaged += dt;
    // A long fight without end (respawning enemies, a target we cannot hit): let the route go on.
    if (g_now - g_st.engagedSince > 120.f) {
        Log("autocombat: 120 s of combat in a row: 20 s cool-down so the route can go on");
        g_st.cooldownUntil = g_now + 20.f;
        g_st.engagedSince = -1e9f;
        DropTarget(p, "fight too long");
        return o;
    }
    o.engaged = true;
    const float d = Dist(Loc(t), p.location);
    // Weapon.
    // Sticky choice (14:13: Crossbow <-> Pistol every 2 s at 1,800 uu, 2 pulls in 30 s): keep the
    // weapon in hand while it has ammo and suits the range; switch only when it is empty, for the
    // wrench under 250 uu / back to a gun over 500 uu, or when the target is far past its range.
    // At least 7 s on a weapon (an empty one excepted), never during a switch or a reload.
    void* cur = GetObjectProp(p.pawn, "ActiveHoldable");
    const char* why = nullptr;
    void* want = nullptr;
    const bool busy = GetObjectProp(p.pawn, "PendingHoldable") || g_now - g_st.reloadAt < 2.5f || g_now - g_st.equipAt < 1.5f;
    if (!busy) {
        const std::string cc = cur ? ClassName(cur) : "";
        const WeaponInfo* ci = cur ? InfoOf(cc) : nullptr;
        const bool held = g_now - g_st.equipAt >= 7.f;
        const bool isWrench = cc == "Wrench";
        if (ci && !isWrench) SwitchAmmoIfEmpty(p.pawn, cur);
        if (!g_preferAmmo.empty() && cc == g_preferWeapon && g_now - g_preferAmmoAt > 3.f) {
            // the preferred ammo type: SelectAmmo (the ammo-switch key's way), then a reload loads it
            for (void* am : AmmoTypes(cur))
                if (ObjectName(am).find(g_preferAmmo) != std::string::npos && HasAmmoType(p.pawn, am) &&
                    GetObjectProp(cur, "CurrentAmmoSelection") != am) {
                    g_preferAmmoAt = g_now;
                    bool ok = false;
                    const int size = FunctionParmsSize(cur, L"SelectAmmo");
                    if (size >= 4 && size <= 16) {
                        uint8_t parms[16] = {};
                        memcpy(parms, &am, 4);
                        ok = CallFunction(cur, L"SelectAmmo", parms, static_cast<size_t>(size));
                    }
                    const bool rl = ReloadWeapon(p, cur, "test: preferred ammo");
                    g_st.reloadAt = g_now;
                    Log("autocombat: test prefer: %s SelectAmmo(%s) -> %d, reload -> %d", cc.c_str(), ObjectName(am).c_str(), ok, rl);
                    break;
                }
        }
        auto em = g_emptyAt.find(cc);
        const bool empty = ci && !isWrench && (!HasAmmo(p.pawn, cur) || (em != g_emptyAt.end() && g_now - em->second < 60.f));
        if (empty) g_emptyAt[cc] = em != g_emptyAt.end() && g_now - em->second < 60.f ? em->second : g_now;
        void* gun = isWrench ? ChooseWeapon(p, d, t) : nullptr;
        if (!cur || !ci) why = "no usable weapon in hand";
        else if (empty) why = "out of ammo";
        else if (!g_preferWeapon.empty() && cc != g_preferWeapon && held) {
            void* pw = ChooseWeapon(p, d, t);
            if (pw && ClassName(pw) == g_preferWeapon) why = "test: preferred weapon";
        }
        else if (!isWrench && d < 150.f && WeakTarget(t) && held) why = "weak target under 150 uu";
        // 2026-12-25 (7-Gauntlet escort, no cheats): Wrench <-> GrenadeLauncher every 1.5 s as the sister moved by the
        // target, never firing, and a ceiling crawler drained her. A splash gun waits 8 s after a switch away for her.
        else if (isWrench && gun && ClassName(gun) != "Wrench" && (d > 200.f || !WeakTarget(t)) &&
                 !(SplashWeapon(ClassName(gun)) && g_now - g_splashSisterAt < 8.f))
            why = "a gun has ammo";
        else if (!isWrench && d > ci->range * 1.4f && held) why = "target far past this weapon's range";
        else if (SplashWeapon(cc) && SplashNearSister(p, t, cc)) why = "splash weapon: the escorted sister is near the target", g_splashSisterAt = g_now;
        if (why) {
            want = ChooseWeapon(p, d, t);
            if (want == cur) want = nullptr;
            // Out of range only: switch only to one that actually reaches.
            if (want && why[0] == 't' && why[7] == 'f') {
                const WeaponInfo* wi = InfoOf(ClassName(want));
                if (!wi || wi->range < d) want = nullptr;
            }
        }
    }
    // Plasmid fallback (shift 9): no gun with ammo and a target the wrench should not take on (a Big Daddy,
    // or anything not weak or not close): Electro Bolt / Incinerate while EVE lasts.
    if (!busy || g_pl.on) {
        void* ab = AttackAbility(p.pawn);
        void* gunNow = ChooseWeapon(p, d, t);
        const bool gunHasAmmo = gunNow && ClassName(gunNow) != "Wrench";
        // Shift 19: a plasmid cast holds with the escorted sister near the target, so the wrench does that job.
        const bool wrenchJob = (WeakTarget(t) && !IsA(t, "Protector") && d < 300.f) || SplashNearSister(p, t);
        float eve = Eve(p.pawn);
        if (ab && !gunHasAmmo && !wrenchJob && eve < 15.f && d < 1500.f && UseEveHypo(p)) eve = Eve(p.pawn);
        if (!g_pl.on && ab && !busy && !gunHasAmmo && !wrenchJob && eve >= 15.f && d < 1500.f) {
            Cease(p);
            const bool ok = EquipAbility(p.pawn, ab);
            g_pl.on = ok;
            g_st.equipAt = g_now;
            want = nullptr;
            Log("autocombat: no gun ammo for %s (%.0f uu, %.0f hp): plasmid %s (EVE %.0f) -> %d", ObjectName(t).c_str(), d,
                FProp(t, "Health", 0.f), ObjectName(ab).c_str(), eve, ok);
        } else if (g_pl.on && (gunHasAmmo || eve < 8.f || wrenchJob || !ab)) {
            g_pl.on = false;
            g_st.equipAt = g_now;
            const bool ok = CallVoid(p.pawn, L"SwitchToWeapons");
            Log("autocombat: plasmid off (%s, EVE %.0f, %d casts): SwitchToWeapons -> %d", gunHasAmmo ? "a gun has ammo" : eve < 8.f ? "EVE low" : wrenchJob ? "weak target close" : "no attack plasmid",
                eve, g_pl.casts, ok);
        }
        if (g_pl.on) want = nullptr;
    }
    if (want) {
        g_st.equipAt = g_now;
        Cease(p);
        const bool ok = Equip(p.pawn, want);
        Log("autocombat: weapon %s -> %s (%.0f uu): %s -> %d", cur ? ClassName(cur).c_str() : "none", ClassName(want).c_str(), d, why, ok);
        static float invAt = -1e9f;
        if (g_now - invAt > 10.f) {
            invAt = g_now;
            LogInventory(p.pawn, "weapon change");
        }
    }
    g_st.melee = cur && ClassName(cur) == "Wrench" && !g_pl.on;
    // Shift 10: never stand holding fire. No line of sight to fire for 2 s: walk the nav path towards the target
    // to get one; after 8 s of that, drop it (20 s LOS skip) and the route goes on.
    if (!g_st.melee) {
        const float noLos = g_now - (std::max)(g_st.fireLosAt, g_st.since);
        if (noLos > 2.f && !FireLos(p, t)) {
            if (noLos > 10.f) {
                g_losSkip[t] = g_now + 20.f;
                g_meleeSkip[t] = g_now + 20.f;
                DropTarget(p, "no line of sight: moved towards it 8 s without getting one");
                o.engaged = false;
                return o;
            }
            o.move = true;
            o.path = true;
            o.moveTo = Loc(t);
            // Never path onto an opponent. Range test 2026-12-22: stopping 400 uu short made every first shot land at
            // ~390 uu (avg 399, pistol band 600-1500): stop at the weapon band's near edge instead.
            if (PvpFight()) {
                float lo = 600.f, hi = 1500.f;
                WeaponBand(cur, lo, hi);
                o.moveTo = StopShort(p.location, Loc(t), lo + 50.f);
            }
        }
    }
    // PvP (user, 2026-12-22: "stacking on top of each other instead of shooting at range"): hold the weapon's range
    // band. In sight inside the band: strafe and keep firing; closer than the band: back off; farther: close in to the
    // middle of the band (a point short of the target, never its position).
    if (PvpFight() && !g_st.melee && !o.move) {
        float lo = 600.f, hi = 1500.f;
        WeaponBand(cur, lo, hi);
        const FVector tl = Loc(t);
        FVector away{p.location.X - tl.X, p.location.Y - tl.Y, 0.f};
        const float len = sqrtf(away.X * away.X + away.Y * away.Y);
        if (len > 1.f) away.X /= len, away.Y /= len;
        o.move = true;
        o.path = false;
        if (d < lo) {
            o.moveTo = FVector{p.location.X + away.X * 300.f, p.location.Y + away.Y * 300.f, p.location.Z};
        } else if (d > hi) {
            o.moveTo = StopShort(p.location, tl, 0.5f * (lo + hi));
            o.path = true;
        } else {
            // In the band. Stand and shoot unless dodging pays: strafe only while we are being hit (health dropped in
            // the last 1.5 s) or in the open up close; never with a precision weapon (crossbow, pistol/rifle past
            // 900 uu). Legs are committed (1-2 s, 150-250 uu, random), and a leg into a wall or off a ledge turns back.
            const std::string wc = cur ? ClassName(cur) : std::string();
            const bool precision = ContainsNoCase(wc, "Crossbow") || ((ContainsNoCase(wc, "Pistol") || ContainsNoCase(wc, "Rifle")) && d > 900.f);
            const bool hurt = g_now - g_hurtAt < 1.5f;
            const bool close = d < 750.f && !precision;
            const bool teamBlock = g_now - g_teamBlockAt < 0.8f;
            const bool wantStrafe = teamBlock || ((hurt || close) && !(precision && !hurt));
            if (!wantStrafe && !(g_st.strafing && g_now < g_st.strafeFlipAt - 0.6f)) {
                g_st.strafing = false;
                o.move = false;  // stand still and shoot
            } else {
                if (!g_st.strafing || g_now > g_st.strafeFlipAt) {
                    if (g_st.strafing) g_st.strafeSide = -g_st.strafeSide;
                    else if (rand() & 1) g_st.strafeSide = -g_st.strafeSide;
                    g_st.strafing = true;
                    g_st.strafeFlipAt = g_now + 1.f + static_cast<float>(rand() % 100) / 100.f;
                    g_st.strafeTo = 150.f + static_cast<float>(rand() % 100);
                    ++g_st.legs;
                }
                auto legEnd = [&](int side) {
                    return FVector{p.location.X - away.Y * g_st.strafeTo * side, p.location.Y + away.X * g_st.strafeTo * side, p.location.Z};
                };
                auto legOk = [&](const FVector& e) {
                    const float a[3] = {p.location.X, p.location.Y, p.location.Z}, b[3] = {e.X, e.Y, e.Z};
                    if (NativeFastTrace(p.pawn, b, a) == 0) return false;  // wall
                    const float lo[3] = {e.X, e.Y, e.Z - 160.f};
                    return NativeFastTrace(p.pawn, lo, b) == 0;            // floor under the leg's end (else: ledge)
                };
                FVector e = legEnd(g_st.strafeSide);
                if (!legOk(e)) {
                    ++g_st.legsBlocked;
                    g_st.strafeSide = -g_st.strafeSide;
                    e = legEnd(g_st.strafeSide);
                    if (!legOk(e)) {
                        g_st.strafing = false;
                        o.move = false;
                    }
                }
                if (g_st.strafing) o.moveTo = e;
            }
        }
    }
    if (g_st.melee && IsA(t, "Protector") && !want) {
        g_meleeSkip[t] = g_now + 15.f;
        DropTarget(p, "no melee on a Big Daddy");
        return o;
    }
    if (g_st.melee) {
        // 14:47: 18 swings, 0 hits at 110 uu on SpawnedMeleeThug7 behind a wall / on another level.
        // Swing only in plain reach; otherwise walk there by the path (A*), not straight at the wall.
        const float dz = fabsf(Loc(t).Z - p.location.Z);
        const int sc = SightCode(p, t);
        g_st.meleeClear = dz < 60.f && sc != 0;  // shift 9 (user: "they keep swinging at nothing"): same floor only
        if (d > 110.f || !g_st.meleeClear) {
            o.move = true;
            o.moveTo = Loc(t);
            o.path = !g_st.meleeClear || d > 400.f;
            // A chase that gets no closer in 5 s (ledge, balcony, no path): drop it for 15 s.
            static void* chaseT = nullptr;
            static float chaseAt = 0.f, chaseBest = 1e9f;
            if (chaseT != t || d < chaseBest - 60.f) {
                chaseT = t;
                chaseAt = g_now;
                chaseBest = d;
            } else if (g_now - chaseAt > 5.f) {
                g_meleeSkip[t] = g_now + 15.f;
                chaseT = nullptr;
                DropTarget(p, "melee chase got no closer in 5 s");
                o.move = false;
                return o;
            }
        }
        if (d < 120.f && g_st.meleeClear) {
            if (g_st.meleeSince < 0.f) {
                g_st.meleeSince = g_now;
                g_st.meleeHits0 = g_st.hits;
                g_st.meleeShots0 = g_st.shots;
            } else if (g_now - g_st.meleeSince > 3.f && g_st.hits == g_st.meleeHits0 && g_st.shots - g_st.meleeShots0 >= 3) {
                g_meleeSkip[t] = g_now + 10.f;
                DropTarget(p, "melee: 3 s of swings without a hit (wall or ledge in between)");
                g_st.meleeSince = -1.f;
                return o;
            }
        } else {
            g_st.meleeSince = -1.f;
        }
    }
    return o;
}

void AutoCombatAim(const LocalPlayer& p, float dt) {
    PERF_SCOPE("autocombat.aim");
    if (g_pt.on && p.controller) {
        PlasmidTestAim(p, dt);
        return;
    }
    if (g_melt.ice && g_melt.aim && p.controller) {
        MeltAim(p, dt);
        return;
    }
    if (g_shock.target && g_shock.aim && p.controller) {
        ShockAim(p, dt);
        return;
    }
    void* t = g_st.target;
    if (!t || !p.controller) return;
    const FVector eye = Eye(p);
    FVector tp = AimPoint(t);
    // Hits: the target lost health within 0.8 s of a trigger pull (or while the trigger is held).
    {
        const float hp = FProp(t, "Health", 0.f);
        if (g_st.lastHp >= 0.f && hp < g_st.lastHp - 0.5f && (g_st.firing || g_now - g_st.firedAt < 0.8f)) {
            ++g_st.hits;
            ++g_stats.hits;
            ++(g_st.strafing ? g_st.moveHits : g_st.stillHits);
        }
        g_st.lastHp = hp;
        // A remote player's body never loses health here (the damage goes to that player's copy): a PvP hit sent
        // to its owner counts as the hit (else the 4 s / 12 s no-damage rules drop a target we are hurting).
        static void* s_pvpT = nullptr;
        static int s_pvpSent = 0;
        if (const int owner = PuppetOwnerOf(t); owner >= 0) {
            const int sent = PvpHitsSentTo(static_cast<unsigned char>(owner));
            if (s_pvpT == t && sent > s_pvpSent) {
                g_st.hits += sent - s_pvpSent;
                (g_st.strafing ? g_st.moveHits : g_st.stillHits) += sent - s_pvpSent;
                g_stats.hits += sent - s_pvpSent;
                g_hp[t].droppedAt = g_now;
            }
            s_pvpT = t;
            s_pvpSent = sent;
        }
    }
    // Lead for slow projectiles (crossbow bolt, grenade): aim where the target will be.
    if (void* hw = GetObjectProp(p.pawn, "ActiveHoldable")) {
        const std::string hc = ClassName(hw);
        const float speed = hc == "Crossbow" ? 3000.f : hc == "GrenadeLauncher" ? 1400.f : 0.f;
        const int ov = FindPropertyOffset(t, "Velocity");
        FVector v{};
        if (speed > 0.f && ov >= 0 && Rd(U(t) + ov, v)) {
            const float tt = Dist(tp, eye) / speed;
            tp.X += v.X * tt;
            tp.Y += v.Y * tt;
        }
    }
    const float dx = tp.X - eye.X, dy = tp.Y - eye.Y, dz = tp.Z - eye.Z;
    const float d2 = sqrtf(dx * dx + dy * dy);
    const int32_t wantYaw = static_cast<int32_t>(atan2f(dy, dx) * kR2U) & 0xFFFF;
    const int32_t wantPitch = static_cast<int32_t>(atan2f(dz, d2 > 1.f ? d2 : 1.f) * kR2U) & 0xFFFF;
    FRotator cur{};
    const int off = FindPropertyOffset(p.controller, "Rotation");
    if (off < 0 || !Rd(U(p.controller) + off, cur)) return;
    auto delta = [](int32_t want, int32_t have) {
        int32_t dd = (want - have) & 0xFFFF;
        if (dd >= 32768) dd -= 65536;
        return dd;
    };
    const int32_t dyaw = delta(wantYaw, cur.Yaw), dpitch = delta(wantPitch, cur.Pitch);
    const float maxStep = 98304.f * (dt > 0.1f ? 0.1f : dt);  // 540 deg/s, like a quick mouse flick
    // Eased (12/s) and capped at 540 deg/s: no snapping onto a target (the user asked for smooth turns).
    const float k = std::min(1.f, 12.f * (dt > 0.1f ? 0.1f : dt));
    auto clampStep = [&](int32_t v) {
        float st = static_cast<float>(v) * k;
        if (fabsf(st) < 40.f) st = v < 0 ? std::max(static_cast<float>(v), -40.f) : std::min(static_cast<float>(v), 40.f);
        return static_cast<int32_t>(std::max(-maxStep, std::min(maxStep, st)));
    };
    FRotator r{(cur.Pitch + clampStep(dpitch)) & 0xFFFF, (cur.Yaw + clampStep(dyaw)) & 0xFFFF, 0};
    SetViewRotation(r);
    SetActorRotation(p.pawn, FRotator{0, r.Yaw, 0});
    // Fire when on target.
    const float errDeg = sqrtf(static_cast<float>(delta(wantYaw, r.Yaw)) * delta(wantYaw, r.Yaw) +
                               static_cast<float>(delta(wantPitch, r.Pitch)) * delta(wantPitch, r.Pitch)) * 360.f / 65536.f;
    // Plasmid hands: press fire (UseActiveAbility, released 0.25 s later) when on target, one cast per 1.2 s.
    if (g_pl.on) {
        Cease(p);
        if (!InWeaponHands(p.pawn) && errDeg < 5.f && g_now - g_pl.castAt > 1.2f && Eve(p.pawn) >= 8.f && FireLos(p, t) && !SisterNearShot(p, t)) {
            CastPress(p.pawn);
            g_st.firedAt = g_now;
            ++g_st.shots; NoteShotDist();
            ++g_stats.shots;
        }
        return;
    }
    void* w = GetObjectProp(p.pawn, "ActiveHoldable");
    const WeaponInfo* wi = w ? InfoOf(ClassName(w)) : nullptr;
    const float d = Dist(Loc(t), p.location);
    if (!wi || GetObjectProp(p.pawn, "PendingHoldable")) {
        Cease(p);
        return;
    }
    // Empty clip: reload (the R key) if there is ammo left; the weapon choice moves on otherwise.
    if (wi != &kWrench && GetBoolProp(w, "UsesAmmunition") != 0 && Clip(w) <= 0) {
        Cease(p);
        if (g_now - g_st.reloadAt > 3.5f && !g_rw.w) {  // after the last one was checked (CheckReload, 3 s)
            g_st.reloadAt = g_now;
            ReloadWeapon(p, w, "clip empty");
        }
        return;
    }
    if (wi == &kWrench && !g_st.meleeClear) {  // no swings into a wall
        Cease(p);
        return;
    }
    // Shift 9: swing only when it can land: within 120 uu and within 60 uu of height (swings at 140-420 uu hit air).
    if (wi == &kWrench && (d > 120.f || fabsf(Loc(t).Z - p.location.Z) > 60.f)) {
        Cease(p);
        return;
    }
    // Fire only on target: the cone narrows with range (12 deg point-blank .. 3 deg far).
    const float tol = d < 300.f ? 12.f : d < 700.f ? 6.f : d < 1400.f ? 4.f : 3.f;
    const bool onTarget = errDeg < tol && d <= wi->range * 1.15f;
    if (!onTarget) {
        Cease(p);
        return;
    }
    // Line of sight from the eye, now (not the selection-time sight): no pulls at walls, floors or ledges.
    if (!FireLos(p, t)) {
        Cease(p);
        if (g_now - g_st.losAvoidAt >= 0.5f) {
            g_st.losAvoidAt = g_now;
            if (++g_st.losAvoided == 1)
                Log("autocombat: holding fire at %s (%.0f uu, %s): no line of sight from the eye", ObjectName(t).c_str(), d, ClassName(w).c_str());
        }
        return;
    }
    g_st.fireLosAt = g_now;
    // Horde/TDM (user 2026-12-22, "spread out and not step on each other"): a teammate's body within 50 uu of the line
    // from the eye to the target, nearer than the target: no shot; strafe out of the line.
    {
        const FVector e = Eye(p), tp2 = AimPoint(t);
        const FVector ab{tp2.X - e.X, tp2.Y - e.Y, tp2.Z - e.Z};
        const float L2 = ab.X * ab.X + ab.Y * ab.Y + ab.Z * ab.Z;
        for (auto& [id, b] : PuppetBodies()) {
            if (!b || b == t || PvpEnemyBody(b) || L2 < 1.f) continue;
            const FVector c = AimPoint(b);
            const float u = ((c.X - e.X) * ab.X + (c.Y - e.Y) * ab.Y + (c.Z - e.Z) * ab.Z) / L2;
            // TDM 2026-12-22 (user: "the bots are shooting at each other again"): the friendly hits came with a
            // melee enemy on a teammate, the teammate at the far end of the line (u >= 0.98 was skipped) or just beside
            // the target. Now: the whole line up to a little past the target, 60 uu wide, and anyone within 90 uu
            // of the target.
            if (u <= 0.02f || u >= 1.1f) continue;
            const FVector q{e.X + ab.X * u, e.Y + ab.Y * u, e.Z + ab.Z * u};
            if (Dist(c, q) < 60.f || Dist(c, tp2) < 90.f) {
                Cease(p);
                g_teamBlockAt = g_now;
                static float said = -1e9f;
                if (g_now - said > 10.f) {
                    said = g_now;
                    Log("autocombat: holding fire at %s: teammate player %d is on the line (%.0f uu): sidestep", ObjectName(t).c_str(), id,
                        Dist(e, c));
                }
                return;
            }
        }
    }
    // Never hit a Little Sister (18:45 the host's chemical thrower hit SpawnedGatherer4 while fighting near her):
    // hold fire with one within 300 uu of the target or of the line from the eye to it (fire and splash).
    if (void* ls = SisterNearShot(p, t)) {
        Cease(p);
        static float logAt = -1e9f;
        if (g_now - logAt > 5.f) {
            logAt = g_now;
            void* hw = GetObjectProp(p.pawn, "ActiveHoldable");
            Log("autocombat: holding fire at %s: Little Sister %s on the shot line or by the target (in hand: %s, weapon hands %d)", ObjectName(t).c_str(),
                ObjectName(ls).c_str(), hw ? ClassName(hw).c_str() : "none", InWeaponHands(p.pawn));
        }
        return;
    }
    if (wi->tap <= 0.f) {  // automatic: hold the trigger
        // Held fire counts one pull per 0.5 s, so the hit rate means something (17:3x: "1 trigger pulls,
        // 24 hits (2400%)" with the chemical thrower).
        static float heldAt = -1e9f;
        if (!g_st.firing) {
            Begin(p);
            heldAt = g_now;
        } else if (g_now - heldAt >= 0.5f) {
            heldAt = g_now;
            ++g_st.shots; NoteShotDist();
            ++g_stats.shots;
        }
        return;
    }
    // Semi-automatic: pull and release.
    if (g_st.firing && g_now - g_st.firedAt > 0.08f) Cease(p);
    if (!g_st.firing && g_now - g_st.firedAt >= wi->tap) {
        g_st.firedAt = g_now;
        Begin(p);
    }
}

bool AutoCombatCommand(const char* line) {
    if (strncmp(line, "autocombat", 10) != 0) return false;
    const char* a = line + 10;
    while (*a == ' ') ++a;
    LocalPlayer p = ReadLocalPlayer();
    if (strcmp(a, "on") == 0 || strcmp(a, "off") == 0) {
        g_enabled = a[1] == 'n';
        ExecConsole(g_enabled ? L"EnableVision" : L"DisableVision");
        if (!g_enabled && p.controller) Cease(p);
        Log("autocombat: %s (%s)", g_enabled ? "ON" : "off", g_enabled ? "EnableVision" : "DisableVision");
    } else if (strncmp(a, "prefer ", 7) == 0) {
        char w[64] = {}, am[64] = {};
        sscanf_s(a + 7, "%63s %63s", w, static_cast<unsigned>(sizeof(w)), am, static_cast<unsigned>(sizeof(am)));
        g_preferWeapon = strcmp(w, "off") == 0 ? "" : w;
        g_preferAmmo = g_preferWeapon.empty() ? "" : am;
        g_preferAmmoAt = -1e9f;
        Log("autocombat: test prefer weapon '%s' ammo '%s'", g_preferWeapon.c_str(), g_preferAmmo.c_str());
    } else if (strncmp(a, "want ", 5) == 0) {
        // test aid (Shift 37): "want <actor name> [secs]": fight that pawn on purpose (a dormant turret or security
        // bot included; hacked machines are still left alone), the way the autopilot wants a Big Daddy
        char n[96] = {};
        float secs = 60.f;
        sscanf_s(a + 5, "%95s %f", n, static_cast<unsigned>(sizeof(n)), &secs);
        void* found = nullptr;
        for (void* x : FindObjectsOfClass("Pawn", "", 4000))
            if (x && GetBoolProp(x, "bDeleteMe") != 1 && _stricmp(ObjectName(x).c_str(), n) == 0) found = x;
        if (found && g_atlasSafe && IsA(found, "Atlas")) {
            Log("autocombat: want %s refused: atlassafe is on (Fontaine is never fought)", n);
            found = nullptr;
        }
        AutoCombatWant(found, secs);
        Log("autocombat: want %s for %.0f s -> %s", n, secs, found ? "marked" : "no such pawn here");
    } else if (strncmp(a, "hold ", 5) == 0) {
        g_hold = strcmp(a + 5, "on") == 0;
        Log("autocombat: hold %s (test: no fighting, no route)", g_hold ? "on" : "off");
    } else if (strncmp(a, "swapability ", 12) == 0 && p.pawn) {
        // test aid (2026-12-24, Telekinesis parity): "swapability <part of an equipped class> <ability class>" puts that
        // ability class in place of an equipped one in AvailableAbilities (in place, same array size). Logged CHEAT.
        char from[64] = {}, to[64] = {};
        if (sscanf_s(a + 12, "%63s %63s", from, static_cast<unsigned>(sizeof(from)), to, static_cast<unsigned>(sizeof(to))) == 2) {
            void* cls = nullptr;
            for (void* c : FindObjectsOfClass("Class", to, 64))
                if (_stricmp(ObjectName(c).c_str(), to) == 0) cls = c;
            const int off = FindPropertyOffset(p.pawn, "AvailableAbilities");
            struct Arr { uintptr_t data; int32_t num, max; } arr{};
            bool done = false;
            if (cls && off >= 0 && Rd(U(p.pawn) + off, arr) && arr.num > 0 && arr.num <= 16)
                for (int i = 0; i < arr.num && !done; ++i) {
                    uintptr_t c = 0;
                    // "#<n>": slot n itself, whatever it holds (the 9_54_11 test save's slot 3 pointer changed between
                    // ability classes on a guest: a stale class pointer, so no name matched)
                    const bool byIndex = from[0] == '#' && atoi(from + 1) == i;
                    if (Rd(arr.data + i * 4, c) && (byIndex || (c && ContainsNoCase(ObjectName(reinterpret_cast<void*>(c)), from)))) {
                        *reinterpret_cast<uintptr_t*>(arr.data + i * 4) = reinterpret_cast<uintptr_t>(cls);
                        done = true;
                    }
                }
            Log("autocombat: CHEAT swapability %s -> %s (class %s): %d", from, to, cls ? "found" : "not found", done);
        }
    } else if (strncmp(a, "plasmidtest ", 12) == 0) {
        char ab[64] = {}, who[96] = {};
        int v = -1, n = 3;
        if (sscanf_s(a + 12, "%63s %95s %d", ab, static_cast<unsigned>(sizeof(ab)), who, static_cast<unsigned>(sizeof(who)), &n) >= 2) {
            g_pt = PlasmidTest{};
            g_pt.on = true;
            g_pt.ab = ab;
            g_pt.assist = strstr(a, " assist") != nullptr;
            g_pt.feet = strstr(a, " feet") != nullptr;
            if (const char* c = strstr(a, " close=")) g_pt.close = static_cast<float>(atof(c + 7));
            if (who[0] >= '0' && who[0] <= '9') v = atoi(who);
            else if (!_strnicmp(who, "near:", 5)) g_pt.nearPart = who + 5;
            else g_pt.actor = who;  // an enemy by actor name (Telekinesis throw at a host-run enemy)
            g_pt.victim = v;
            g_pt.casts = n;
            g_pt.since = g_now;
            Log("autocombat: plasmidtest: %s x%d at %s%s", ab, n, who, g_pt.feet ? " (feet)" : "");
        } else {
            Log("autocombat: usage: !autocombat plasmidtest <ability part> <player id | actor name | near:<class part>> [casts] [feet] [assist]");
        }
    } else if (strncmp(a, "melt ", 5) == 0) {
        g_meltOn = strcmp(a + 5, "on") == 0;
        Log("autocombat: ice melting %s", g_meltOn ? "on" : "off");
    } else if (strcmp(a, "seeblock") == 0) {
        // Through-blocker test (user: shooting through the ice block in the hallway): straight lines through the middle of
        // every ice ReactiveActor and closed door of this level, 4 directions, +-250 uu: world-only FastTrace vs the
        // sight trace (with actors).
        LocalPlayer p = ReadLocalPlayer();
        if (p.pawn) {
            std::vector<std::pair<void*, std::string>> objs;
            for (void* o : FindObjectsOfClass("ReactiveActor", "", 2000))
                if (Level(o) == Level(p.pawn) && (ContainsNoCase(ObjectName(o), "ice") || ContainsNoCase(GetNameProp(o, "Label"), "ice")))
                    objs.push_back({o, "ice?"});
            int doors = 0;
            for (void* o : FindObjectsOfClass("ShockDoor", "", 2000))
                if (Level(o) == Level(p.pawn) && doors < 8) objs.push_back({o, "door"}), ++doors;
            for (auto& [o, kind] : objs) {
                FVector c = Loc(o);
                c.Z += 40.f;
                int worldBlocked = 0, sightBlocked = 0;
                std::string by;
                const float dirs[4][2] = {{1, 0}, {0, 1}, {0.707f, 0.707f}, {0.707f, -0.707f}};
                for (auto& d : dirs) {
                    const FVector a{c.X - d[0] * 250.f, c.Y - d[1] * 250.f, c.Z}, b{c.X + d[0] * 250.f, c.Y + d[1] * 250.f, c.Z};
                    if (NativeFastTrace(p.pawn, &b.X, &a.X) == 0) ++worldBlocked;
                    if (!Visible(p.pawn, a, b, nullptr)) {
                        ++sightBlocked;
                        void* h = nullptr;
                        float hl[3];
                        if (NativeLineCheck(p.pawn, &b.X, &a.X, kSightTraceFlags, &h, hl) == 0 && h && by.empty())
                            by = ObjectName(h) + " (" + ClassName(h) + ")";
                    }
                }
                Log("autocombat: seeblock: %s %s (%s, label '%s') at (%.0f, %.0f, %.0f): world-only FastTrace blocked %d/4, sight trace "
                    "blocked %d/4%s%s",
                    kind.c_str(), ObjectName(o).c_str(), ClassName(o).c_str(), GetNameProp(o, "Label").c_str(), c.X, c.Y, c.Z,
                    worldBlocked, sightBlocked, by.empty() ? "" : " by ", by.c_str());
            }
            Log("autocombat: seeblock: %u object(s) tested", static_cast<unsigned>(objs.size()));
        }
    } else if (strcmp(a, "seetest") == 0) {
        // Sight test (coordinator: verify no shots through walls/floors): from the eye to every player body.
        LocalPlayer p = ReadLocalPlayer();
        if (p.pawn) {
            const FVector eye = Eye(p);
            for (auto& [id, b] : PuppetBodies()) {
                if (!b) continue;
                const FVector aim = AimPoint(b);
                void* hitA = nullptr;
                float hl[3] = {};
                const int lc = NativeLineCheck(p.pawn, &aim.X, &eye.X, kSightTraceFlags, &hitA, hl);
                if (lc == 0 && hitA)
                    Log("autocombat: seetest: player %u: line check hit %s (%s) at %.0f uu", id, ObjectName(hitA).c_str(),
                        ClassName(hitA).c_str(), Dist(FVector{hl[0], hl[1], hl[2]}, eye));
                const int ft = Visible(p.pawn, eye, aim, b) ? 1 : 0;
                const int rr = RenderedRecently(p.pawn, b);
                Log("autocombat: seetest: player %u %s at %.0f uu (dz %.0f): sight %s, drawn %d, fire gate %d",
                    id, ObjectName(b).c_str(), Dist(Loc(b), p.location), Loc(b).Z - p.location.Z,
                    ft == 1 ? "clear" : ft == 0 ? "BLOCKED" : "n/a", rr, FireLos(p, b) ? 1 : 0);
            }
        }
    } else if (strncmp(a, "bands ", 6) == 0) {
        g_rangeBands = strcmp(a + 6, "on") == 0;
        Log("autocombat: PvP range bands / separation %s", g_rangeBands ? "on" : "off (old behaviour)");
    } else if (strncmp(a, "fireat ", 7) == 0 && p.pawn) {
        char who[128] = {}, wpn[64] = {}, ammo[64] = {};
        int n = 3;
        const int got = sscanf_s(a + 7, "%127s %63s %63s %d", who, (unsigned)sizeof(who), wpn, (unsigned)sizeof(wpn), ammo, (unsigned)sizeof(ammo), &n);
        if (got >= 2) {
            g_fa = FireAt{};
            g_fa.on = true;
            g_fa.who = who;
            g_fa.weapon = wpn;
            g_fa.ammo = got >= 3 && strcmp(ammo, "-") ? ammo : "";
            g_fa.left = got >= 4 ? n : 3;
            g_fa.startAt = g_now;
            Log("autocombat: fireat %s with %s %s x%d (test CHEAT)", who, wpn, g_fa.ammo.c_str(), g_fa.left);
        }
    } else if (strncmp(a, "equip ", 6) == 0 && p.pawn) {
        for (void* w : Holdables(p.pawn))
            if (ClassName(w) == a + 6) Log("autocombat: equip %s -> %d", a + 6, Equip(p.pawn, w));
    } else if (strncmp(a, "reload", 6) == 0 && p.pawn) {
        // reload [0|1|2]: HandleReloadAndBioAmmo / Weapon.Reload / Controller.Reload on the weapon in hand.
        void* w = GetObjectProp(p.pawn, "ActiveHoldable");
        g_rw.method = a[6] == ' ' ? (atoi(a + 7) % 3) : g_rw.method;
        g_rw.good = -1;
        Log("autocombat: test reload: %s", w ? ClassName(w).c_str() : "(nothing in hand)");
        if (w) ReloadWeapon(p, w, "test command");
    } else if (strncmp(a, "plasmid", 7) == 0 && p.pawn) {
        // plasmid [cast]: list the equipped plasmids, switch to the attack one, optionally press fire.
        std::string list;
        for (void* ab : Abilities(p.pawn)) list += " " + ObjectName(ab);
        void* ab = AttackAbility(p.pawn);
        const bool before = InWeaponHands(p.pawn);
        const bool eq = ab && EquipAbility(p.pawn, ab);
        Log("autocombat: plasmid test: abilities [%s ], EVE %.0f, active %s, weapon hands %d -> equip %s -> %d, weapon hands %d",
            list.c_str(), Eve(p.pawn), ObjectName(GetObjectProp(p.pawn, "ActiveAbilityClass")).c_str(), before,
            ab ? ObjectName(ab).c_str() : "none", eq, InWeaponHands(p.pawn));
        if (strstr(a, "cast")) {
            CastPress(p.pawn);
            Log("autocombat: plasmid test: UseActiveAbility pressed (EVE %.0f)", Eve(p.pawn));
        }
    } else if (strcmp(a, "unfreeze") == 0 && p.pawn) {
        bool f = false, f2 = false;
        CallBool(p.pawn, L"IsFrozen", f);
        CallVoid(p.pawn, L"ClearFrozen");
        CallBool(p.pawn, L"IsFrozen", f2);
        Log("autocombat: unfreeze: frozen %d -> ClearFrozen -> %d (FrozenHealth %.1f)", f, f2, FProp(p.pawn, "FrozenHealth", -1.f));
    } else if (strcmp(a, "fx") == 0 && p.pawn) {
        // 2026-12-25 plasmid sync probe (run on every copy): plasmid-made actors (decoy, swarm, trap, beacon) within
        // 4000 uu, and each live AI pawn's attack target (host) / swarm / beacon / protect state on this copy.
        int n = 0;
        for (auto& [d, x] : FindNearestActors("Actor", p.location, 3000)) {
            if (d > 4000.f || !x || GetBoolProp(x, "bDeleteMe") == 1) continue;
            const std::string c = ClassName(x);
            if (!ContainsNoCase(c, "Decoy") && !ContainsNoCase(c, "Swarm") && !ContainsNoCase(c, "Springboard") &&
                !ContainsNoCase(c, "Beacon") && !ContainsNoCase(c, "AirBlast") && !ContainsNoCase(c, "Protector"))
                continue;
            if (n++ > 30) break;
            void* inst = GetObjectProp(x, "Instigator");
            Log("autocombat: fx   %s (%s) %.0f uu at %.0f,%.0f,%.0f hp %.0f hidden %d instigator %s owner %s", ObjectName(x).c_str(), c.c_str(), d,
                Loc(x).X, Loc(x).Y, Loc(x).Z, FProp(x, "Health", -1.f), GetBoolProp(x, "bHidden"), inst ? ObjectName(inst).c_str() : "-",
                GetObjectProp(x, "Owner") ? ObjectName(GetObjectProp(x, "Owner")).c_str() : "-");
        }
        const bool host = IsHost();
        int m = 0;
        for (void* x : FindObjectsOfClass("ShockAI", "", 4096)) {
            if (x == p.pawn || Level(x) != Level(p.pawn) || GetBoolProp(x, "bDeleteMe") == 1 || FProp(x, "Health", 0.f) <= 0.f) continue;
            const float d = Dist(Loc(x), p.location);
            if (d > 4000.f || m++ > 30) continue;
            void* tgt = nullptr;
            if (host) CallRet(x, L"GetAttackTarget", &tgt, sizeof(tgt));
            bool sw = false, fr = false;
            CallBool(x, L"IsBeingAttackedByInsectSwarm", sw);
            CallBool(x, L"IsPlayersFriend", fr);
            FNameValue st{};
            const bool sok = FunctionParmsSize(x, L"GetStateName") == 8 && CallFunction(x, L"GetStateName", &st, sizeof(st));
            void* bt = GetObjectProp(x, "SecurityBeaconedTarget");
            void* prot = GetObjectProp(x, "ProtectTarget");
            if (!prot) prot = GetObjectProp(x, "ProtectedPawn");
            Log("autocombat: fx   AI %s (%s) %.0f uu hp %.0f state %s target %s swarmed %d friend %d beaconed %s protect %s replica %d",
                ObjectName(x).c_str(), ClassName(x).c_str(), d, FProp(x, "Health", 0.f), sok ? NameText(st.index).c_str() : "?",
                tgt ? ObjectName(tgt).c_str() : "-", sw, fr, bt ? ObjectName(bt).c_str() : "-", prot ? ObjectName(prot).c_str() : "-",
                IsEnemyReplica(x));
        }
        Log("autocombat: fx: %d plasmid actors, %d AI pawns within 4000 uu", n, m);
    } else if (strcmp(a, "list") == 0 && p.pawn) {
        const CameraView cv = ReadCamera();
        Log("autocombat: list from %.0f,%.0f,%.0f eye %.0f,%.0f,%.0f (camera valid %d %.0f uu from body); vis codes: 5 LineOfSightTo, 1-4 FastTrace, 9 sight checks off, 0 none",
            p.location.X, p.location.Y, p.location.Z, Eye(p).X, Eye(p).Y, Eye(p).Z, cv.valid, cv.valid ? Dist(cv.location, p.location) : -1.f);
        const bool host = IsHost();
        int n = 0;
        for (void* x : FindObjectsOfClass("ShockAI", "", 4096)) {
            if (x == p.pawn || Level(x) != Level(p.pawn) || GetBoolProp(x, "bDeleteMe") == 1 || FProp(x, "Health", 0.f) <= 0.f) continue;
            const float d = Dist(Loc(x), p.location);
            if (d > 4000.f || n++ > 40) continue;
            bool fr = false, agg = false, aggr = false;
            CallBool(x, L"IsPlayersFriend", fr);
            CallBool(x, L"IsAggressive", agg);
            CallBool(x, L"IsAggressor", aggr);
            void* tgt = nullptr;
            if (host) CallRet(x, L"GetAttackTarget", &tgt, sizeof(tgt));
            Log("autocombat:   %s (%s '%s') %.0f uu hp %.0f friend=%d aggressive=%d aggressor=%d nodmg=%d replica=%d puppet=%d target=%s vis=%d",
                ObjectName(x).c_str(), ClassName(x).c_str(), GetNameProp(x, "Label").c_str(), d, FProp(x, "Health", 0.f), fr, agg, aggr,
                GetBoolProp(x, "bDoNotTakeAnyDamage"), IsEnemyReplica(x), PuppetOwnerOf(x), tgt ? ObjectName(tgt).c_str() : "-",
                SightCode(p, x));
        }
        Log("autocombat: list: %d pawns within 4000 uu; %u current candidates", n, static_cast<unsigned>(g_cands.size()));
    } else {
        void* w = p.pawn ? GetObjectProp(p.pawn, "ActiveHoldable") : nullptr;
        Log("autocombat: %s target=%s weapon=%s clip=%d firing=%d; level %s: %d engagements, %.0f s, %d pulls, %d kills, %d BD kills",
            g_enabled ? "ON" : "off", g_st.target ? ObjectName(g_st.target).c_str() : "-", w ? ClassName(w).c_str() : "none",
            w ? Clip(w) : -1, g_st.firing, g_stats.map.c_str(), g_stats.engagements, g_stats.engaged, g_stats.shots, g_stats.kills,
            g_stats.bdKills);
    }
    return true;
}
bool AutoCombatPvpFight() { return PvpFight(); }

bool AutoCombatHuntTarget(const FVector& from, FVector& at, std::string& name) {
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn || (PvpModesArenaPhase() != 3 && !PvpModesHordeLive())) return false;
    // Coordinator 11:53 (52-60 fps, autopilot 11-12 ms/frame on all copies): this ran every frame with a full
    // ShockAI object scan. Cached for 0.4 s (the bodies' locations are re-read from the cached actors).
    static float cacheAt = -1e9f;
    static void* cachedA = nullptr;
    static std::string cachedName;
    static bool cachedFound = false;
    if (g_now - cacheAt < 0.4f && (!cachedFound || (cachedA && ClassOf(cachedA) && Alive(cachedA)))) {
        if (!cachedFound) return false;
        at = Loc(cachedA);
        name = cachedName;
        return true;
    }
    cacheAt = g_now;
    cachedFound = false;
    PERF_SCOPE("ac.hunt");
    void* bestA = nullptr;
    float best = 12000.f;
    bool found = false;
    auto consider = [&](void* a, const std::string& nm) {
        const FVector l = Loc(a);
        const float d = Dist(l, from) + 2.f * fabsf(l.Z - from.Z);  // another floor counts as farther
        if (d < best) best = d, at = l, name = nm, found = true, bestA = a;
    };
    for (auto& [id, a] : PuppetBodies())
        if (a && Alive(a) && PvpEnemyBody(a)) consider(a, "player " + std::to_string(id) + " " + ObjectName(a));
    const uint8_t myTeam = PvpModesTeamOf(LocalPlayerId());
    const std::vector<PvpBotPos> bots = PvpModesLiveBots();
    for (void* a : FindObjectsOfClass("ShockAI", "", 4096)) {
        if (a == p.pawn || PuppetOwnerOf(a) >= 0 || Level(a) != Level(p.pawn) || !Alive(a) || IsA(a, "Gatherer")) continue;
        if (GetBoolProp(a, "bHidden") == 1) continue;  // a hidden (down/orphaned) player body or a parked actor
        if (myTeam != 0xFF) {  // TDM: only bots whose team is known and differs
            const FVector l = Loc(a);
            int team = -1;
            for (auto& b : bots)
                if (fabsf(b.x - l.X) < 60.f && fabsf(b.y - l.Y) < 60.f && fabsf(b.z - l.Z) < 120.f) team = PvpModesTeamOf(static_cast<uint8_t>(b.id));
            if (team < 0 || team == 0xFF || team == myTeam) continue;
        }
        if (myTeam == 0xFF && PvpModesHordeActive()) {
            // Horde (user: "spread out"): an enemy a teammate is nearer to (and within 900 uu of) is theirs: +900 uu.
            const FVector l = Loc(a);
            const float mine = Dist(l, from);
            bool theirs = false;
            for (auto& [id, b] : PuppetBodies())
                if (b && Alive(b)) {
                    const float dt2 = Dist(Loc(b), l);
                    if (dt2 < mine && dt2 < 900.f) theirs = true;
                }
            if (theirs) {
                const float d = mine + 900.f + 2.f * fabsf(l.Z - from.Z);
                if (d < best) best = d, at = l, name = "bot " + ObjectName(a), found = true, bestA = a;
                continue;
            }
        }
        consider(a, "bot " + ObjectName(a));
    }
    cachedFound = found;
    cachedA = bestA;
    cachedName = name;
    return found;
}
bool AutoCombatShock(const LocalPlayer& p, void* target, const char* why) {
    if (!p.pawn || !target) return false;
    if (g_shock.target) return g_shock.target == target;
    void* ab = StunAbility(p.pawn);
    if (!ab) {
        static float said = -1e9f;
        if (g_now - said > 60.f) said = g_now, Log("autocombat: shock: %s (%s): no Electro Bolt or Winter Blast", ObjectName(target).c_str(), why);
        return false;
    }
    if (Eve(p.pawn) < 15.f && !UseEveHypo(p)) {
        static float said = -1e9f;
        if (g_now - said > 30.f) said = g_now, Log("autocombat: shock: %s (%s): EVE %.0f and no EVE hypo", ObjectName(target).c_str(), why, Eve(p.pawn));
        return false;
    }
    if (g_st.target) DropTarget(p, "shocking a machine first");
    Cease(p);
    g_shock = ShockTask{};
    g_shock.target = target;
    g_shock.ability = ab;
    g_shock.why = why;
    g_shock.since = g_now;
    Log("autocombat: shock: %s (%s) at %.0f uu with %s: %s", ObjectName(target).c_str(), ClassName(target).c_str(), Dist(Loc(target), p.location),
        ObjectName(ab).c_str(), why);
    return true;
}
bool AutoCombatShockBusy() { return g_shock.target != nullptr; }
}  // namespace coop
