// Telekinesis prop sync: see tkprops.h.
//
// Owner side (the copy whose player casts Telekinesis):
//   - TelekinesisAbility.TelekinesesStartTime changes when a pull starts (research 2026-12-23: its Target property
//     stays None in this build, so the pulled prop is found by motion). For 1.5 s after the start, the Havok prop
//     (Physics 1, not a pawn) within 2500 uu that moves most toward the player's eye is taken as the pulled one.
//   - While owned: every 50 ms a state (path, location, rotation, velocity from the last two samples) goes out.
//     The prop is "held" while it stays within 450 uu of the eye; after it leaves that (the throw) it is streamed
//     3 s more. It stops at rest (under 30 uu/s for 0.5 s after the throw) or after 10 s; the last state goes out
//     reliably with the "final" flag.
// Receiver side:
//   - The prop is moved with FarMoveActor (no collision check) to the sent location and rotation, and its Havok
//     body gets the sent velocity (HavokSetLinearVelocity), so between packets it keeps flying the same way.
//   - Final state: one last placement + velocity, then it is the local physics' again.
// Identity: the level object path (props placed in the map have the same name on every copy). Props a
// TelekinesisActorSpawner made at run time can have different names; those are skipped by the receiver
// when the path does not resolve (logged once per path).
#include "tkprops.h"

#include <windows.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "config.h"
#include "engine.h"
#include "log.h"
#include "net.h"
#include "perf.h"
#include "worldsync.h"

