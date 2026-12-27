// Enemy grenade replication and Telekinesis catch (2026-12-24, user priority: "grenade catch" for every player).
//
// Enemies run on the host only: a Grenadier's grenade (any ShockProjectile with
// StimuliSetToBeAppliedWhenCaughtByTelekinesis, e.g. GrenadierGrenadeWeaponProjectile,
// SpawnedGrenadierMolotovWeaponProjectile) existed only there, so a guest had nothing to catch.
//
// Owner side (the host for enemy grenades; a client for one it caught):
//   - every 50 ms: catchable projectiles within 8000 uu are streamed: spawn (class, instigator path), then location,
//     velocity, rotation at 20 Hz, then "gone" when the actor is destroyed (exploded / dud expired).
// Receiver side:
//   - a mirror of that class is spawned at the sent spot, its Instigator set to our copy of the thrower (a replica of
//     the host's enemy), and moved along by the states (FarMove + Velocity). "gone" destroys it.
//   - the mirror's own damage is the owner's: hits whose damager is a mirror, or that come from a mirror's explosion
//     (its instigator / no damager, within 0.6 s and 900 uu of where it vanished), are dropped (ai.cpp PreDamage).
//   - catch: when this player's Telekinesis takes the mirror (it leaves the streamed path and comes to the eye), this
//     copy sends "caught": the owner destroys its grenade (it never explodes there), and this copy becomes the owner of
//     the caught one (streamed back as a new grenade, so every screen sees the throw). Its hits on enemies here go
//     out as player hits (combat.cpp native hit path).
//   - the owner decides who caught it (2026-12-26, Shift 39; the host for every enemy grenade): a catch on a mirror
//     is a claim ("caught"); the first claim the owner sees, or the owner's own catch before it, wins and is sent to
//     all ("taken", with the catcher). The winner streams it from then on (a new id, its body as the thrower); every
//     other copy drops its mirror at once, and a losing claimer drops the copy its Telekinesis holds. A claim that
//     reaches the owner after its grenade burst gets "gone" back. Before this the owner's own catch was not sent, and
//     a guest's claim then removed the grenade the host's Telekinesis already held (7-Gauntlet 12:31:49).
//   - a caught projectile no longer homes on a player's body: HeatSeekingTarget (the enemy's pick, e.g. a guest's body
//     for a turret RPG) is cleared at the catch; a thrown-back RPG flew into the guest's body beside the thrower
//     within 0.05 s, and that hit was dropped as friendly (same run, every host throw).
// Settings: coop.ini [Coop] GrenadeSync=1 (default on). Message 180.
#include "grenades.h"

#include <windows.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "autocombat.h"
#include "config.h"
#include "engine.h"
#include "input_isolation.h"
#include "log.h"
#include "net.h"
#include "perf.h"
#include "puppets.h"
#include "rep.h"
#include "scripthook.h"