namespace coop {
namespace {
constexpr uint8_t kMsgTkProp = 179;
constexpr uintptr_t kActLocation = 0x1D8;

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
FRotator Rot(const void* a) {
    FRotator r{};
    static int off = -1;
    if (off < 0) off = FindPropertyOffset(a, "Rotation");
    if (off >= 0) Rd(U(a) + off, r);
    return r;
}
FVector Sub(const FVector& a, const FVector& b) { return {a.X - b.X, a.Y - b.Y, a.Z - b.Z}; }
float Len(const FVector& v) { return sqrtf(v.X * v.X + v.Y * v.Y + v.Z * v.Z); }
float Dist(const FVector& a, const FVector& b) { return Len(Sub(a, b)); }
bool Finite(const FVector& v) { return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z); }

bool Deleted(const void* a) { return !a || GetBoolProp(a, "bDeleteMe") == 1; }
bool IsHavokProp(void* a) {
    // Projectiles (a caught grenade) are grenades.cpp's: their names differ per copy, so a path could hit another one.
    if (!a || IsA(a, "Pawn") || IsA(a, "Controller") || IsA(a, "ShockProjectile")) return false;
    const int off = FindPropertyOffset(a, "Physics");
    uint32_t ph = 0;
    if (off < 0 || !Rd(U(a) + off, ph) || (ph & 0xFF) != 1) return false;  // PHYS_Havok
    return GetBoolProp(a, "bDeleteMe") != 1 && GetBoolProp(a, "bHidden") != 1;
}
float FProp(const void* o, const char* n, float def) {
    const int off = o ? FindPropertyOffset(o, n) : -1;
    float v = def;
    return off >= 0 && Rd(U(o) + off, v) ? v : def;
}

#pragma pack(push, 1)
struct TkMsg {
    uint8_t final;  // 1: last state of this throw
    uint8_t held;   // 1: still held in front of the owner
    FVector loc;
    FRotator rot;
    FVector vel;
    char map[32];
    char path[96];
    // 2026-12-24: for props whose path differs per copy (a TelekinesisActorSpawner's, dropped loot, broken pieces):
    // the class and where the pull started; the receiver takes its own prop of that class nearest that spot.
    char cls[48];
    FVector origin;
};
#pragma pack(pop)

bool g_on = true;
float g_now = 0.f;

// Owner state.
void* g_tkAbility = nullptr;
float g_lastStart = -1.f;
float g_acquireUntil = -1.f;
std::map<void*, FVector> g_candLast;  // prop -> location at the previous sample (acquire window)
std::map<void*, FVector> g_candFirst;  // prop -> location at the first sample of the acquire window
struct Owned {
    void* actor = nullptr;
    std::string path;
    FVector last{};
    float lastAt = 0.f, since = 0.f, thrownAt = -1.f, restSince = -1.f, sendAt = 0.f;
    unsigned sent = 0;
    float maxSpeed = 0.f;
    FVector lastVel{};
    FVector origin{};
    std::string cls;
} g_own;

// Receiver state.
struct Remote {
    void* actor = nullptr;
    float lastAt = 0.f;
    unsigned got = 0;
    uint8_t from = 0;
};
std::map<std::string, Remote> g_remote;
std::set<std::string> g_unresolved;
unsigned g_rxMoves = 0, g_txMsgs = 0, g_owns = 0;

FVector Eye(const LocalPlayer& p) { return FVector{p.location.X, p.location.Y, p.location.Z + 60.f}; }

void* FindLocalTkAbility(void* pawn) {
    // Audit 2026-12-27: Ability is not an Actor, so this was a full GObjects walk 4 times a second for every player
    // without Telekinesis (tkprops max ~8 ms per frame). The ability in hand is checked first (a pull needs it there);
    // the rest comes from the object snapshot (a new ability is seen within ~3 s).
    if (void* act = pawn ? GetObjectProp(pawn, "ActiveAbility") : nullptr)
        if (IsA(act, "TelekinesisAbility") && ObjectName(act).find("Default__") == std::string::npos && GetObjectProp(act, "Player") == pawn)
            return act;
    for (const char* cls : {"TelekinesisAbility"}) {
        for (void* a : FindObjectsOfClassCached(cls, "", 8)) {
            if (ObjectName(a).find("Default__") != std::string::npos) continue;
            if (GetObjectProp(a, "Player") == pawn) return a;
        }
    }
    return nullptr;
}

void SendState(bool final, bool held, const FVector& vel) {
    TkMsg m{};
    m.final = final ? 1 : 0;
    m.held = held ? 1 : 0;
    m.loc = Loc(g_own.actor);
    m.rot = Rot(g_own.actor);
    m.vel = vel;
    snprintf(m.map, sizeof(m.map), "%s", CurrentMapName().c_str());
    snprintf(m.path, sizeof(m.path), "%s", g_own.path.c_str());
    snprintf(m.cls, sizeof(m.cls), "%s", g_own.cls.c_str());
    m.origin = g_own.origin;
    SendMsg(kMsgTkProp, &m, sizeof(m), kToAll, final);
    ++g_own.sent;
    ++g_txMsgs;
}

void EndOwn(const char* why, const FVector& vel) {
    if (!g_own.actor) return;
    if (!Deleted(g_own.actor)) SendState(true, false, vel);
    Log("tkprops: %s released (%s) after %.1f s, %u states sent, top speed %.0f uu/s", g_own.path.c_str(), why,
        g_now - g_own.since, g_own.sent, g_own.maxSpeed);
    g_own = Owned{};
}

void OwnerFrame(const LocalPlayer& p) {
    // A new pull: the ability's start time moved.
    if (!g_tkAbility || Deleted(g_tkAbility) || GetObjectProp(g_tkAbility, "Player") != p.pawn) {
        static float lookAt = -10.f;
        if (g_now - lookAt > 0.25f) {
            lookAt = g_now;
            void* found = FindLocalTkAbility(p.pawn);
            if (found != g_tkAbility) g_lastStart = -1.f;  // new baseline
            g_tkAbility = found;
        }
    }
    if (g_tkAbility) {
        // The start time moves at the pull and again at the throw (test 03:17: "released (a new pull)" came at each
        // cast). Not owning: a pull starts. Owning and still held: that is the throw.
        const float st = FProp(g_tkAbility, "TelekinesesStartTime", -1.f);
        if (g_lastStart < -0.5f) {
            g_lastStart = st;  // baseline when the ability is found
        } else if (st != g_lastStart) {
            g_lastStart = st;
            if (!g_own.actor) {
                g_acquireUntil = g_now + 2.5f;
                g_candLast.clear();
                g_candFirst.clear();
            } else if (g_own.thrownAt < 0.f) {
                g_own.thrownAt = g_now;
                Log("tkprops: %s thrown (cast)", g_own.path.c_str());
            }  // owning and already thrown: this is the throw's own cast (test 03:22:50 took a bystander prop here)
        }
    }
    const FVector eye = Eye(p);
    // Acquire: the prop that moves most toward the eye.
    if (!g_own.actor && g_now < g_acquireUntil) {
        static float scanAt = 0.f;
        if (g_now - scanAt < 0.1f) return;
        scanAt = g_now;
        void* best = nullptr;
        float bestGain = 6.f;  // uu closer per 100 ms
        std::map<void*, FVector> now;
        for (auto& [d, a] : FindNearestActors("Actor", eye, 300)) {
            if (d > 2500.f) break;
            if (!IsHavokProp(a)) continue;
            const FVector l = Loc(a);
            now[a] = l;
            g_candFirst.emplace(a, l);
            auto it = g_candLast.find(a);
            if (it == g_candLast.end()) continue;
            // Pulled props come right up to the hand (held at ~30-100 uu from the eye). Test 03:26:44: a prop flying
            // past at 570 uu (the previous throw) was taken; only one that arrives within 250 uu counts.
            const float gain = Dist(it->second, eye) - Dist(l, eye);
            if (gain > 2.f && Dist(l, eye) < 250.f && gain + 100.f > bestGain) bestGain = gain + 100.f, best = a;
        }
        g_candLast.swap(now);
        if (best) {
            g_own.actor = best;
            g_own.path = ObjectPath(best);
            g_own.last = Loc(best);
            g_own.cls = ClassName(best);
            {
                auto it0 = g_candFirst.find(best);  // where it lay when the pull started
                g_own.origin = it0 != g_candFirst.end() ? it0->second : g_own.last;
            }
            g_own.lastAt = g_own.since = g_own.sendAt = g_now;
            ++g_owns;
            g_acquireUntil = -1.f;
            Log("tkprops: pulling %s (%s) at %.0f uu: streaming it to the other copies", g_own.path.c_str(),
                ClassName(best).c_str(), Dist(g_own.last, eye));
        }
        return;
    }
    if (!g_own.actor) return;
    if (Deleted(g_own.actor)) {
        Log("tkprops: %s was destroyed while owned", g_own.path.c_str());
        g_own = Owned{};
        return;
    }
    if (g_now - g_own.sendAt < 0.05f) return;
    const FVector l = Loc(g_own.actor);
    const float dt = g_now - g_own.lastAt;
    FVector vel{};
    if (dt > 0.001f) vel = FVector{(l.X - g_own.last.X) / dt, (l.Y - g_own.last.Y) / dt, (l.Z - g_own.last.Z) / dt};
    if (!Finite(vel)) vel = FVector{};
    const float speed = Len(vel);
    if (speed > g_own.maxSpeed) g_own.maxSpeed = speed;
    g_own.last = l;
    g_own.lastVel = vel;
    g_own.lastAt = g_own.sendAt = g_now;
    // Thrown = the throw cast (start time moved). The distance guess fired while the prop was still flying in
    // (test 03:22:48: "thrown" 0.4 s after the pull at 121 uu), so it only counts after 8 s held (a drop).
    const bool held = g_own.thrownAt < 0.f;
    if (held && g_now - g_own.since > 8.f) {
        g_own.thrownAt = g_now;
        Log("tkprops: %s dropped (8 s without a throw)", g_own.path.c_str());
    }
    SendState(false, held, vel);
    if (g_own.thrownAt >= 0.f) {
        if (speed < 30.f) {
            if (g_own.restSince < 0.f) g_own.restSince = g_now;
        } else {
            g_own.restSince = -1.f;
        }
        if (g_own.restSince >= 0.f && g_now - g_own.restSince > 0.5f) return EndOwn("at rest", vel);
        if (g_now - g_own.thrownAt > 3.f) return EndOwn("3 s after the throw", vel);
    }
    if (g_now - g_own.since > 12.f) EndOwn("12 s limit", vel);
}

bool OwnerFrameGuarded(const LocalPlayer& p) {
    __try {
        OwnerFrame(p);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TkPropRemoteControlledHere(const void* actor) {
    for (auto& [path, r] : g_remote)
        if (r.actor == actor) return true;
    return false;
}

void OnTkProp(uint8_t from, const uint8_t* payload, size_t len) {
    if (!g_on || len < sizeof(TkMsg)) return;
    TkMsg m;
    memcpy(&m, payload, sizeof(m));
    m.map[sizeof(m.map) - 1] = 0;
    m.path[sizeof(m.path) - 1] = 0;
    if (CurrentMapName() != m.map || !Finite(m.loc) || !Finite(m.vel)) return;
    const std::string path = m.path;
    if (g_own.actor && g_own.path == path) return;  // ours right now (both pulled the same prop: ours wins here)
    Remote& r = g_remote[path];
    if (!r.actor || Deleted(r.actor)) {
        r.actor = ResolvePath(path);
        if (r.actor && !IsHavokProp(r.actor)) r.actor = nullptr;  // same name, other object (a spawner's numbering)
        if (!r.actor && m.cls[0] && Finite(m.origin)) {
            // A run-time prop: ours of the same class nearest where the pull started (within 300 uu), not one
            // another player streams already.
            float best = 300.f;
            for (auto& [d, a] : FindNearestActors("Actor", m.origin, 200)) {
                if (d > best) break;
                if (!IsHavokProp(a) || ClassName(a) != m.cls || TkPropRemoteControlledHere(a)) continue;
                r.actor = a;
                best = d;
                break;
            }
            if (r.actor)
                Log("tkprops: %s from player %u: not this path here; took %s (%s) %.0f uu from where it lay", m.path, from,
                    ObjectName(r.actor).c_str(), m.cls, best);
        }
        if (!r.actor) {
            if (g_unresolved.size() < 512 && g_unresolved.insert(path).second) Log("tkprops: %s from player %u is not in this level", m.path, from);
            g_remote.erase(path);
            return;
        }
        Log("tkprops: player %u pulls %s (%s): following it", from, m.path, ClassName(r.actor).c_str());
    }
    r.from = from;
    r.lastAt = g_now;
    ++r.got;
    MoveActorTo(r.actor, m.loc, true);
    SetActorRotation(r.actor, m.rot);
    // HavokSetLinearVelocity takes 20 parm bytes (the vector + more); a 12-byte block was refused by CallFunction
    // ("needs 20 parm bytes, got 12"), so the velocity was never set between packets.
    const int vsz = FunctionParmsSize(r.actor, L"HavokSetLinearVelocity");
    if (vsz >= static_cast<int>(sizeof(FVector)) && vsz <= 32) {
        uint8_t parms[32] = {};
        memcpy(parms, &m.vel, sizeof(m.vel));
        CallFunction(r.actor, L"HavokSetLinearVelocity", parms, static_cast<size_t>(vsz));
    }
    ++g_rxMoves;
    if (r.got == 5 || m.final) {  // check that the move took: the prop's own location against the sent one
        const FVector now = Loc(r.actor);
        Log("tkprops: %s state %u applied: here (%.0f, %.0f, %.0f), sent (%.0f, %.0f, %.0f), off by %.0f uu%s", m.path,
            r.got, now.X, now.Y, now.Z, m.loc.X, m.loc.Y, m.loc.Z, Dist(now, m.loc), m.held ? ", held" : ", flying");
    }
    if (m.final) {
        Log("tkprops: %s from player %u: final state (%.0f, %.0f, %.0f), %.0f uu/s, %u states", m.path, from, m.loc.X,
            m.loc.Y, m.loc.Z, Len(m.vel), r.got);
        g_remote.erase(path);
    }
}

void Frame(float dt) {
    if (TravelFrozen()) return;
    g_now += dt;
    if (!g_on || !IsNetActive()) return;
    PERF_SCOPE("tkprops");
    static std::string s_map;
    const std::string map = CurrentMapName();
    if (map != s_map) {
        s_map = map;
        g_own = Owned{};
        g_remote.clear();
        g_unresolved.clear();
        g_tkAbility = nullptr;
        g_lastStart = -1.f;
    }
    // A remote prop whose owner went quiet for 2 s is local again.
    for (auto it = g_remote.begin(); it != g_remote.end();)
        if (g_now - it->second.lastAt > 2.f) {
            Log("tkprops: %s: no state from player %u for 2 s, local physics again", it->first.c_str(), it->second.from);
            it = g_remote.erase(it);
        } else {
            ++it;
        }
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn) return;
    if (!OwnerFrameGuarded(p)) {
        static int n = 0;
        if (++n <= 3) Log("tkprops: exception in the owner frame (ignored)");
        g_own = Owned{};
    }
}
}  // namespace

bool TkPropRemoteControlled(const void* actor) {
    for (auto& [path, r] : g_remote)
        if (r.actor == actor) return true;
    return false;
}

void* TkPropOwned(bool* thrown) {
    if (thrown) *thrown = g_own.thrownAt >= 0.f;
    return g_own.actor;
}

bool TkPropsCommand(const char* line) {
    if (strncmp(line, "tkprops", 7) != 0) return false;
    const char* a = line + 7;
    while (*a == ' ') ++a;
    if (!strcmp(a, "on") || !strcmp(a, "off")) g_on = a[1] == 'n';
    Log("tkprops: %s; pulls owned %u, states sent %u, remote moves applied %u, remote props now %u, owning %s",
        g_on ? "on" : "off", g_owns, g_txMsgs, g_rxMoves, static_cast<unsigned>(g_remote.size()),
        g_own.actor ? g_own.path.c_str() : "-");
    return true;
}

void StartTkProps() {
    g_on = GetPrivateProfileIntW(L"Coop", L"TelekinesisSync", 1, ConfigPath().c_str()) != 0;
    RegisterMsgHandler(kMsgTkProp, &OnTkProp);
    MarkMsgTravelFragile(kMsgTkProp);
    AddFrameCallback(&Frame);
    Log("tkprops: TelekinesisSync=%d (message 179)", g_on);
}
}  // namespace coop