namespace coop {
namespace {
constexpr uint8_t kMsgGrenade = 180;
enum : uint8_t { kSpawn = 1, kState = 2, kGone = 3, kCaught = 4, kTaken = 5, kTkReady = 6, kGrab = 7 };
// Shift 43 (7-Gauntlet Deck7 turret): a host-simulated projectile aimed at a guest hits that guest's body on the host
// 0.2-0.4 s after launch, while the guest's mirror is still on its way (0 of ~40 guest catches). A catch may now come
// this late: the guest keeps its mirror catchable for this long after the owner's "gone", the host holds its blast's
// hits on a Telekinesis-ready guest's body for as long, and a claim inside the window is granted (the held hits are
// dropped: the catcher is not hurt by what it caught).
constexpr float kLateCatchWindow = 0.45f;

#pragma pack(push, 1)
struct GrenMsg {
    uint8_t kind;
    uint32_t id;  // owner player id << 24 | counter
    FVector loc;
    FVector vel;
    FRotator rot;
    char map[32];
    char cls[64];
    char inst[96];  // spawn: the thrower's host path (rep wire path)
    char data[48];  // spawn: class of ShockProjectile.ProjectileData (the thrower's ammo object)
};
// Appended to a spawn (2026-12-26, Shift 41): the projectile's own settings. The game copies them from the ammo when a
// weapon fires; a mirror is a bare SpawnActor, so they stayed 0 (throwdump, 3-Market: FuseTime 0, FuseEndTime 0,
// damage radii 0, IsRPG 0, DamageFactoryClass None, ExplodeOnNextImpact 0, against 6 / now+5 / 700-400 / 1 / ... on
// the host's rocket). Telekinesis re-arms the fuse at the catch from FuseTime, so a caught mirror's fuse ran out at
// once and it burst 10-20 ms after the throw (31 of 31); and its blast had no radius anyway.
constexpr const char* kPropFloats[] = {"FuseTime",       "OuterDamageRadius", "InnerDamageRadius",    "DamageDuration",
                                       "ExplodeNearOtherPawnsRadius", "MaxExplosionDistanceToPlayer", "GravityModifier",
                                       "FireFOV",        "HeatSeekingFOVPercent", "TargettingSlerpModifier"};
constexpr int kNumPropFloats = sizeof(kPropFloats) / sizeof(kPropFloats[0]);
// set on the mirror at spawn
constexpr const char* kPropBools[] = {"bShouldStartFuseOnImpact", "bDamageDamager", "bPropogateDamagerWhenExploding", "IsRPG",
                                      "ShouldUseBallisticsTesting", "bApplyNormalGravityAfterImpact",
                                      "AquireHeatSeekingTargetAfterLaunch", "OnlyHeatSeekToProtectors", "DontHeatSeekToSecurity",
                                      "OnlyTriggerWeaponImpactedEventOnFirstCollision",
                                      // set only when the mirror becomes this copy's (the catch is granted): in flight a
                                      // mirror follows the owner's path and must not burst on a local contact first
                                      "ExplodeOnNextImpact", "ExplodeOnPawnImpact"};
constexpr int kNumPropBools = sizeof(kPropBools) / sizeof(kPropBools[0]);
constexpr int kFirstGrantBool = 10;
constexpr const char* kPropVecs[] = {"FireLocation", "FireRotation", "RotationPerSecond"};
constexpr int kNumPropVecs = 3;
struct GrenProps {
    uint32_t magic;  // kPropsMagic
    uint32_t floatValid, boolValid, bools;
    float f[kNumPropFloats];
    FVector v[kNumPropVecs];
    uint32_t vecValid;
    float fuseLeft;  // FuseEndTime - Level.TimeSeconds on the owner (-1e9 unknown)
    char damageFactory[48];  // ShockProjectile.DamageFactoryClass
    char damageSource[48];   // ExplosiveProjectile.SpawnableDamageSourceClass
    uint8_t instNone;        // the owner's projectile has no Instigator (AI grenades: the thrower is only its Damager)
};
constexpr uint32_t kPropsMagic = 0x50524F31;  // "PRO1"
#pragma pack(pop)

bool g_on = true;
bool g_mirrorSpawn = true;  // !grenades mirror on|off ([Coop] GrenadeMirrors)
float g_now = 0.f;
uint32_t g_counter = 0;

struct Owned {
    void* actor = nullptr;
    uint32_t id = 0;
    FVector last{};
    std::string cls;
    float since = 0.f;
    bool caughtHere = false;  // this copy's own Telekinesis took it (an enemy grenade the owner caught)
    bool enemy = false;       // an enemy's grenade (host), not one a player threw back
    // Shift 43 (late catch): held in flight by a Telekinesis-ready guest's body until a claim or the window's end
    bool suspended = false, suspendedOnce = false;
    float suspendUntil = 0.f, fuseLeft = -1e9f;
    FVector vel{};
    uint8_t physics = 1;
    int collide = -1, block = -1;
    uint8_t forPlayer = 0;
    uint8_t grabBy = 255;     // a guest's Telekinesis grab began on its mirror (kGrab): only then is it held
    float grabAt = -10.f;
};
std::map<void*, Owned> g_owned;  // our grenades (host: enemy ones; client: caught ones)
std::set<void*> g_ignore;        // seen and not ours to stream (a player's own grenade, ...)

struct Mirror {
    void* actor = nullptr;
    uint8_t from = 0;
    FVector sent{};
    float lastAt = 0.f;
    bool caught = false;
    float localUntil = -1.f;  // a catch click is pending on it: it flies on locally (no host moves), so the pull holds
    float claimAt = -1.f;     // caught here: claim sent, the owner's answer ("taken" / "gone") pending
    bool hasProps = false;    // the owner's settings came with the spawn (applied; the grant-time bools wait)
    GrenProps props{};
    void* inst = nullptr;     // our copy of the thrower (the mirror's Instigator and Damager)
    FVector lastLoc{};        // where it was last frame (its blast can come before this frame sees it gone)
    float lingerUntil = -1.f; // the owner's copy is gone; ours stays catchable until then (kLateCatchWindow)
    bool grabSent = false;    // our Telekinesis grab began on it: the owner was told (kGrab)
};
std::map<uint32_t, Mirror> g_mirrors;
struct Vanish {
    FVector loc;
    void* inst;
    float at;
};
std::vector<Vanish> g_vanished;
std::map<uint32_t, uint8_t> g_taken;  // owner side: grenade id -> the player whose catch won (answers late claims)
// Host side of the late catch (kLateCatchWindow).
struct HeldHit {
    uint32_t id;
    uint8_t player;
    float until;
    std::function<void()> send;
};
std::vector<HeldHit> g_heldHits;
std::map<uint8_t, float> g_tkReadyAt;  // player -> when its Telekinesis was last reported in hand
struct GoneRec {
    float at;
    FVector loc;
    std::string cls;
    uint8_t grabBy;  // the player whose grab had begun on it (255: none)
};
std::map<uint32_t, GoneRec> g_recentGone;  // our enemy grenades that burst here lately (a late claim can still win)
unsigned g_lateGranted = 0, g_hitsHeld = 0, g_hitsDropped = 0;
// The held hits on that player's body from that grenade are not sent (it caught it). Returns how many.
int DropHeldHits(uint32_t id, uint8_t player) {
    int n = 0;
    for (auto it = g_heldHits.begin(); it != g_heldHits.end();)
        if (it->id == id && it->player == player) it = g_heldHits.erase(it), ++n;
        else ++it;
    g_hitsDropped += n;
    return n;
}
unsigned g_tx = 0, g_rx = 0, g_spawned = 0, g_caught = 0, g_dropped = 0;
std::set<std::string> g_dumped;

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
FVector VecProp(const void* a, const char* n) {
    FVector v{};
    const int off = a ? FindPropertyOffset(a, n) : -1;
    if (off >= 0) Rd(U(a) + off, v);
    return v;
}
void SetVecProp(void* a, const char* n, const FVector& v) {
    const int off = a ? FindPropertyOffset(a, n) : -1;
    if (off >= 0) Wr(U(a) + off, v);
}
// Projectiles fly on Havok (Physics 1) or as PHYS_Projectile: both are set.
void SetVel(void* a, const FVector& v) {
    SetVecProp(a, "Velocity", v);
    const int sz = FunctionParmsSize(a, L"HavokSetLinearVelocity");
    if (sz >= static_cast<int>(sizeof(FVector)) && sz <= 32) {
        uint8_t parms[32] = {};
        memcpy(parms, &v, sizeof(v));
        CallFunction(a, L"HavokSetLinearVelocity", parms, static_cast<size_t>(sz));
    }
}
FRotator Rot(const void* a) {
    FRotator r{};
    const int off = a ? FindPropertyOffset(a, "Rotation") : -1;
    if (off >= 0) Rd(U(a) + off, r);
    return r;
}
float Dist(const FVector& a, const FVector& b) {
    const float x = a.X - b.X, y = a.Y - b.Y, z = a.Z - b.Z;
    return sqrtf(x * x + y * y + z * z);
}
FVector ActorLocation(const void* a) {
    FVector v{};
    Rd(U(a) + 0x1D8, v);  // Actor.Location (tkprops.cpp kActLocation)
    return v;
}
bool Finite(const FVector& v) { return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z); }
bool GetF(const void* a, const char* n, float& out) {
    const int off = a ? FindPropertyOffset(a, n) : -1;
    return off >= 0 && Rd(U(a) + off, out);
}
bool SetF(void* a, const char* n, float v) {
    const int off = a ? FindPropertyOffset(a, n) : -1;
    return off >= 0 && Wr(U(a) + off, v);
}
float LevelNow(const void* a) {  // Level.TimeSeconds, or -1
    void* level = a ? GetObjectProp(a, "Level") : nullptr;
    float t = -1.f;
    if (!level || !GetF(level, "TimeSeconds", t)) return -1.f;
    return t;
}
GrenProps ReadProps(const void* a) {
    GrenProps p{};
    p.magic = kPropsMagic;
    for (int i = 0; i < kNumPropFloats; ++i)
        if (GetF(a, kPropFloats[i], p.f[i])) p.floatValid |= 1u << i;
    for (int i = 0; i < kNumPropBools; ++i) {
        const int b = GetBoolProp(a, kPropBools[i]);
        if (b < 0) continue;
        p.boolValid |= 1u << i;
        if (b) p.bools |= 1u << i;
    }
    for (int i = 0; i < kNumPropVecs; ++i) {
        const int off = FindPropertyOffset(a, kPropVecs[i]);
        if (off >= 0 && Rd(U(a) + off, p.v[i])) p.vecValid |= 1u << i;
    }
    float end = 0.f;
    const float now = LevelNow(a);
    p.fuseLeft = GetF(a, "FuseEndTime", end) && now >= 0.f ? end - now : -1e9f;
    void* c = GetObjectProp(a, "DamageFactoryClass");
    if (c) snprintf(p.damageFactory, sizeof(p.damageFactory), "%s", ObjectName(c).c_str());
    c = GetObjectProp(a, "SpawnableDamageSourceClass");
    if (c) snprintf(p.damageSource, sizeof(p.damageSource), "%s", ObjectName(c).c_str());
    p.instNone = GetObjectProp(a, "Instigator") == nullptr ? 1 : 0;
    return p;
}
// grant = false: at the mirror's spawn (all but the impact bools); true: the catch was granted, it is this copy's now.
void ApplyProps(void* a, GrenProps p, bool grant) {
    if (!a || p.magic != kPropsMagic) return;
    p.damageFactory[sizeof(p.damageFactory) - 1] = p.damageSource[sizeof(p.damageSource) - 1] = 0;
    if (!grant) {
        for (int i = 0; i < kNumPropFloats; ++i)
            if ((p.floatValid >> i & 1) && std::isfinite(p.f[i])) SetF(a, kPropFloats[i], p.f[i]);
        for (int i = 0; i < kNumPropVecs; ++i)
            if ((p.vecValid >> i & 1) && Finite(p.v[i])) {
                const int off = FindPropertyOffset(a, kPropVecs[i]);
                if (off >= 0) Wr(U(a) + off, p.v[i]);
            }
        const float now = LevelNow(a);
        if (p.fuseLeft > -1e8f && std::isfinite(p.fuseLeft) && now >= 0.f) SetF(a, "FuseEndTime", now + p.fuseLeft);
        if (p.damageFactory[0] && !GetObjectProp(a, "DamageFactoryClass"))
            if (void* c = FindLoadedClass(p.damageFactory)) SetObjectProp(a, "DamageFactoryClass", c);
        if (p.damageSource[0] && !GetObjectProp(a, "SpawnableDamageSourceClass"))
            if (void* c = FindLoadedClass(p.damageSource)) SetObjectProp(a, "SpawnableDamageSourceClass", c);
    }
    for (int i = grant ? kFirstGrantBool : 0; i < (grant ? kNumPropBools : kFirstGrantBool); ++i)
        if (p.boolValid >> i & 1) SetBoolProp(a, kPropBools[i], (p.bools >> i & 1) != 0);
    if (grant) {  // the fuse must outlast the throw: re-armed from FuseTime if it ran out (or never ran) here
        float ft = 0.f, end = 0.f;
        const float now = LevelNow(a);
        if (GetF(a, "FuseTime", ft) && ft > 0.f && GetF(a, "FuseEndTime", end) && now >= 0.f && end < now + 1.f) SetF(a, "FuseEndTime", now + ft);
    }
}
std::string FuseText(const void* a) {
    float ft = 0.f, end = 0.f, r = 0.f;
    GetF(a, "FuseTime", ft);
    GetF(a, "FuseEndTime", end);
    GetF(a, "OuterDamageRadius", r);
    char b[160];
    snprintf(b, sizeof(b), "fuse %.1f s (ends in %.2f s), radius %.0f, impact %d/%d, factory %s", ft, end - LevelNow(a), r,
             GetBoolProp(a, "ExplodeOnNextImpact"), GetBoolProp(a, "ExplodeOnPawnImpact"),
             GetObjectProp(a, "DamageFactoryClass") ? ObjectName(GetObjectProp(a, "DamageFactoryClass")).c_str() : "None");
    return b;
}
bool Gone(const void* a) { return !a || !ActorLive(a) || GetBoolProp(a, "bDeleteMe") == 1; }
bool Catchable(const void* a) {
    if (!IsA(a, "ShockProjectile")) return false;
    const std::string s = GetNameProp(a, "StimuliSetToBeAppliedWhenCaughtByTelekinesis");
    return !s.empty() && s != "None";
}
bool IsMirror(const void* a) {
    for (auto& [id, m] : g_mirrors)
        if (m.actor == a) return true;
    return false;
}
void Send(uint8_t kind, uint32_t id, void* a, const FVector& loc, const std::string& cls, const std::string& inst, bool reliable,
          uint8_t to = kToAll) {
    GrenMsg m{};
    m.kind = kind;
    m.id = id;
    m.loc = loc;
    if (a) {
        m.vel = VecProp(a, "Velocity");
        m.rot = Rot(a);
    }
    snprintf(m.map, sizeof(m.map), "%s", CurrentMapName().c_str());
    snprintf(m.cls, sizeof(m.cls), "%s", cls.c_str());
    snprintf(m.inst, sizeof(m.inst), "%s", inst.c_str());
    if (a && kind == kSpawn) {
        void* pd = GetObjectProp(a, "ProjectileData");
        if (pd) snprintf(m.data, sizeof(m.data), "%s", ClassName(pd).c_str());
    }
    if (a && kind == kSpawn) {  // the projectile's settings ride along (see GrenProps)
        uint8_t buf[sizeof(GrenMsg) + sizeof(GrenProps)];
        memcpy(buf, &m, sizeof(m));
        const GrenProps pr = ReadProps(a);
        memcpy(buf + sizeof(m), &pr, sizeof(pr));
        SendMsg(kMsgGrenade, buf, sizeof(buf), to, reliable);
    } else {
        SendMsg(kMsgGrenade, &m, sizeof(m), to, reliable);
    }
    ++g_tx;
}
// UObject::StaticConstructObject (re/engine_core.md: exe+0x6EFDF0, cdecl, 10 dwords: Class, Outer, FName (2),
// 0, 0, 0, Error = *(exe+0x16855E8), 0, 0), Outer = the transient package (*(exe+0x1879834)). Used for a mirror's
// ProjectileData when this copy has no object of that ammo class (a replica's weapon never fired here).
using ConstructObj_t = void*(__cdecl*)(void*, void*, int32_t, int32_t, int32_t, int32_t, int32_t, void*, int32_t, int32_t);
void* ConstructObjectOfClass(void* cls) {
    if (!cls) return nullptr;
    __try {
        const uintptr_t base = ExeBase();
        auto fn = reinterpret_cast<ConstructObj_t>(base + 0x6EFDF0);
        void* outer = *reinterpret_cast<void**>(base + 0x1879834);
        void* err = *reinterpret_cast<void**>(base + 0x16855E8);
        return fn(cls, outer, 0, 0, 0, 0, 0, err, 0, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}
void DestroyActorNow(void* a) {
    if (Gone(a)) return;
    uint8_t parms[8] = {};
    const int sz = FunctionParmsSize(a, L"Destroy");
    CallFunction(a, L"Destroy", parms, sz > 0 && sz <= 8 ? static_cast<size_t>(sz) : 0);
}

bool HeldByTk(const void* a) {
    return GetBoolProp(a, "IsCurrentHeldByTelekinesis") == 1 || GetBoolProp(a, "HasBeenCaughtByTelekinesis") == 1;
}
// A caught projectile keeps the enemy's homing pick: a turret RPG aimed at a guest's body flew into that body (beside
// the thrower) right after the throw. A player's body (a player pawn or a puppet) is never a caught one's target.
void ClearPlayerHoming(void* g) {
    void* hs = g ? GetObjectProp(g, "HeatSeekingTarget") : nullptr;
    if (!hs || !(IsA(hs, "ShockPlayer") || PuppetOwnerOf(hs) >= 0)) return;
    SetObjectProp(g, "HeatSeekingTarget", nullptr);
    Log("grenades: caught %s homed on %s (a player's body): HeatSeekingTarget cleared", ObjectName(g).c_str(), ObjectName(hs).c_str());
}
void SendTaken(uint32_t id, uint8_t taker, uint8_t to = kToAll) {
    char t[8];
    snprintf(t, sizeof(t), "%u", taker);
    Send(kTaken, id, nullptr, FVector{}, "", t, true, to);
}

// Research aid: the first projectile of each class logs its catch/fuse/physics state once.
void DumpOnce(void* a) {
    const std::string c = ClassName(a);
    if (!g_dumped.insert(c).second) return;
    for (auto& l : DescribeProperties(a, ""))
        if (l.find("ObjectProperty") != std::string::npos || l.find("ClassProperty") != std::string::npos || l.find("Telek") != std::string::npos ||
            l.find("Physics") != std::string::npos)
            Log("grenades:   %s: %s", c.c_str(), l.c_str());
}

// Shift 43 (coordinator: "in single player a caught rocket never explodes"): an enemy grenade about to reach a
// Telekinesis-ready guest's body is held in flight here (stopped, hidden, no collision, its fuse paused) for the late-
// catch window, so it does not burst on that body before the guest's mirror (behind by the network delay) can be
// caught. A claim then removes it with no blast for anyone; no claim: it flies on from where it was held.
bool SetPhysicsByte(void* a, uint8_t v) {
    const int off = FindPropertyOffset(a, "Physics");
    return off >= 0 && Wr(U(a) + off, v);
}
void Resume(Owned& o, const char* why) {
    if (!o.suspended) return;
    o.suspended = false;
    void* a = o.actor;
    if (Gone(a)) return;
    SetPhysicsByte(a, o.physics);
    if (o.collide >= 0) ActorSetCollision(a, o.collide == 1, o.block == 1);
    SetBoolProp(a, "bHidden", false);
    SetVel(a, o.vel);
    const float now = LevelNow(a);
    if (o.fuseLeft > -1e8f && now >= 0.f) SetF(a, "FuseEndTime", now + o.fuseLeft);
    Log("grenades: #%08x (%s) flies on after %.0f ms held by player %u's body (%s)", o.id, o.cls.c_str(),
        (g_now - (o.suspendUntil - kLateCatchWindow)) * 1000.f, o.forPlayer, why);
}
void SuspendStep(Owned& o) {
    if (o.suspended) {
        if (g_now >= o.suspendUntil) Resume(o, "no catch in the window");
        return;
    }
    if (o.suspendedOnce || HeldByTk(o.actor)) return;
    const FVector at = ActorLocation(o.actor);
    const FVector v = VecProp(o.actor, "Velocity");
    const float speed = sqrtf(v.X * v.X + v.Y * v.Y + v.Z * v.Z);
    float rad = 0.f;
    if (!GetF(o.actor, "OuterDamageRadius", rad) || rad < 100.f) rad = 100.f;
    // Coordinator (Shift 43): only a grenade a guest's Telekinesis grab has begun on is held, never every grenade near a
    // guest who merely has Telekinesis ready (that would weaken the enemies for everyone).
    if (o.grabBy == 255 || g_now - o.grabAt > 0.6f) return;
    {
        const uint8_t pl = o.grabBy;
        void* body = PuppetActor(pl);
        if (!body || Gone(body)) return;
        const float d = Dist(at, ActorLocation(body));
        if (d > 2000.f) return;  // guard: a grab from far off is not this grenade coming at that player
        (void)rad;
        (void)speed;
        o.suspended = o.suspendedOnce = true;
        o.suspendUntil = g_now + kLateCatchWindow;
        o.forPlayer = pl;
        o.vel = v;
        const int off = FindPropertyOffset(o.actor, "Physics");
        if (off >= 0) Rd(U(o.actor) + off, o.physics);
        o.collide = GetBoolProp(o.actor, "bCollideActors");
        o.block = GetBoolProp(o.actor, "bBlockActors");
        float end = 0.f;
        const float now = LevelNow(o.actor);
        o.fuseLeft = GetF(o.actor, "FuseEndTime", end) && now >= 0.f ? end - now : -1e9f;
        if (now >= 0.f) SetF(o.actor, "FuseEndTime", now + 30.f);
        SetVel(o.actor, FVector{0.f, 0.f, 0.f});
        SetPhysicsByte(o.actor, 0);
        ActorSetCollision(o.actor, false, false);
        SetBoolProp(o.actor, "bHidden", true);
        Log("grenades: #%08x (%s) %.0f uu from player %u's body (its Telekinesis grab began): held in flight %.0f ms for the catch",
            o.id, o.cls.c_str(), d, pl, kLateCatchWindow * 1000.f);
        return;
    }
}
// Owner side: stream ours, take new enemy grenades (host), notice destroyed ones.
extern bool g_autoCatch, g_thrown, g_realInput;
extern float g_catchReleaseAt, g_heldAt;
extern void* g_held;
void AutoCatchStep(const LocalPlayer& p, void* g, const FVector& here, const FVector& eye);
void OwnerFrame(const LocalPlayer& p) {
    static float scanAt = 0.f;
    if (g_now - scanAt < 0.05f) return;
    scanAt = g_now;
    if (IsHost()) {
        for (auto& [d, a] : FindNearestActors("ShockProjectile", p.location, 64)) {
            if (d > 8000.f) break;
            if (g_owned.count(a) || g_ignore.count(a) || IsMirror(a) || Gone(a)) continue;
            if (!Catchable(a)) {
                g_ignore.insert(a);
                continue;
            }
            // The thrower: Instigator is None on AI grenades; ShockProjectile.Damager holds it.
            void* inst = GetObjectProp(a, "Instigator");
            if (!inst) inst = GetObjectProp(a, "Damager");
            // the host player's own, or another player's (thrown by its puppet here: that player streams it), is not
            // an enemy grenade
            if (inst && (inst == p.pawn || IsA(inst, "ShockPlayer") || PuppetOwnerOf(inst) >= 0)) {
                g_ignore.insert(a);
                continue;
            }
            Owned o;
            o.actor = a;
            o.id = (static_cast<uint32_t>(LocalPlayerId()) << 24) | (++g_counter & 0xFFFFFF);
            o.cls = ClassName(a);
            o.last = ActorLocation(a);
            o.since = g_now;
            o.enemy = true;
            g_owned[a] = o;
            Send(kSpawn, o.id, a, o.last, o.cls, inst ? RepWirePath(inst) : std::string(), true);
            Log("grenades: %s (%s) thrown by %s: streaming it as #%08x", ObjectName(a).c_str(), o.cls.c_str(),
                inst ? ObjectName(inst).c_str() : "None", o.id);
            DumpOnce(a);
        }
    }
    for (auto it = g_owned.begin(); it != g_owned.end();) {
        Owned& o = it->second;
        if (Gone(o.actor)) {
            if (o.enemy && !o.caughtHere)
                g_recentGone[o.id] = GoneRec{g_now, o.last, o.cls, g_now - o.grabAt < 1.f ? o.grabBy : static_cast<uint8_t>(255)};
            Send(kGone, o.id, nullptr, o.last, o.cls, "", true);
            Log("grenades: #%08x (%s) gone here after %.1f s (exploded / expired) -> sent", o.id, o.cls.c_str(), g_now - o.since);
            it = g_owned.erase(it);
            continue;
        }
        o.last = ActorLocation(o.actor);
        const FVector eye{p.location.X, p.location.Y, p.location.Z + 60.f};
        // The owner's own catch of an enemy grenade (a player's real Telekinesis, or the autocatch below): the first
        // catch, so it is sent to all ("taken" by us) and streamed from now on as ours (a new id, our body throws it).
        if (o.enemy && !o.caughtHere && HeldByTk(o.actor)) {
            o.caughtHere = true;
            const uint32_t old = o.id;
            g_taken[old] = LocalPlayerId();
            SendTaken(old, LocalPlayerId());
            o.id = (static_cast<uint32_t>(LocalPlayerId()) << 24) | (++g_counter & 0xFFFFFF);
            ClearPlayerHoming(o.actor);
            Send(kSpawn, o.id, o.actor, o.last, o.cls, "player", true);
            Log("grenades: caught own %s #%08x with Telekinesis at %.0f uu from the eye: first catch, sent to all; streamed as #%08x",
                o.cls.c_str(), old, Dist(o.last, eye), o.id);
            if (g_autoCatch && !g_held) {
                g_catchReleaseAt = -1.f;
                g_held = o.actor;
                g_heldAt = g_now;
                g_thrown = false;
                Log("grenades: autocatch: host caught its own real %s at %.0f uu from the eye (vanilla comparison)", o.cls.c_str(),
                    Dist(o.last, eye));
            }
        }
        if (o.caughtHere) ClearPlayerHoming(o.actor);
        if (IsHost() && o.enemy && !o.caughtHere) SuspendStep(o);
        if (o.suspended) {  // no state while held: the guest's mirror flies on by itself to its catch
            ++it;
            continue;
        }
        Send(kState, o.id, o.actor, o.last, o.cls, "", false);
        // Vanilla comparison (2026-12-24): the same autocatch on a real (not mirrored) enemy grenade on the host.
        if (g_autoCatch && IsHost() && o.enemy && !o.caughtHere && !g_held) AutoCatchStep(p, o.actor, o.last, eye);
        ++it;
    }
    if (g_ignore.size() > 512) g_ignore.clear();
    if (g_taken.size() > 256) g_taken.clear();
    for (auto it = g_recentGone.begin(); it != g_recentGone.end();)
        if (g_now - it->second.at > 3.f) it = g_recentGone.erase(it);
        else ++it;
}

int ReadAbilities(void* pawn, void** out, int max) {
    const int off = pawn ? FindPropertyOffset(pawn, "AvailableAbilities") : -1;
    int n = 0;
    __try {
        if (off >= 0) {
            const uintptr_t base = reinterpret_cast<uintptr_t>(pawn) + off;
            void** data = *reinterpret_cast<void***>(base);
            const int num = *reinterpret_cast<const int*>(base + 4);
            for (int i = 0; data && i < num && n < max; ++i) out[n++] = data[i];
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        n = 0;
    }
    return n;
}
std::vector<void*> AbilitiesOf(void* pawn) {
    void* buf[16] = {};
    const int n = ReadAbilities(pawn, buf, 16);
    return std::vector<void*>(buf, buf + n);
}
// Test aid ("!grenades autocatch on", logged CHEAT): Telekinesis in hand, the view turned to a mirrored grenade within
// 1200 uu and the ability pressed, the way a player catches one.
bool g_autoCatch = false;
float g_catchPressAt = -1.f, g_catchReleaseAt = -1.f;
void* g_pressTarget = nullptr;  // what the last autocatch press aimed at
void* g_held = nullptr;  // autocatch: the grenade caught, to be thrown at an enemy
float g_heldAt = -1.f;
bool g_thrown = false;
bool g_markOnThrow = true;  // !grenades autocatch nomark: leave Instigator/Damager alone (test)
// !grenades autocatch input: press and release the fire button as injected DirectInput mouse events (a player's
// input), instead of calling UseActiveAbility / UseActiveAbilityRelease on the pawn. No marking in this mode.
bool g_realInput = false;
// !grenades autocatch input at <actor name>: throw the caught grenade at that actor (1-Medical Steinman debris sign,
// SteinmanDebrisBlockageSign) instead of the nearest enemy
std::string g_throwAtName;
void AbilityPress(const LocalPlayer& p) {
    // input mode: the button goes down and stays down (a player holds it while the pull runs); the button-up is the
    // throw. A click (down + up 150 ms) cast Telekinesis at the button-up and never grabbed a grenade (19:2x-19:3x).
    if (g_realInput) InjectMouseEdge(0, true);
    else CallFunction(p.pawn, L"UseActiveAbility");
}
void AbilityRelease(const LocalPlayer& p) {
    if (g_realInput) InjectMouseEdge(0, false);
    else CallFunction(p.pawn, L"UseActiveAbilityRelease");
}
void AutoCatchStep(const LocalPlayer& p, void* g, const FVector& here, const FVector& eye) {
    if (!g_autoCatch) return;
    if (g_catchReleaseAt > 0.f && g_now >= g_catchReleaseAt) {
        AbilityRelease(p);
        g_catchReleaseAt = -1.f;
    }
    const float d = Dist(here, eye);
    // Telekinesis in hand first (the switch takes a moment): equipped while no grenade is close.
    void* active = GetObjectProp(p.pawn, "ActiveAbility");
    // PendingHoldable: the holdable being switched to. On a guest it stayed set to Telekinesis itself after the switch
    // (2026-12-24 run: 41 mirrors, no press, "Telekinesis to hand" every 3 s with TK already active), so a pending
    // switch to the same ability counts as in hand.
    void* pending = GetObjectProp(p.pawn, "PendingHoldable");
    const bool tkActive = active && ObjectName(active) == "TelekinesisAbility";
    // 2026-12-26 (Shift 36, 6-Resi host): PendingHoldable stayed ChemicalThrower0 for minutes with Telekinesis active
    // (the switch never completes there); after 10 s of that, Telekinesis counts as in hand and the press is tried.
    static float s_pendSince = -1.f;
    static void* s_pend = nullptr;
    if (pending != s_pend) s_pend = pending, s_pendSince = g_now;
    const bool stuckPending = tkActive && pending && pending != active && g_now - s_pendSince > 10.f;
    const bool tkInHand = tkActive && (!pending || pending == active || ObjectName(pending) == "TelekinesisAbility" || stuckPending);
    static bool s_saidStuck = false;
    if (stuckPending && !s_saidStuck) {
        s_saidStuck = true;
        Log("grenades: autocatch: PendingHoldable %s stuck %.0f s with Telekinesis active: Telekinesis counts as in hand",
            ObjectName(pending).c_str(), g_now - s_pendSince);
    }
    static float s_equipAt = -10.f;
    if (!tkInHand && g_now - s_equipAt > 3.f) {
        // EquipAbilityByClassName, as autocombat's plasmid test does (FKeyPressed slot keys opened the map screen).
        s_equipAt = g_now;
        FNameValue n{};
        const int sz = FunctionParmsSize(p.pawn, L"EquipAbilityByClassName");
        bool ok = false;
        if (LookupName(L"TelekinesisAbility", n) && sz >= 8 && sz <= 32) {
            uint8_t parms[32] = {};
            memcpy(parms, &n, sizeof(n));
            ok = CallFunction(p.pawn, L"EquipAbilityByClassName", parms, static_cast<size_t>(sz));
        }
        // When the switch hangs (PendingHoldable stuck on a weapon), the plasmid key of Telekinesis's own slot, as a
        // player presses it: its index in AvailableAbilities (only that key; cycling all opened the map screen).
        int slot = -1;
        std::vector<void*> abil = AbilitiesOf(p.pawn);
        for (size_t i = 0; i < abil.size(); ++i)
            if (abil[i] && ObjectName(abil[i]) == "TelekinesisAbility") slot = static_cast<int>(i);
        if (slot >= 0 && GetObjectProp(p.pawn, "PendingHoldable")) {
            wchar_t cmd[32];
            swprintf_s(cmd, L"FKeyPressed %d", slot);
            ExecConsole(cmd);
        }
        std::string names;
        for (void* a : abil) names += (names.empty() ? "" : " ") + (a ? ObjectName(a) : std::string("None"));
        Log("grenades: autocatch: Telekinesis to hand -> %d, slot key %d (active was %s, pending %s; abilities: %s)", ok, slot,
            active ? ObjectName(active).c_str() : "None", pending ? ObjectName(pending).c_str() : "None", names.c_str());
    }
    if (g_held) return;  // holding one: AutoThrowStep throws it
    // Aim from the real camera (a crouched or bobbing view is not location + 60): the input-mode click traces from it.
    const CameraView cam = ReadCamera();
    const FVector from = cam.valid ? cam.location : eye;
    const float dx = here.X - from.X, dy = here.Y - from.Y, dz = here.Z - from.Z;
    FRotator r{};
    r.Yaw = static_cast<int32_t>(atan2f(dy, dx) * 65536.f / 6.2831853f) & 0xFFFF;
    r.Pitch = static_cast<int32_t>(atan2f(dz, sqrtf(dx * dx + dy * dy)) * 65536.f / 6.2831853f) & 0xFFFF;
    // Input mode: the button is held up to 1.5 s; keep the crosshair on the grenade meanwhile, as a player tracks it
    // (the injected press reaches the game one device read later, and the grenade keeps flying).
    // Both modes: Telekinesis acts on the release (ShouldUseAbilityOnRelease), so the view tracks the grenade until
    // then (2026-12-25: presses at 190-200 uu missed a frag that moved ~150 uu before the release).
    if (g_catchReleaseAt > 0.f && !g_held && d < 1200.f) {
        if (g_realInput) SetViewRotationLocked(r, 120); else SetViewRotation(r);
        SetActorRotation(p.pawn, FRotator{0, r.Yaw, 0});
    }
    if (!tkInHand) return;   // a press with another plasmid in hand casts that one (autocombat switches plasmids)
    // Input mode: press only when it is close. Telekinesis took grenades at 96-160 uu and never at 300-700 uu with
    // the real button (19:4x runs, host and guest), however long it was held.
    // 2026-12-25 (Fisheries grenadier, guest): a frag flies ~600 uu in 1 s; a press at 620 uu missed and the next
    // (1 s later) came at 30-90 uu, too late. Pressed within 450 uu, again every 0.35 s while it is close.
    const float reach = g_realInput ? 260.f : 450.f;
    const float again = g_realInput ? 1.0f : 0.35f;
    if (d > reach || g_now - g_catchPressAt < again) {
        static float s_farLog = -10.f;
        if (d <= 1500.f && g_now - s_farLog > 2.f && g_now - g_catchPressAt >= again) {
            s_farLog = g_now;
            Log("grenades: autocatch: %s %.0f uu from the eye: too far to catch", ObjectName(g).c_str(), d);
        }
        return;
    }
    if (g_realInput) SetViewRotationLocked(r, 120); else SetViewRotation(r);
    SetActorRotation(p.pawn, FRotator{0, r.Yaw, 0});
    {   // Telekinesis costs EVE: with too little the press does nothing (state -1, no target; 2026-12-25 19:06).
        const int off = FindPropertyOffset(p.pawn, "BioAmmo");
        float eve = -1.f;
        if (off >= 0) memcpy(&eve, reinterpret_cast<uint8_t*>(p.pawn) + off, 4);
        if (off >= 0 && eve < 20.f) {
            const float full = 100.f;
            memcpy(reinterpret_cast<uint8_t*>(p.pawn) + off, &full, 4);
            Log("grenades: CHEAT autocatch (test aid, logged): EVE %.0f -> 100 for the catch", eve);
        }
    }
    AbilityPress(p);
    if (g_realInput)
        for (auto& [id, m] : g_mirrors)
            if (m.actor == g) m.localUntil = g_now + 1.2f;
    g_catchPressAt = g_now;
    g_pressTarget = g;
    // Input mode: a click. Telekinesis acts on the button-up (TelekinesisAbility.ShouldUseAbilityOnRelease = true:
    // the grab is aimed at the release), so the 1.5 s hold of 9b5f2dc grabbed nowhere near the grenade.
    // input mode: keeps the crosshair on the grenade until well after the button-up (the guest cast came 0.5 s after
    // the press, 19:09:43, and missed with the aim held only 0.25 s)
    g_catchReleaseAt = g_now + (g_realInput ? 1.5f : 0.25f);  // input mode: held up to 1.5 s for the pull
    Log("grenades: CHEAT autocatch: Telekinesis at %s %.0f uu away (at %.0f,%.0f,%.0f: yaw %d pitch %d)", ObjectName(g).c_str(), d,
        here.X, here.Y, here.Z, r.Yaw, r.Pitch);
    {   // ShockProjectile.IsAffectedByTelekinesis = !bHidden && Physics == 1 && bCanBeCaughtByTelekinesis
        static int dumps = 0;
        if (dumps++ < 6) {
            std::string st;
            for (auto& l : DescribeProperties(g, "Physics")) if (l.find(".Physics ") != std::string::npos) st += l + "; ";
            for (auto& l : DescribeProperties(g, "bHidden")) st += l + "; ";
            for (auto& l : DescribeProperties(g, "CaughtByTelekinesis")) st += l + "; ";
            Log("grenades: autocatch target state: %s", st.c_str());
            if (dumps == 1) {
                LocalPlayer lp = ReadLocalPlayer();
                for (auto& l : DescribeProperties(lp.controller, "Foc")) Log("grenades:   controller %s", l.c_str());
            }
        }
    }
}

float HealthOf(void* a) {
    const int off = a ? FindPropertyOffset(a, "Health") : -1;
    if (off < 0) return 0.f;
    float v = 0.f;
    __try {
        v = *reinterpret_cast<const float*>(reinterpret_cast<uintptr_t>(a) + off);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        v = 0.f;
    }
    return v;
}
// A caught grenade thrown back is the thrower's now: its blast's native hits are recorded as this player's
// (combat.cpp FromLocalPlayer reads Instigator/Damager). Set at the throw, not the catch: a Damager change while
// it flew to the hand made Molotovs burst in the hand.
void MarkThrownBack(const LocalPlayer& p, void* g) {
    if (!g || Gone(g)) return;
    SetObjectProp(g, "Instigator", p.pawn);
    SetObjectProp(g, "Damager", p.pawn);
    ClearPlayerHoming(g);
    // Owner too: a projectile does not collide with its Owner; a throw from inside the thrower's cylinder burst
    // about 130 uu ahead otherwise (test 2026-12-24).
    void* pawn = p.pawn;
    if (FunctionParmsSize(g, L"SetOwner") == 4) CallFunction(g, L"SetOwner", &pawn, sizeof(pawn));
}
// Autocatch, second half: 0.8 s after the catch, aim at the nearest live enemy pawn within 2000 uu (not a player
// or a puppet, not the players' friend) and press the ability again, which throws the held object.
void AutoThrowStep(const LocalPlayer& p) {
    if (!g_autoCatch || !g_held) return;
    static FVector s_last{};
    static float s_releasedAt = -1.f;
    if (Gone(g_held)) {
        static void* s_logged = nullptr;
        if (s_logged != g_held) {
            s_logged = g_held;
            const FVector eye{p.location.X, p.location.Y, p.location.Z + 60.f};
            std::string nearBy;
            for (auto& [d, a] : FindNearestActors("Pawn", s_last, 3)) {
                char b[128];
                snprintf(b, sizeof(b), "%s%s %.0f uu", nearBy.empty() ? "" : ", ", ObjectName(a).c_str(), d);
                nearBy += b;
            }
            Log("grenades: autocatch: held grenade gone %.1f s after the catch (%s, %.2f s after the release); last seen %.0f uu "
                "from the eye; pawns nearest that spot: %s",
                g_now - g_heldAt, g_thrown ? "thrown" : "not thrown yet", s_releasedAt > 0.f ? g_now - s_releasedAt : -1.f,
                Dist(s_last, eye), nearBy.c_str());
        }
        s_releasedAt = -1.f;
        g_held = nullptr;
        return;
    }
    s_last = ActorLocation(g_held);
    if (g_thrown && s_releasedAt < 0.f) s_releasedAt = g_now;
    static float s_throwAt = -1.f;
    static int s_tries = 0;
    if (!g_thrown) s_tries = 0;
    static void* s_tgt = nullptr;
    if (g_thrown && g_realInput && g_catchReleaseAt > 0.f && s_tgt && !Gone(s_tgt)) {
        // input mode: the throw is the button-up 0.12 s later; keep the crosshair on the target until then
        const FVector e{p.location.X, p.location.Y, p.location.Z + 60.f}, t = ActorLocation(s_tgt);
        const float tx = t.X - e.X, ty = t.Y - e.Y, tz = t.Z - e.Z;
        FRotator r{};
        r.Yaw = static_cast<int32_t>(atan2f(ty, tx) * 65536.f / 6.2831853f) & 0xFFFF;
        r.Pitch = static_cast<int32_t>(atan2f(tz, sqrtf(tx * tx + ty * ty)) * 65536.f / 6.2831853f) & 0xFFFF;
        if (g_realInput) SetViewRotationLocked(r, 120); else SetViewRotation(r);
        SetActorRotation(p.pawn, FRotator{0, r.Yaw, 0});
    }
    if (g_thrown) {
        // Still held a second after the release (the release alone did not throw): press again (a click throws).
        if (g_now - s_throwAt > 1.f && s_tries < 3 && GetBoolProp(g_held, "IsCurrentHeldByTelekinesis") == 1) {
            ++s_tries;
            s_throwAt = g_now;
            if (g_realInput) InjectMouseClick(0, 150);
            else {
                AbilityPress(p);
                g_catchReleaseAt = g_now + 0.1f;
            }
            Log("grenades: CHEAT autocatch: still held after the release: ability pressed again (try %d)", s_tries);
        }
        return;
    }
    {   // at the hand (within 160 uu of the eye) or 2.5 s after the catch
        const FVector e{p.location.X, p.location.Y, p.location.Z + 60.f};
        if (Dist(ActorLocation(g_held), e) > 160.f && g_now - g_heldAt < 2.5f) return;
        if (g_now - g_heldAt < 0.4f) return;
    }
    s_throwAt = g_now;
    const FVector eye{p.location.X, p.location.Y, p.location.Z + 60.f};
    void* tgt = nullptr;
    if (!g_throwAtName.empty()) {
        for (void* a : FindObjectsOfClass("Actor", "", 30000))
            if (a && !Gone(a) && (_stricmp(ObjectName(a).c_str(), g_throwAtName.c_str()) == 0 ||
                                  _stricmp(GetNameProp(a, "Label").c_str(), g_throwAtName.c_str()) == 0)) {
                tgt = a;
                break;
            }
        if (tgt && Dist(ActorLocation(tgt), p.location) > 2500.f) tgt = nullptr;
    }
    for (auto& [d, a] : FindNearestActors("Pawn", p.location, 64)) {
        if (tgt) break;
        if (d > 2000.f) break;
        if (a == p.pawn || IsA(a, "ShockPlayer") || PuppetOwnerOf(a) >= 0 || Gone(a)) continue;
        const std::string cn = ClassName(a);  // Little Sisters, cameras and turrets are not the target
        if (cn.find("Gatherer") != std::string::npos || cn.find("Camera") != std::string::npos) continue;
        // Shift 42: ShockAIScout is the level's invisible path-building pawn (health 200); throws went at it.
        if (cn.find("Scout") != std::string::npos || GetBoolProp(a, "bHidden") == 1) continue;
        if (HealthOf(a) <= 0.f || AutoCombatIsPlayersFriend(a)) continue;
        tgt = a;
        break;
    }
    if (!tgt) {
        if (g_now - g_heldAt > 6.f) g_held = nullptr;
        return;
    }
    s_tgt = tgt;
    const FVector t = ActorLocation(tgt);
    const float dx = t.X - eye.X, dy = t.Y - eye.Y, dz = t.Z - eye.Z;
    FRotator r{};
    r.Yaw = static_cast<int32_t>(atan2f(dy, dx) * 65536.f / 6.2831853f) & 0xFFFF;
    r.Pitch = static_cast<int32_t>(atan2f(dz, sqrtf(dx * dx + dy * dy)) * 65536.f / 6.2831853f) & 0xFFFF;
    if (g_realInput) SetViewRotationLocked(r, 120); else SetViewRotation(r);
    SetActorRotation(p.pawn, FRotator{0, r.Yaw, 0});
    // Input mode too (19:50:33, host: an unmarked throw burst 59 uu from the eye, beside the thrower's own body; the
    // marking also makes the blast's hits this player's for the damage credit)
    {   // research (Shift 40): every property of the held projectile once per class and kind, then its impact state
        // (31 of 31 throws of a caught mirror burst 10-20 ms after the release, beside the thrower; so did real ones)
        static std::set<std::string> s_thrownDumped;
        auto ow = g_owned.find(g_held);
        const char* kind = ow == g_owned.end() ? "untracked" : ow->second.enemy ? "real" : "from a mirror";
        if (s_thrownDumped.insert(ClassName(g_held) + kind).second)
            for (auto& l : DescribeProperties(g_held, "")) Log("grenades: throwdump (%s) %s: %s", kind, ClassName(g_held).c_str(), l.c_str());
        int lock = -1;
        const int lo = FindPropertyOffset(g_held, "ExplosionLock");
        if (lo >= 0) Rd(U(g_held) + lo, lock);
        void* lhm = GetObjectProp(g_held, "LastHitMaterial");
        Log("grenades: before the throw (%s): impacted %d, last hit %s, explosion lock %d; %s", kind, GetBoolProp(g_held, "AlreadyTriggeredWeaponImpacted"),
            lhm ? ObjectName(lhm).c_str() : "None", lock, FuseText(g_held).c_str());
    }
    if (g_markOnThrow) MarkThrownBack(p, g_held);  // first: a grenade can burst inside the throw call (an enemy in reach)
    AbilityRelease(p);  // the release throws what Telekinesis holds (input mode: the held button goes up)
    if (Gone(g_held)) Log("grenades: the held grenade burst inside the release call");
    if (g_realInput) {
        g_catchReleaseAt = -1.f;
        SetViewRotationLocked(r, 300);  // the button-up reaches the game on the next read: keep the aim
    }
    g_thrown = true;
    Log("grenades: CHEAT autocatch: threw the caught grenade at %s (%.0f uu, health %.0f); it was %.0f uu from the eye", ObjectName(tgt).c_str(),
        Dist(t, eye), HealthOf(tgt), Dist(ActorLocation(g_held), eye));
}

// The late catch is worth waiting for: this player has Telekinesis in hand and the mirror is near.
bool LingerOk(const Mirror& mr) {
    LocalPlayer p = ReadLocalPlayer();
    void* ab = p.pawn ? GetObjectProp(p.pawn, "ActiveAbility") : nullptr;
    if (!ab || ObjectName(ab).find("Telekinesis") == std::string::npos) return false;
    return Dist(ActorLocation(mr.actor), p.location) < 1500.f;
}
// A mirror that is done here goes; one that outlives its Destroy is parked (see the kGone handler).
void ParkOrDestroy(Mirror& mr, uint32_t id) {
    DestroyActorNow(mr.actor);
    if (Gone(mr.actor)) return;
    g_ignore.insert(mr.actor);
    SetBoolProp(mr.actor, "bHidden", true);
    ActorSetCollision(mr.actor, false, false);
    SetObjectProp(mr.actor, "DamageFactoryClass", nullptr);
    SetVel(mr.actor, FVector{0.f, 0.f, 0.f});
    MoveActorTo(mr.actor, FVector{0.f, 0.f, -250000.f}, true);
    static int s_logged = 0;
    if (s_logged++ < 6) Log("grenades: mirror #%08x outlived its Destroy here: parked (ignored, hidden, no collision)", id);
}
// Our claim on a mirror lost (another player's catch came first, or the grenade burst at its owner): our copy goes.
void DropClaimed(Mirror& m, const char* why) {
    if (g_held == m.actor) {
        LocalPlayer p = ReadLocalPlayer();
        if (p.pawn) AbilityRelease(p);
        g_held = nullptr;
        g_thrown = false;
        g_catchReleaseAt = -1.f;
    }
    if (!Gone(m.actor)) g_vanished.push_back({ActorLocation(m.actor), GetObjectProp(m.actor, "Instigator"), g_now});
    DestroyActorNow(m.actor);
    Log("grenades: claim lost (%s): our caught copy dropped", why);
}
// The owner agreed: the mirror our Telekinesis holds is ours now (a new grenade streamed from our body).
void GrantClaim(uint32_t id, Mirror& m) {
    const FVector here = ActorLocation(m.actor);
    ++g_caught;
    Log("grenades: caught %s (mirror #%08x from player %u) with Telekinesis: owner agreed after %.0f ms; this copy owns it now",
        ObjectName(m.actor).c_str(), id, m.from, (g_now - m.claimAt) * 1000.f);
    Owned o;
    o.actor = m.actor;
    o.id = (static_cast<uint32_t>(LocalPlayerId()) << 24) | (++g_counter & 0xFFFFFF);
    o.cls = ClassName(m.actor);
    o.last = here;
    o.since = g_now;
    o.caughtHere = true;
    g_owned[m.actor] = o;
    ClearPlayerHoming(m.actor);
    if (m.hasProps) ApplyProps(m.actor, m.props, true);  // its impact bools now, and a fuse that outlasts the throw
    // Shift 43 (5-Hephaestus): a guest's thrown-back crawler hook hit only as a ThrownObject impact, never with its
    // Telekinesis set (TKCeilingCrawlerRangedWeaponStimuliSet) as the host's own catches do. The mirror carried our copy
    // of the thrower as its Instigator, where the owner's AI projectile has none (the thrower is only its Damager); a
    // projectile's touch skips its Instigator, so the hook thrown back at its own crawler never touched it. Granted, it
    // takes the owner's Instigator (None) back.
    if (m.hasProps && m.props.instNone && GetObjectProp(m.actor, "Instigator")) SetObjectProp(m.actor, "Instigator", nullptr);
    Log("grenades: granted %s: %s; Instigator %s, Damager %s, caught flag %d", ObjectName(m.actor).c_str(), FuseText(m.actor).c_str(),
        GetObjectProp(m.actor, "Instigator") ? ObjectName(GetObjectProp(m.actor, "Instigator")).c_str() : "None",
        GetObjectProp(m.actor, "Damager") ? ObjectName(GetObjectProp(m.actor, "Damager")).c_str() : "None",
        GetBoolProp(m.actor, "HasBeenCaughtByTelekinesis"));
    // Damager/Instigator are left to the game's own catch (third test: setting Damager = the player at the
    // catch made the Molotov burst 0.3 s later in the hand).
    Send(kSpawn, o.id, m.actor, here, o.cls, "player", true);
}

// Receiver side: a mirror our Telekinesis took leaves the streamed path and comes to the eye.
void MirrorFrame(const LocalPlayer& p) {
    const FVector eye{p.location.X, p.location.Y, p.location.Z + 60.f};
    void* ab = GetObjectProp(p.pawn, "ActiveAbility");
    const bool tkActive = ab && ObjectName(ab).find("Telekinesis") != std::string::npos;
    void* tkTarget = tkActive ? GetObjectProp(ab, "Target") : nullptr;
    {   // Telekinesis in hand: the host may hold its grenades' hits on our body for a late catch (kLateCatchWindow)
        static float s_readyAt = -10.f;
        if (tkActive && !IsHost() && g_now - s_readyAt > 1.f) {
            s_readyAt = g_now;
            Send(kTkReady, 0, nullptr, p.location, "", "1", false, kToHost);
        }
    }
    for (auto it = g_mirrors.begin(); it != g_mirrors.end();) {
        Mirror& m = it->second;
        if (m.lingerUntil > 0.f && !m.caught && g_now > m.lingerUntil && !Gone(m.actor)) {
            Log("grenades: mirror #%08x: not caught in the late-catch window: removed", it->first);
            g_vanished.push_back({ActorLocation(m.actor), GetObjectProp(m.actor, "Instigator"), g_now});
            ParkOrDestroy(m, it->first);
            it = g_mirrors.erase(it);
            continue;
        }
        if (Gone(m.actor)) {  // exploded here (its damage is dropped: see GrenadeHitIsMirrors)
            if (!m.caught && m.inst) g_vanished.push_back({m.lastLoc, m.inst, g_now});  // lingering blast damage
            if (m.caught) Log("grenades: mirror #%08x burst here while our claim was pending", it->first);
            it = g_mirrors.erase(it);
            continue;
        }
        if (m.caught) {  // claim pending: the owner answers with "taken" or "gone"
            if (g_now - m.claimAt > 2.5f) {
                DropClaimed(m, "no answer from the owner in 2.5 s");
                it = g_mirrors.erase(it);
                continue;
            }
            ++it;
            continue;
        }
        if (g_now - m.lastAt > 3.f && m.lingerUntil < 0.f) {
            Log("grenades: mirror #%08x: no state from player %u for 3 s: removed", it->first, m.from);
            DestroyActorNow(m.actor);
            it = g_mirrors.erase(it);
            continue;
        }
        const FVector here = ActorLocation(m.actor);
        m.lastLoc = here;
        AutoCatchStep(p, m.actor, here, eye);
        if (!m.grabSent && ((tkActive && tkTarget == m.actor) || (g_pressTarget == m.actor && g_now - g_catchPressAt < 0.3f))) {
            m.grabSent = true;
            Send(kGrab, it->first, nullptr, here, ClassName(m.actor), "", true, m.from);
            Log("grenades: our Telekinesis grab began on %s (mirror #%08x from player %u, %.0f uu from the eye): owner told", ObjectName(m.actor).c_str(),
                it->first, m.from, Dist(here, eye));
        }
        // Caught: the projectile's own flags (ShockProjectile.IsCurrentHeldByTelekinesis / HasBeenCaughtByTelekinesis),
        // or it left the streamed path and came to the eye while our Telekinesis is in hand.
        // 2026-12-26 (Shift 39): the path test alone took a rocket the host's Telekinesis was pulling past this
        // player (245 uu from a guest who never cast): it needs Telekinesis active, and aimed at it if it has a target.
        const bool held = HeldByTk(m.actor);
        const bool pulled = tkActive && (!tkTarget || tkTarget == m.actor) && Dist(here, eye) < 260.f && Dist(here, m.sent) > 120.f;
        // input mode: the flags only (a grenade flying past the eye matched the distance test, 19:41:16)
        if (held || (!g_realInput && pulled)) {
            m.caught = true;
            m.claimAt = g_now;
            Send(kCaught, it->first, nullptr, here, ClassName(m.actor), "", true);
            Log("grenades: claim: our Telekinesis took %s (mirror #%08x from player %u) at %.0f uu from the eye (%s)%s: owner asked",
                ObjectName(m.actor).c_str(), it->first, m.from, Dist(here, eye), held ? "flags" : "pulled to the eye",
                m.lingerUntil > 0.f ? ", late: after its burst at the owner" : "");
            if (g_autoCatch) {
                // Keep the button held: the release is the throw (a click let each grenade go 0.3 s after the catch).
                // (input mode too: the button stays down until AutoThrowStep lets it go at the target)
                g_catchReleaseAt = -1.f;
                g_held = m.actor;
                g_heldAt = g_now;
                g_thrown = false;
            }
        }
        ++it;
    }
    for (auto it = g_vanished.begin(); it != g_vanished.end();)
        if (g_now - it->at > 0.6f) it = g_vanished.erase(it);
        else ++it;
}

void OnGrenade(uint8_t from, const uint8_t* payload, size_t len) {
    if (!g_on || len < sizeof(GrenMsg)) return;
    GrenMsg m;
    memcpy(&m, payload, sizeof(m));
    m.map[sizeof(m.map) - 1] = m.cls[sizeof(m.cls) - 1] = m.inst[sizeof(m.inst) - 1] = m.data[sizeof(m.data) - 1] = 0;
    if (CurrentMapName() != m.map || !Finite(m.loc) || !Finite(m.vel)) return;
    ++g_rx;
    if (m.kind == kTkReady) {
        if (IsHost()) g_tkReadyAt[from] = g_now;
        return;
    }
    if (m.kind == kGrab) {
        for (auto& [a, o] : g_owned)
            if (o.id == m.id) {
                o.grabBy = from;
                o.grabAt = g_now;
                Log("grenades: player %u's Telekinesis grab began on #%08x (%s)", from, m.id, o.cls.c_str());
                SuspendStep(o);  // now, not at the next owner scan
                break;
            }
        return;
    }
    if (m.kind == kCaught) {
        // A claim on our grenade (its mirror there). We decide: the first catch wins.
        if (static_cast<uint32_t>(m.id >> 24) != LocalPlayerId()) return;  // not ours (a relayed copy)
        for (auto it = g_owned.begin(); it != g_owned.end(); ++it)
            if (it->second.id == m.id) {
                if (it->second.caughtHere && GetBoolProp(it->second.actor, "IsCurrentHeldByTelekinesis") == 1) {
                    Log("grenades: player %u claimed #%08x while our Telekinesis holds it: refused", from, m.id);
                    SendTaken(m.id, LocalPlayerId(), from);
                    return;
                }
                // First claim: ours must not explode here.
                if (it->second.suspended) Log("grenades: #%08x was held in flight for player %u: removed with no blast", m.id, from);
                const int dropped = DropHeldHits(m.id, from);
                Log("grenades: player %u caught #%08x (%s) with Telekinesis: ours removed here%s", from, m.id, it->second.cls.c_str(),
                    dropped ? " (its held hits on that player's body dropped)" : "");
                DestroyActorNow(it->second.actor);
                // the destroy can take a frame: never stream it again (19:36:16, the host re-sent the same actor as a
                // new grenade 14 ms later, so it burst on the guest's screen as well as being caught)
                g_ignore.insert(it->second.actor);
                g_owned.erase(it);
                g_taken[m.id] = from;
                SendTaken(m.id, from);
                return;
            }
        auto t = g_taken.find(m.id);
        auto rg = g_recentGone.find(m.id);
        if (t == g_taken.end() && rg != g_recentGone.end() && rg->second.grabBy == from && g_now - rg->second.at <= kLateCatchWindow + 0.15f) {
            // Late catch: it burst here a moment ago (on that player's body, most likely), but that player's Telekinesis
            // took its mirror inside the window. The catch wins; the blast's held hits on the catcher are dropped.
            const int dropped = DropHeldHits(m.id, from);
            g_taken[m.id] = from;
            SendTaken(m.id, from);
            ++g_lateGranted;
            Log("grenades: player %u caught #%08x (%s) %.0f ms after it burst here: late catch granted, %d held hit(s) on its body dropped",
                from, m.id, rg->second.cls.c_str(), (g_now - rg->second.at) * 1000.f, dropped);
            g_recentGone.erase(rg);
            return;
        }
        if (t != g_taken.end()) {
            Log("grenades: player %u claimed #%08x after player %u caught it: refused", from, m.id, t->second);
            SendTaken(m.id, t->second, from);
        } else {
            Log("grenades: player %u claimed #%08x after it was gone here: refused", from, m.id);
            Send(kGone, m.id, nullptr, m.loc, m.cls, "", true, from);
        }
        return;
    }
    if (m.kind == kTaken) {
        const uint8_t taker = static_cast<uint8_t>(atoi(m.inst));
        auto it = g_mirrors.find(m.id);
        if (it == g_mirrors.end()) return;
        Mirror& mr = it->second;
        if (taker == LocalPlayerId()) {
            if (mr.caught && !Gone(mr.actor)) GrantClaim(m.id, mr);
            else DestroyActorNow(mr.actor);  // not ours to hold (no claim here): the stale mirror goes
            g_mirrors.erase(it);
            return;
        }
        if (mr.caught) {
            char why[64];
            snprintf(why, sizeof(why), "player %u caught #%08x first", taker, m.id);
            DropClaimed(mr, why);
        } else {
            Log("grenades: player %u caught #%08x (%s) with Telekinesis: mirror removed here (the catcher streams it now)", taker, m.id,
                ClassName(mr.actor).c_str());
            if (!Gone(mr.actor)) g_vanished.push_back({ActorLocation(mr.actor), GetObjectProp(mr.actor, "Instigator"), g_now});
            DestroyActorNow(mr.actor);
        }
        g_mirrors.erase(it);
        return;
    }
    if (m.kind == kSpawn) {
        if (g_mirrors.count(m.id)) return;
        // 2026-12-24 (first test: the guest crashed at exe+0x266e9b reading [0x30] 0.7 s after a mirror with no
        // Damager spawned): a mirror needs our copy of the thrower as its Damager, else it is not shown.
        void* thrower = !strcmp(m.inst, "player") ? PuppetActor(from)  // a player's caught grenade: its body throws it
                        : m.inst[0]                 ? RepFindByHostPath(m.inst)
                                                    : nullptr;
        if (!thrower && m.inst[0]) thrower = FindObjectByPath(m.inst);
        if (!thrower || Gone(thrower)) {
            static int said = 0;
            if (said++ < 20) Log("grenades: #%08x (%s) from player %u: thrower '%s' not here: not shown", m.id, m.cls, from, m.inst);
            return;
        }
        if (!g_mirrorSpawn) {
            static int said = 0;
            if (said++ < 5) Log("grenades: #%08x (%s) from player %u: mirror spawning off (research)", m.id, m.cls, from);
            return;
        }
        // Second test (exe+0x6e5780 reading [0x10] right after the spawn): the projectile reads its ProjectileData
        // (the thrower's ammo object), which a bare spawn leaves None. Ours of the same class is used.
        // An instance of that class here, else its class default object (a replica's weapon may have no ammo object;
        // the projectile only reads its settings).
        void* data = nullptr;
        bool cdo = false;
        if (m.data[0])
            for (void* o : FindObjectsOfClass(m.data, "", 64)) {
                if (!o) continue;
                const bool d = ObjectName(o).find("Default__") != std::string::npos;
                if (!data || (cdo && !d)) data = o, cdo = d;
                if (!d) break;
            }
        if (!data && m.data[0]) {
            static std::map<std::string, void*> made;  // one per ammo class per session (transient, never freed)
            void*& d = made[m.data];
            if (!d || !ObjectInGObjects(d) || ClassName(d) != m.data) {
                d = ConstructObjectOfClass(FindLoadedClass(m.data));
                Log("grenades: constructed a %s for mirrors: %s", m.data, d ? ObjectName(d).c_str() : "FAILED");
            }
            data = d;
        }
        if (!data)  // any grenade ammo object here (the mirror's damage is dropped anyway; it needs the settings)
            for (void* o : FindObjectsOfClass("Object", "GrenadeWeaponAmmo", 64))
                if (o && ObjectName(o).find("Default__") == std::string::npos && ClassName(o).find("Ammo") != std::string::npos) {
                    data = o;
                    break;
                }
        if (!data) {
            static int said = 0;
            if (said < 3) {
                std::set<std::string> seen;
                std::string have;
                for (void* o : FindObjectsOfClass("Object", "Ammo", 2000)) {
                    const std::string c = o ? ClassName(o) : std::string();
                    if (c.find("Ammo") == std::string::npos || c.find("AnimNotify") != std::string::npos || !seen.insert(c).second) continue;
                    if (have.size() < 900) have += c + "(" + ObjectName(o) + ") ";
                }
                Log("grenades: ammo objects here: %s (class %s loaded: %d)", have.c_str(), m.data, FindLoadedClass(m.data) != nullptr);
            }
            if (said++ < 20) Log("grenades: #%08x (%s): no %s object here: not shown", m.id, m.cls, m.data[0] ? m.data : "ProjectileData");
            return;
        }
        void* cls = FindLoadedClass(m.cls);
        void* a = cls ? SpawnActorOfClass(cls, m.loc, m.rot) : nullptr;
        if (!a) {
            static std::set<std::string> said;
            if (said.insert(m.cls).second) Log("grenades: cannot spawn a %s here (class %s): grenade #%08x not shown", m.cls, cls ? "loaded" : "not loaded", m.id);
            return;
        }
        void* inst = thrower;
        SetObjectProp(a, "ProjectileData", data);
        SetObjectProp(a, "Damager", inst);
        SetObjectProp(a, "Instigator", inst);
        SetVel(a, m.vel);
        Mirror mr;
        mr.actor = a;
        mr.inst = inst;
        mr.lastLoc = m.loc;
        mr.from = from;
        mr.sent = m.loc;
        mr.lastAt = g_now;
        if (len >= sizeof(GrenMsg) + sizeof(GrenProps)) {
            memcpy(&mr.props, payload + sizeof(GrenMsg), sizeof(GrenProps));
            mr.hasProps = mr.props.magic == kPropsMagic;
            if (mr.hasProps) ApplyProps(a, mr.props, false);
        }
        g_mirrors[m.id] = mr;
        ++g_spawned;
        Log("grenades: player %u threw #%08x (%s, thrower %s): mirror %s here (data %s; %s: %s)", from, m.id, m.cls,
            inst ? ObjectName(inst).c_str() : "-", ObjectName(a).c_str(), ObjectName(data).c_str(),
            mr.hasProps ? "owner's settings" : "no settings sent", FuseText(a).c_str());
        return;
    }
    auto it = g_mirrors.find(m.id);
    if (it == g_mirrors.end()) return;
    Mirror& mr = it->second;
    if (m.kind == kGone) {
        if (mr.caught && !Gone(mr.actor)) {
            char why[64];
            snprintf(why, sizeof(why), "#%08x burst at player %u before our catch reached it", m.id, from);
            DropClaimed(mr, why);
        } else if (!Gone(mr.actor) && !mr.caught && mr.lingerUntil < 0.f && LingerOk(mr)) {
            // Late catch (kLateCatchWindow): it burst at the owner, maybe on our body there; ours flies on a moment so
            // our Telekinesis can still take it (the owner grants a claim inside the window).
            mr.lingerUntil = g_now + kLateCatchWindow;
            static int s_said = 0;
            if (s_said++ < 20)
                Log("grenades: #%08x (%s) burst at player %u: ours stays catchable for %.0f ms (Telekinesis in hand, %.0f uu away)", m.id,
                    ClassName(mr.actor).c_str(), from, kLateCatchWindow * 1000.f, Dist(ActorLocation(mr.actor), ReadLocalPlayer().location));
            return;
        } else if (!Gone(mr.actor) && !mr.caught) {
            g_vanished.push_back({ActorLocation(mr.actor), GetObjectProp(mr.actor, "Instigator"), g_now});
            DestroyActorNow(mr.actor);
            // Shift 42 (3-Market): a thrown-back turret RPG's mirror outlived its Destroy here; erased from the
            // mirrors it was then taken for a new enemy grenade (the host streamed it as its own) and its blast hit
            // the turret as that player's puppet. One that is still there is parked: ignored, hidden, no
            // collision, no damage class, far below the map.
            if (!Gone(mr.actor)) {
                g_ignore.insert(mr.actor);
                SetBoolProp(mr.actor, "bHidden", true);
                ActorSetCollision(mr.actor, false, false);
                SetObjectProp(mr.actor, "DamageFactoryClass", nullptr);
                SetVel(mr.actor, FVector{0.f, 0.f, 0.f});
                MoveActorTo(mr.actor, FVector{0.f, 0.f, -250000.f}, true);
                static int s_logged = 0;
                if (s_logged++ < 6) Log("grenades: mirror #%08x outlived its Destroy here: parked (ignored, hidden, no collision)", m.id);
            }
        }
        g_mirrors.erase(it);
        return;
    }
    if (mr.caught || Gone(mr.actor)) return;
    mr.lastAt = g_now;
    if (g_now < mr.localUntil) return;  // our Telekinesis click is pending on it (see AutoCatchStep)
    mr.sent = m.loc;
    MoveActorTo(mr.actor, m.loc, true);
    SetActorRotation(mr.actor, m.rot);
    SetVel(mr.actor, m.vel);
}

void ReleaseHeldHits() {
    for (auto it = g_heldHits.begin(); it != g_heldHits.end();) {
        if (g_now < it->until) {
            ++it;
            continue;
        }
        auto send = std::move(it->send);
        const uint32_t id = it->id;
        const uint8_t pl = it->player;
        it = g_heldHits.erase(it);
        static int s_said = 0;
        if (s_said++ < 20) Log("grenades: no late catch of #%08x by player %u: its held hit on that body sent", id, pl);
        if (send) send();
    }
}
void Frame(float dt) {
    g_now += dt;
    if (TravelFrozen()) return;
    if (!g_on || !IsNetActive()) {
        ReleaseHeldHits();
        return;
    }
    ReleaseHeldHits();
    PERF_SCOPE("grenades");
    static std::string s_map;
    const std::string map = CurrentMapName();
    if (map != s_map) {
        s_map = map;
        g_owned.clear();
        g_mirrors.clear();
        g_ignore.clear();
        g_vanished.clear();
        g_taken.clear();
    }
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn) return;
    // A mirror that vanished on its own (exploded here before "gone" came) leaves its blast window too.
    for (auto& [id, m] : g_mirrors)
        if (Gone(m.actor) && !m.caught) g_vanished.push_back({m.sent, nullptr, g_now});
    OwnerFrame(p);
    MirrorFrame(p);
    // The release of the catch press runs here too while a grenade is held (AutoCatchStep only runs per mirror).
    if (g_catchReleaseAt > 0.f && g_now >= g_catchReleaseAt) {
        AbilityRelease(p);
        g_catchReleaseAt = -1.f;
    }
    AutoThrowStep(p);
    // Input-mode diagnostics: what Telekinesis does after an injected click (state 0 = idle; Target = what it pulls)
    if (g_autoCatch && g_realInput && g_catchPressAt > 0.f) {
        static float s_probeAt = -1.f;
        static int s_probes = 0;
        if (g_now - g_catchPressAt < 0.05f) s_probes = 0;
        const float since = g_now - g_catchPressAt;
        if (s_probes < 4 && since > 0.2f * (s_probes + 1) && g_now - s_probeAt > 0.15f) {
            s_probeAt = g_now;
            ++s_probes;
            void* ab = GetObjectProp(p.pawn, "ActiveAbility");
            int32_t st[2] = {-1, 0};
            if (ab && ObjectName(ab).find("Telekinesis") != std::string::npos) CallFunction(ab, L"GetState", st, sizeof(st));
            void* tgt = ab ? GetObjectProp(ab, "Target") : nullptr;
            const CameraView cv = ReadCamera();
            Log("grenades: autocatch probe +%.1f s: %s state %d target %s; camera (%.0f,%.0f,%.0f) yaw %d pitch %d", since,
                ab ? ObjectName(ab).c_str() : "None", st[0], tgt ? ObjectName(tgt).c_str() : "None", cv.location.X, cv.location.Y,
                cv.location.Z, cv.rotation.Yaw & 0xFFFF, cv.rotation.Pitch & 0xFFFF);
        }
    }
}
}  // namespace

bool GrenadeHoldPuppetHit(uint8_t player, const FVector& victimLoc, std::function<void()> send) {
    if (!g_on || !IsHost() || !send) return false;
    auto r = g_tkReadyAt.find(player);
    if (r == g_tkReadyAt.end() || g_now - r->second > 2.5f) return false;  // no Telekinesis in that player's hand
    uint32_t id = 0;
    float best = 1e9f;
    for (auto& [a, o] : g_owned) {
        if (!o.enemy || o.caughtHere || o.grabBy != player || g_now - o.grabAt > 1.f) continue;  // only a grabbed one
        float rad = 0.f;
        if (!GetF(a, "OuterDamageRadius", rad) || rad < 100.f) rad = 100.f;
        const FVector at = Gone(a) ? o.last : ActorLocation(a);
        const float d = Dist(at, victimLoc);
        if (d <= rad + 250.f && d < best) best = d, id = o.id;
    }
    for (auto& [gid, g] : g_recentGone)
        if (g.grabBy == player && g_now - g.at <= 0.15f && Dist(g.loc, victimLoc) < 600.f && Dist(g.loc, victimLoc) < best) best = Dist(g.loc, victimLoc), id = gid;
    if (!id) return false;
    g_heldHits.push_back(HeldHit{id, player, g_now + kLateCatchWindow, std::move(send)});
    ++g_hitsHeld;
    static int s_said = 0;
    if (s_said++ < 30)
        Log("grenades: a hit on player %u's body by #%08x (%.0f uu off) held %.0f ms: that player may still catch it", player, id, best,
            kLateCatchWindow * 1000.f);
    return true;
}
bool GrenadeHitIsMirrors(void* victim, void* damager) {
    if (!g_on || g_mirrors.empty() && g_vanished.empty()) return false;
    if (damager && IsMirror(damager)) {
        ++g_dropped;
        return true;
    }
    // Shift 42 (3-Market): a mirror of another player's thrown-back turret RPG burst here before its "gone" came; its
    // blast hit our turret with the mirror's Instigator (that player's puppet) as the damager, set Deck3RPGTurret: the
    // turret lost 300 here and died here as that player's kill, while the thrower's own copy sent its real hit too.
    // A hit by a live mirror's instigator near that mirror is the mirror's (replays of the owner's hit run with the
    // script hooks suppressed and are kept).
    if (victim && damager && !ScriptHooksSuppressed())
        for (auto& [id, m] : g_mirrors)
            if (!m.caught && m.inst == damager &&
                Dist(ActorLocation(victim), Gone(m.actor) ? m.lastLoc : ActorLocation(m.actor)) < 900.f) {
                ++g_dropped;
                return true;
            }
    if (victim)
        for (auto& v : g_vanished)
            if ((damager == nullptr || damager == v.inst) && Dist(ActorLocation(victim), v.loc) < 900.f) {
                ++g_dropped;
                return true;
            }
    return false;
}

bool GrenadeAutoCatchOn() { return g_autoCatch; }
std::string g_dmgTrace;
bool GrenadeDmgTrace(void* victim) { return !g_dmgTrace.empty() && victim && ObjectName(victim).find(g_dmgTrace) != std::string::npos; }

bool GrenadesCommand(const char* line) {
    if (strncmp(line, "grenades", 8) != 0) return false;
    const char* a = line + 8;
    while (*a == ' ') ++a;
    if (!strcmp(a, "on") || !strcmp(a, "off")) g_on = a[1] == 'n';
    if (!strncmp(a, "mirror ", 7)) g_mirrorSpawn = !strcmp(a + 7, "on");
    if (!strncmp(a, "dmgtrace ", 9)) {
        g_dmgTrace = strcmp(a + 9, "off") ? a + 9 : "";
        Log("grenades: damage trace '%s'", g_dmgTrace.c_str());
    }
    if (!strncmp(a, "autocatch ", 10)) {
        g_autoCatch = strcmp(a + 10, "off") != 0;
        g_markOnThrow = strcmp(a + 10, "nomark") != 0;
        g_realInput = strncmp(a + 10, "input", 5) == 0;
        const char* at = strstr(a + 10, " at ");
        g_throwAtName = at ? at + 4 : "";
        if (!g_throwAtName.empty()) Log("grenades: autocatch throws at '%s'", g_throwAtName.c_str());
    }
    Log("grenades: autocatch %d", g_autoCatch);
    Log("grenades: mirror spawning %d;", g_mirrorSpawn);
    Log("grenades: %s; owned now %u, mirrors now %u; sent %u, received %u, mirrors spawned %u, caught %u, mirror hits dropped %u; late catches granted %u, body hits held %u / dropped %u",
        g_on ? "on" : "off", static_cast<unsigned>(g_owned.size()), static_cast<unsigned>(g_mirrors.size()), g_tx, g_rx, g_spawned,
        g_caught, g_dropped, g_lateGranted, g_hitsHeld, g_hitsDropped);
    return true;
}

void StartGrenades() {
    g_on = GetPrivateProfileIntW(L"Coop", L"GrenadeSync", 1, ConfigPath().c_str()) != 0;
    g_mirrorSpawn = GetPrivateProfileIntW(L"Coop", L"GrenadeMirrors", 1, ConfigPath().c_str()) != 0;
    RegisterMsgHandler(kMsgGrenade, &OnGrenade);
    MarkMsgTravelFragile(kMsgGrenade);
    AddLevelChangeHook(&GrenadesDropForTravel);
    AddFrameCallback(&Frame);
    Log("grenades: GrenadeSync=%d (message 180)", g_on);
}
void GrenadesDropForTravel() {
    int n = 0;
    for (auto& [id, m] : g_mirrors)
        if (m.actor && !Gone(m.actor)) DestroyActorNow(m.actor), ++n;
    const bool holding = g_held || g_catchPressAt > 0.f || g_catchReleaseAt > 0.f;
    if (holding) {
        LocalPlayer p = ReadLocalPlayer();
        if (p.pawn) AbilityRelease(p);
    }
    g_mirrors.clear();
    g_owned.clear();
    g_ignore.clear();
    g_vanished.clear();
    g_taken.clear();
    for (auto& h : g_heldHits)  // the held hits still count (the level is changing, no catch can come now)
        if (h.send) h.send();
    g_heldHits.clear();
    g_recentGone.clear();
    g_held = nullptr;
    g_thrown = false;
    g_catchPressAt = g_catchReleaseAt = -1.f;
    Log("grenades: travel: %d mirror(s) destroyed, lists cleared%s", n, holding ? ", catch released" : "");
}
}  // namespace coop
