// M9: host-authoritative enemies ("enemy replication"). Messages 112-127.
//
// Problem: every machine ran its own copy of every enemy, so a Splicer attacking player B on the
// host's screen could be idle on B's screen, and damage was inconsistent.
//
// HOST (IsHost, at least one client in the same map)
//   - Enemies (ShockAI pawns that are not puppets) run their normal AI; ai.cpp already makes them
//     see and attack every player's puppet and forwards hits on a puppet to its player.
//   - Every live enemy of the level (near or far, active or dormant) gets a net id. Its class and
//     host object path are announced once (112, reliable); clients ask again (117) for ids they
//     don't know (late join, lost state). A roster of all live ids goes out every 2 s (119).
//   - Enemies within `radius` (6000 uu) of a player are in every snapshot; the others get a
//     keepalive entry about once a second.
//   - On/off: coop.ini [Coop] EnemyReplication (host decides; default 1, the normal co-op mode), !rep on|off; switching
//     off tells the clients (120).
//   - At `rate` Hz (15) an unreliable snapshot (113) carries, per enemy, nearest first and at most
//     2 x 22 per tick: position, yaw, velocity (from position deltas: AI moves by root motion),
//     Health, MaxHealth (difficulty scaling lives on the host), walk/run, current attack target
//     (player id), and the clip playing on animation channel 0 (full-body actions: attacks, hit
//     reactions, threats, reloads...) and 2 (weapon holder), as {name id, start counter, age,
//     flags}. Clip names go out once as a string table (115).
//   - Weapon.InitiateDamage of an enemy's weapon (the moment an AI shot/swing deals damage) is
//     seen through the shared script hook; the next frame its trace start/end go out (116).
//   - Death (Health <= 0) -> 114 (reliable); an enemy destroyed without dying -> 118.
// CLIENT (receiving the host's stream for its own map; "active")
//   - Each announced enemy is matched to a local "replica": same object path and class nearby
//     (map-placed or saved enemies: gamesync loaded the host's save), else the nearest unmatched
//     local enemy of that class within 1500 uu (twin from the client's own spawners/scripts, so
//     scripts that wait for it see it die), else a new one is spawned (SpawnActorOfClass).
//   - A replica is frozen, not destroyed: setAILOD(0) (TickAI skips Tyrion), SetVisionState(false),
//     PHYS_None. It stays damageable (local hits play reactions; combat.cpp forwards the damage to
//     the host by the HOST path, see RepWirePath) and its Health/MaxHealth follow the host.
//     It is moved along the snapshots with 150 ms interpolation (as net.cpp does for players).
//   - Locomotion animation ("anim loco", default): the replica's own AnimationLocomotion object
//     (Actor+0x400) gets a movement request toward where the host enemy is heading (the same
//     vtable call MoveToAction.SendStopLocomotionRequest makes, re/m3_animation.md), so every enemy
//     class picks its own walk/run/turn clips; with PHYS_None the root motion is not applied and
//     we stay the only mover. "anim clip": splicer walk/run/idle loops on channel 0 instead.
//     Host clips on channels 0/2 are replayed with PlayAnimationOnChannelFlatEaseIn.
//   - Replica weapons never deal damage: Weapon.InitiateDamage is blocked for them (attack clips
//     carry AnimNotify_InitiateDamage); fire events replay muzzle flash, sound and tracer.
//   - Other living local enemies: those that existed at activation are frozen but stay visible
//     ("pending") until the host roster is fully matched, then hidden; those that appear later
//     (the client's own spawners/scripts) are hidden at once (frozen, hidden, no collision) - the
//     client spawner suppression. Pending/hidden enemies can still become a replica (twin match).
//     Repopulation (SpawningManager.bRepopulationEnabled) is also switched off while active.
//   - A replica destroyed locally (e.g. by a client script) is re-created from the host's state.
//   - Deaths come from the host (114, plus ai.cpp's kill sync by host path). A replica killed
//     locally first sends its kill to the host through ai.cpp as before.
//   - No snapshot for 2 s (host left, map differs, !rep off): every replica and suppressed enemy is
//     unfrozen and becomes a normal local enemy again (fallback to local AI), repopulation restored.
// Coordination: EnemyReplicationActive() switches ai.cpp to host-authoritative damage and is passed
// to scaling.cpp (SetEnemyReplicationActive) so clients stop scaling locally.
#include "rep.h"
#include "arena.h"
#include "combat.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "engine.h"
#include "log.h"
#include "perf.h"
#include "net.h"
#include "puppets.h"
#include "scaling.h"
#include "scripthook.h"
#include "server.h"
#include "wire_policy.h"

namespace coop {
namespace {
// ---- messages (range 112-127) ----
constexpr uint8_t kMsgAnnounce = 112, kMsgSnap = 113, kMsgDeath = 114, kMsgName = 115, kMsgFire = 116,
                  kMsgRequest = 117, kMsgDespawn = 118, kMsgRoster = 119, kMsgOff = 120,
                  kMsgTurret = 121, kMsgPlasmidSpawn = 122;
constexpr uint8_t kWire = 1;
constexpr uint16_t kNoName = 0xFFFF;
constexpr uint8_t kNoTarget = 255;
constexpr int kMaxPerPacket = 22, kMaxPackets = 2;
constexpr double kInterpDelay = 0.15;      // s behind the newest snapshot
constexpr double kActiveTimeout = 2.0;     // s without snapshots -> fallback to local AI
constexpr uint16_t kTestId = 0xFFFF;       // !rep drivetest

// ---- RE constants (build 29852) ----
constexpr uintptr_t kActLevel = 0xF8;        // Actor.Level (LevelInfo)
constexpr uintptr_t kActLocation = 0x1D8;
constexpr uintptr_t kActRotation = 0x1E4;
constexpr uintptr_t kActLocomotion = 0x400;  // AnimationLocomotion* (re/m3_animation.md, 0x336E9A)
constexpr uintptr_t kRvaLocoRequest = 0x43CE40;  // AnimationLocomotion vtable +0x40 (vtable 0x1170F00)
constexpr uintptr_t kLocoSlot = 0x40;
constexpr uintptr_t kRvaGObjData = 0x1897E5C, kRvaGObjNum = 0x1897E60;

// ---- options ----
// Host: stream enemies to clients. coop.ini [Coop] EnemyReplication=0/1 (default 1: the normal co-op mode, the one every
// test ran with; 0 = each copy runs its own enemies, untested for release), !rep on|off.
// The host decides: clients follow whatever the host streams (g_follow, !rep follow on|off).
bool g_enabled = true;
bool g_follow = true;
float g_radius = 6000.f;
float g_rate = 15.f;
enum class AnimMode { Loco, Clip, Off };
AnimMode g_anim = AnimMode::Loco;
bool g_scriptedClips = true;  // ME_S_* clips on replicas (see OnReplicaNotify; "!rep scriptedclips off" to skip them)
float g_locoInterval = 0.3f;
bool g_suppress = true;
bool g_verbose = false;
// Host bisect switches (LAN test 2: host AI idle while replication was active):
//   !rep sample on|off  - per-enemy engine calls on the host (clip sampling, GetAttackTarget)
//   !rep scaling on|off - tell scaling.cpp that replication is active (host: extra spawns)
bool g_hostSample = true;
bool g_tellScaling = true;

// Every engine write rep makes goes through MayWrite (and every host-side engine read through
// NoteRead), so `!rep check` can say whether rep touched an enemy. On the host, writes to the
// enemies it streams are refused outright: the host's AI must run untouched.
struct Touch {
    unsigned writes = 0, reads = 0, blocked = 0;
    const char* last = "";
};
std::map<void*, Touch> g_touch;
unsigned g_hostWritesBlocked = 0;
bool HostOwns(const void* a);  // below: an enemy the host streams (never written to)
bool MayWrite(void* a, const char* what) {
    if (!a) return false;
    Touch& t = g_touch[a];
    if (HostOwns(a)) {
        ++t.blocked;
        ++g_hostWritesBlocked;
        if (t.blocked == 1) Log("rep: BUG: %s on host enemy %s refused (the host's AI is never touched)", what, ObjectName(a).c_str());
        return false;
    }
    ++t.writes;
    t.last = what;
    return true;
}
void NoteRead(void* a) { ++g_touch[a].reads; }

// ---- tiny helpers ----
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
uintptr_t P(uintptr_t a) {
    uintptr_t v = 0;
    return Rd(a, v) ? v : 0;
}
double Now() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) / static_cast<double>(f.QuadPart);
}
template <typename T>
T Prop(const void* obj, const char* name, T def) {
    const int off = obj ? FindPropertyOffset(obj, name) : -1;
    T v = def;
    if (off < 0 || !Rd(U(obj) + off, v)) return def;
    return v;
}
template <typename T>
bool SetProp(void* obj, const char* name, const T& v) {
    if (!MayWrite(obj, name)) return false;
    const int off = obj ? FindPropertyOffset(obj, name) : -1;
    return off >= 0 && Wr(U(obj) + off, v);
}
void* PropPtr(const void* obj, const char* name) { return Prop<void*>(obj, name, nullptr); }

int32_t ObjIndex(const void* obj) {
    int32_t i = -1;
    return Rd(U(obj) + 4, i) ? i : -1;
}
// obj is still the object registered at GObjects[index] (not freed, not a new object at the address).
bool Alive(const void* obj, int32_t index) {
    if (!obj || index < 0) return false;
    const uintptr_t base = ExeBase();
    int32_t num = 0, idx = -1;
    uintptr_t data = 0, at = 0;
    if (!Rd(U(obj) + 4, idx) || idx != index || !Rd(base + kRvaGObjData, data) || !Rd(base + kRvaGObjNum, num))
        return false;
    if (idx >= num || !Rd(data + idx * 4, at)) return false;
    return at == U(obj);
}
bool Deleted(const void* a) { return (Prop<uint32_t>(a, "bDeleteMe", 0) & 0x200) != 0; }
float Health(const void* a) { return Prop<float>(a, "Health", 0.f); }
FVector Loc(const void* a) {
    FVector v{};
    Rd(U(a) + kActLocation, v);
    return v;
}
int32_t Yaw(const void* a) {
    FRotator r{};
    Rd(U(a) + kActRotation, r);
    return r.Yaw & 0xFFFF;
}
float Dist(const FVector& a, const FVector& b) {
    const float dx = a.X - b.X, dy = a.Y - b.Y, dz = a.Z - b.Z;
    return sqrtf(dx * dx + dy * dy + dz * dz);
}
uint32_t Hash(const std::string& s) {
    uint32_t h = 2166136261u;
    for (char c : s) h = (h ^ static_cast<uint8_t>(tolower(static_cast<unsigned char>(c)))) * 16777619u;
    return h;
}
std::string NameText(const FNameValue& n) {
    std::string s = NameEntryText(n);
    if (!s.empty() && n.number > 0) s += std::to_string(n.number - 1);  // engine style, no separator
    return s;
}

void* g_clsShockAI = nullptr;
bool InheritsFrom(const void* obj, const void* cls) {
    if (!obj || !cls) return false;
    uintptr_t c = P(U(obj) + 0x30);
    for (int d = 0; c && d < 32; ++d) {
        if (c == U(cls)) return true;
        c = P(c + 0x40);
    }
    return false;
}
// Inside the game image (puppet bodies get a per-instance vtable copy in our DLL's memory, ai.cpp).
bool InImage(uintptr_t va) {
    static uintptr_t lo = 0, hi = 0;
    if (!lo) {
        const uintptr_t b = ExeBase();
        auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(b);
        auto nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(b + dos->e_lfanew);
        lo = b;
        hi = b + nt->OptionalHeader.SizeOfImage;
    }
    return va >= lo && va < hi;
}
// A retired puppet body that Destroy left behind (LAN test: frozen "SpawnedRangedAggressorPistol"
// ghosts at lod 0 were announced as host enemies): its vtable is still our clone, or it sits at AI
// LOD 0 with no controller (RemovePuppet destroys the controller first). Never an enemy.
bool RetiredPuppet(const void* a) {
    if (!InImage(P(U(a)))) return true;
    return Prop<uint8_t>(a, "AI_LOD_Level", 4) == 0 && !Prop<void*>(a, "Controller", reinterpret_cast<void*>(1));
}
bool IsEnemy(const void* a) {
    return a && InheritsFrom(a, g_clsShockAI) && PuppetOwnerOf(a) < 0 && !RetiredPuppet(a) && !ArenaRetired(a);
}

std::vector<void*> LevelPawns(void* localPawn) {
    std::vector<void*> out;
    void* level = localPawn ? reinterpret_cast<void*>(P(U(localPawn) + kActLevel)) : nullptr;
    const int off = level ? FindPropertyOffset(level, "PawnList") : -1;
    if (off < 0) return out;
    uintptr_t data = P(U(level) + off);
    int32_t num = 0;
    if (!data || !Rd(U(level) + off + 4, num) || num <= 0 || num > 4096) return out;
    for (int32_t i = 0; i < num; ++i)
        if (uintptr_t p = P(data + i * 4)) out.push_back(reinterpret_cast<void*>(p));
    return out;
}

// ---- engine calls on an enemy (ProcessEvent through CallFunction; layouts checked once) ----
bool g_apiChecked = false, g_apiOk = false;
bool CheckApi(void* pawn) {
    if (g_apiChecked) return g_apiOk;
    g_apiChecked = true;
    struct Want {
        const wchar_t* fn;
        int size;
    } want[] = {{L"GetAnimationOnChannel", 8}, {L"GetAnimationName", 0xC}, {L"GetAnimationFlags", 8},
                {L"GetAnimationCurrentTime", 8}, {L"SetAnimationCurrentTime", 0xC},
                {L"FlatEaseOutAnimation", 0xC}, {L"PlayAnimationOnChannelFlatEaseIn", 0x18},
                {L"IsAnimationValid", 0xC}, {L"setAILOD", 1}, {L"SetVisionState", 4}, {L"SetHidden", 4}};
    g_apiOk = true;
    for (auto& w : want) {
        const int s = FunctionParmsSize(pawn, w.fn);
        // setAILOD takes a byte: ParmsSize may be 1 (we always pass a 4-byte buffer).
        const bool ok = w.size == 1 ? (s >= 1 && s <= 4) : s == w.size;
        if (!ok) {
            Log("rep: %ls ParmsSize %d, expected %d", w.fn, s, w.size);
            g_apiOk = false;
        }
    }
    Log("rep: engine function layouts %s (checked on %s)", g_apiOk ? "ok" : "MISMATCH - animation replay off",
        ClassName(pawn).c_str());
    return g_apiOk;
}
void SetLod(void* a, uint8_t lod) {
    if (!MayWrite(a, "setAILOD")) return;
    uint8_t b[4] = {lod, 0, 0, 0};
    CallFunction(a, L"setAILOD", b, sizeof(b));
}
void SetVision(void* a, bool on) {
    if (!MayWrite(a, "SetVisionState")) return;
    int32_t v = on ? 1 : 0;
    CallFunction(a, L"SetVisionState", &v, sizeof(v));
}
void SetHiddenA(void* a, bool on) {
    if (!MayWrite(a, "SetHidden")) return;
    int32_t v = on ? 1 : 0;
    CallFunction(a, L"SetHidden", &v, sizeof(v));
    // Shift 14: a security bot's gun, rotor and lights are attached actors: hide them with it.
    const int off = FindPropertyOffset(a, "Attached");
    struct { uintptr_t data; int32_t num, max; } arr{};
    if (off >= 0 && Rd(U(a) + off, arr) && arr.num > 0 && arr.num < 64 && arr.data >= 0x10000)
        for (int i = 0; i < arr.num; ++i) {
            uintptr_t e = 0;
            if (Rd(arr.data + i * 4, e) && e) CallFunction(reinterpret_cast<void*>(e), L"SetHidden", &v, sizeof(v));
        }
}
int AnimOnChannel(void* a, int ch) {
    struct { int32_t ch, ret; } q{ch, 0};
    return CallFunction(a, L"GetAnimationOnChannel", &q, sizeof(q)) ? q.ret : 0;
}
FNameValue AnimName(void* a, int h) {
    struct { int32_t h; FNameValue ret; } q{h, {}};
    CallFunction(a, L"GetAnimationName", &q, sizeof(q));
    return q.ret;
}
int AnimFlags(void* a, int h) {
    struct { int32_t h, ret; } q{h, 0};
    return CallFunction(a, L"GetAnimationFlags", &q, sizeof(q)) ? q.ret : 0;
}
float AnimTime(void* a, int h) {
    struct { int32_t h; float ret; } q{h, 0.f};
    return CallFunction(a, L"GetAnimationCurrentTime", &q, sizeof(q)) ? q.ret : 0.f;
}
bool AnimValid(void* a, const FNameValue& n) {
    struct { FNameValue n; int32_t ret; } q{n, 0};
    return CallFunction(a, L"IsAnimationValid", &q, sizeof(q)) && q.ret;
}
int PlayClip(void* a, int ch, const FNameValue& n, float ease, int flags) {
    if (!MayWrite(a, "PlayAnimation")) return 0;
    struct { int32_t ch; FNameValue n; float ease; int32_t flags, ret; } q{ch, n, ease, flags, 0};
    return CallFunction(a, L"PlayAnimationOnChannelFlatEaseIn", &q, sizeof(q)) ? q.ret : 0;
}
void EaseOut(void* a, int h, float t) {
    if (!MayWrite(a, "FlatEaseOutAnimation")) return;
    struct { int32_t h; float t; int32_t ret; } q{h, t, 0};
    CallFunction(a, L"FlatEaseOutAnimation", &q, sizeof(q));
}
void SetAnimTime(void* a, int h, float t) {
    if (!MayWrite(a, "SetAnimationCurrentTime")) return;
    struct { int32_t h; float t; int32_t ret; } q{h, t, 0};
    CallFunction(a, L"SetAnimationCurrentTime", &q, sizeof(q));
}
void SetPhys(void* a, uint8_t physics) {
    if (MayWrite(a, "SetPhysics")) ActorSetPhysics(a, physics);
}
void MoveTo(void* a, const FVector& loc, int32_t yaw) {
    if (!MayWrite(a, "move")) return;
    MoveActorTo(a, loc, true);
    SetActorRotation(a, FRotator{0, yaw, 0});
}
void SetRate(void* a, int h, float r) {
    if (!MayWrite(a, "SetAnimationPlaybackRate")) return;
    struct { int32_t h; float r; int32_t ret; } q{h, r, 0};
    if (FunctionParmsSize(a, L"SetAnimationPlaybackRate") == sizeof(q)) CallFunction(a, L"SetAnimationPlaybackRate", &q, sizeof(q));
}

// Movement request to the actor's AnimationLocomotion (it picks and plays its own clips).
bool LocoRequest(void* a, const FVector& to, int32_t yaw) {
    if (!MayWrite(a, "locomotion request")) return true;  // refused (host): not a "no locomotion" class
    const uintptr_t loco = P(U(a) + kActLocomotion);
    if (!loco) return false;
    const uintptr_t fn = P(P(loco) + kLocoSlot);
    if (fn != ExeBase() + kRvaLocoRequest) return false;
    struct Waypoint {
        FVector loc;
        int32_t yaw, a, b;
    } wp{to, yaw, 0, 0};
    __try {
        reinterpret_cast<void(__thiscall*)(void*, const Waypoint*, int)>(fn)(reinterpret_cast<void*>(loco), &wp, 1);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ---- script function layouts (for TriggerEffectEvent) ----
struct FnLayout {
    int size = -1;
    std::map<std::string, int> off;
    int at(const char* n) const {
        auto it = off.find(n);
        return it == off.end() ? -1 : it->second;
    }
};
bool ResolveLayout(void* obj, const wchar_t* name, FnLayout& L) {
    L = FnLayout{};
    void* fn = obj ? FindFunctionObject(obj, name) : nullptr;
    if (!fn) return false;
    uint16_t size = 0;
    if (!Rd(U(fn) + 0xBA, size)) return false;
    L.size = size;
    uintptr_t f = P(U(fn) + 0x5C);  // UStruct.Children
    for (int guard = 0; f && guard < 64; ++guard) {
        int off = -1;
        if (Rd(f + 0x74, off)) L.off[ObjectName(reinterpret_cast<void*>(f))] = off;
        f = P(f + 0x44);  // UField.Next
    }
    return true;
}
template <typename T>
void Put(std::vector<uint8_t>& buf, const FnLayout& L, const char* name, const T& v) {
    const int o = L.at(name);
    if (o >= 0 && o + sizeof(T) <= buf.size()) memcpy(buf.data() + o, &v, sizeof(T));
}
FnLayout g_trigger, g_untrigger;
bool TriggerFx(void* actor, const wchar_t* event, const FNameValue& tag, bool on) {
    FNameValue ev;
    if (!LookupName(event, ev)) return false;
    const FnLayout& L = on ? g_trigger : g_untrigger;
    if (L.size <= 0) return false;
    std::vector<uint8_t> buf(L.size, 0);
    Put(buf, L, "EffectEvent", ev);
    Put(buf, L, "ReferenceTag", tag);
    if (on) {
        Put(buf, L, "EventLocation", Loc(actor));
        FRotator r{};
        Rd(U(actor) + kActRotation, r);
        Put(buf, L, "EventRotation", r);
    }
    return CallFunction(actor, on ? L"TriggerEffectEvent" : L"UnTriggerEffectEvent", buf.data(), buf.size());
}

// ---- wire ----
struct Writer {
    std::vector<uint8_t> b;
    template <typename T>
    void put(const T& v) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(&v);
        b.insert(b.end(), p, p + sizeof(T));
    }
    void str(const std::string& s) {
        const uint8_t n = static_cast<uint8_t>(s.size() > 160 ? 160 : s.size());
        put(n);
        b.insert(b.end(), s.begin(), s.begin() + n);
    }
};
struct Reader {
    const uint8_t* p;
    size_t n, i = 0;
    bool ok = true;
    template <typename T>
    T get() {
        T v{};
        if (!ok || i + sizeof(T) > n) {
            ok = false;
            return v;
        }
        memcpy(&v, p + i, sizeof(T));
        i += sizeof(T);
        return v;
    }
    std::string str() {
        const uint8_t len = get<uint8_t>();
        if (!ok || i + len > n) {
            ok = false;
            return std::string();
        }
        std::string s(reinterpret_cast<const char*>(p + i), len);
        i += len;
        return s;
    }
};
int16_t Q16(float v) { return static_cast<int16_t>(v > 32767.f ? 32767.f : v < -32767.f ? -32767.f : v); }

// Snapshot entry flags
constexpr uint8_t kFDead = 1, kFRun = 2, kFCh0 = 4, kFCh2 = 8;

// ---- shared state ----
std::string g_map;
void* g_level = nullptr;
uint32_t g_mapHash = 0;
struct Stats {
    unsigned announced = 0, snapsSent = 0, entriesSent = 0, deathsSent = 0, firesSent = 0, namesSent = 0,
             snapsRecv = 0, adoptedPath = 0, adoptedTwin = 0, spawned = 0, matchFailed = 0, deathsApplied = 0,
             firesPlayed = 0, initiateBlocked = 0, suppressed = 0, requests = 0, locoReq = 0, locoFail = 0,
             clipsPlayed = 0, rosters = 0, rostersRecv = 0, regone = 0, pending = 0;
} g_st;
void* g_fnInitiate = nullptr;
bool g_scalingTold = false;  // last value passed to SetEnemyReplicationActive

// ================================ HOST ==============================================================
struct ChanSample {
    int handle = 0;
    uint16_t nameId = kNoName;
    uint8_t seq = 0;
    uint8_t flags = 0;
    double startT = 0;
    float startAge = 0.f;
};
struct HostEnemy {
    void* obj = nullptr;
    int32_t index = -1;
    std::string path, cls;
    bool dead = false;
    ChanSample ch[2];
    uint8_t target = kNoTarget;
    double targetPoll = 0;
    FVector lastPos{};
    double lastT = 0;
    FVector vel{};
    float dist = 0.f;
    double lastSent = 0;
};
std::map<uint16_t, HostEnemy> g_host;
std::map<void*, uint16_t> g_hostIds;
uint16_t g_nextId = 1;
uint16_t g_epoch = 0;
std::map<std::string, uint16_t> g_nameIds;
std::vector<std::string> g_names;
bool g_hostActive = false;
float g_sendAccum = 0.f;
double g_lastRoster = 0;
struct PendingFire {
    void* weapon;
    int32_t index;
    uint16_t id;
    FVector prevEnd;
};
std::vector<PendingFire> g_pendingFires;

uint16_t InternName(const std::string& s) {
    auto it = g_nameIds.find(s);
    if (it != g_nameIds.end()) return it->second;
    if (g_names.size() >= 0xFFF0) return kNoName;
    const uint16_t id = static_cast<uint16_t>(g_names.size());
    g_names.push_back(s);
    g_nameIds[s] = id;
    Writer w;
    w.put(kWire);
    w.put(g_epoch);
    w.put(g_mapHash);
    w.put(id);
    w.str(s);
    SendMsg(kMsgName, w.b.data(), w.b.size(), kToAll, true);
    ++g_st.namesSent;
    return id;
}
void SendName(uint16_t id, uint8_t to) {
    if (id >= g_names.size()) return;
    Writer w;
    w.put(kWire);
    w.put(g_epoch);
    w.put(g_mapHash);
    w.put(id);
    w.str(g_names[id]);
    SendMsg(kMsgName, w.b.data(), w.b.size(), to, true);
}

void SendAnnounce(uint16_t id, const HostEnemy& e, uint8_t to) {
    Writer w;
    w.put(kWire);
    w.put(g_epoch);
    w.put(g_mapHash);
    w.put(id);
    w.put(Loc(e.obj));
    w.put(static_cast<uint16_t>(Yaw(e.obj)));
    w.put(Health(e.obj));
    w.put(Prop<float>(e.obj, "MaxHealth", 0.f));
    w.str(e.cls);
    w.str(e.path);
    SendMsg(kMsgAnnounce, w.b.data(), w.b.size(), to, true);
}

void SampleChannel(void* obj, int ch, ChanSample& s, double now) {
    NoteRead(obj);
    const int h = AnimOnChannel(obj, ch);
    if (h == s.handle) return;
    s.handle = h;
    if (!h) {
        s.nameId = kNoName;
        return;
    }
    const std::string name = NameText(AnimName(obj, h));
    if (name.empty()) {
        s.nameId = kNoName;
        return;
    }
    s.nameId = InternName(name);
    ++s.seq;
    s.flags = static_cast<uint8_t>(AnimFlags(obj, h) & 0xFF);
    s.startAge = AnimTime(obj, h);
    s.startT = now;
    if (g_verbose) Log("rep: host %s ch%d -> %s (flags %u)", ObjectName(obj).c_str(), ch, name.c_str(), s.flags);
}

uint8_t TargetId(void* obj, void* localPawn) {
    NoteRead(obj);
    void* t = nullptr;
    if (FunctionParmsSize(obj, L"GetAttackTarget") == 4) CallFunction(obj, L"GetAttackTarget", &t, sizeof(t));
    if (!t) return kNoTarget;
    if (t == localPawn) return LocalPlayerId();
    const int id = PuppetOwnerOf(t);
    return id >= 0 ? static_cast<uint8_t>(id) : kNoTarget;
}

void HostForgetAll() {
    g_host.clear();
    g_hostIds.clear();
    g_nameIds.clear();
    g_names.clear();
    g_pendingFires.clear();
    g_nextId = 1;
    ++g_epoch;
}

void HostDeath(uint16_t id, HostEnemy& e) {
    e.dead = true;
    Writer w;
    w.put(kWire);
    w.put(g_epoch);
    w.put(g_mapHash);
    w.put(id);
    w.put(Loc(e.obj));
    SendMsg(kMsgDeath, w.b.data(), w.b.size(), kToAll, true);
    ++g_st.deathsSent;
    Log("rep: host enemy #%u %s died -> death sent", id, e.path.c_str());
}

void PlayerSwarmTick(void* localPawn, double now);
void HostTick(const LocalPlayer& lp, double now) {
    // Where the players are (the server copy's own pawn does not count).
    std::vector<FVector> players;
    if (!ServerModeActive()) players.push_back(lp.location);
    int clients = 0;
    for (auto& r : RemotePlayers()) {
        if (r.map != g_map || r.ageMs > 3000) continue;
        players.push_back(r.location);
        ++clients;
    }
    const bool wasActive = g_hostActive;
    g_hostActive = g_enabled && IsNetActive() && clients > 0;
    if (g_hostActive != wasActive) Log("rep: host replication %s (%d client(s) in %s)", g_hostActive ? "ACTIVE" : "inactive", clients, g_map.c_str());
    if (!g_hostActive) return;
    PlayerSwarmTick(lp.pawn, now);

    // Tracked enemies that vanished.
    for (auto it = g_host.begin(); it != g_host.end();) {
        HostEnemy& e = it->second;
        if (!Alive(e.obj, e.index) || Deleted(e.obj)) {
            if (!e.dead) {
                Writer w;
                w.put(kWire);
                w.put(g_epoch);
                w.put(g_mapHash);
                w.put(it->first);
                SendMsg(kMsgDespawn, w.b.data(), w.b.size(), kToAll, true);
                // Shift 9: the third 'MimicGuy' (5-Hephaestus, SpawnedAssassin0, 124 hp) vanished like this and the
                // mimic-room door never unlocked; where it was last helps tell a fall out of the world from a cull.
                Log("rep: host enemy #%u %s removed without dying (last at %.0f,%.0f,%.0f, %.0f uu from the nearest player) -> despawn sent",
                    it->first, e.path.c_str(), e.lastPos.X, e.lastPos.Y, e.lastPos.Z, e.dist);
            }
            g_hostIds.erase(e.obj);
            it = g_host.erase(it);
        } else {
            ++it;
        }
    }

    std::vector<uint16_t> send, farIds;
    for (void* p : LevelPawns(lp.pawn)) {
        if (!IsEnemy(p) || Deleted(p)) continue;
        float d = 1e9f;
        const FVector l = Loc(p);
        for (auto& x : players) d = std::min(d, Dist(l, x));
        auto it = g_hostIds.find(p);
        const float hp = Health(p);
        if (it == g_hostIds.end()) {
            // Every live enemy of the level is announced, near or far, active or dormant (ceiling
            // crawlers, scripted ambushers): clients match all of them and suppress nothing the
            // host has. The radius only decides the snapshot rate.
            if (hp <= 0.f) continue;
            if (g_nextId >= 0xFFF0) continue;
            const uint16_t id = g_nextId++;
            HostEnemy e;
            e.obj = p;
            e.index = ObjIndex(p);
            e.path = ObjectPath(p);
            e.cls = ClassName(p);
            e.lastPos = l;
            e.lastT = now;
            g_host[id] = e;
            g_hostIds[p] = id;
            if (!g_apiChecked) CheckApi(p);
            SendAnnounce(id, g_host[id], kToAll);
            ++g_st.announced;
            Log("rep: host enemy #%u %s (%s) hp %.0f at %.0f uu -> announced", id, e.path.c_str(), e.cls.c_str(), hp, d);
            it = g_hostIds.find(p);
        }
        HostEnemy& e = g_host[it->second];
        if (e.dead) continue;
        if (hp <= 0.f) {
            HostDeath(it->second, e);
            continue;
        }
        // velocity from position (AI moves by root motion; Velocity is not meaningful)
        const double dt = now - e.lastT;
        if (dt > 0.02) {
            const float k = dt > 0.5 ? 1.f : 0.6f;
            const float inv = static_cast<float>(1.0 / dt);
            e.vel.X += ((l.X - e.lastPos.X) * inv - e.vel.X) * k;
            e.vel.Y += ((l.Y - e.lastPos.Y) * inv - e.vel.Y) * k;
            e.vel.Z += ((l.Z - e.lastPos.Z) * inv - e.vel.Z) * k;
            e.lastPos = l;
            e.lastT = now;
        }
        e.dist = d;
        if (d <= g_radius) send.push_back(it->second);  // near: every tick
        else farIds.push_back(it->second);                 // far: keepalive (see below)
    }
    std::sort(send.begin(), send.end(), [](uint16_t a, uint16_t b) { return g_host[a].dist < g_host[b].dist; });
    const size_t budget = static_cast<size_t>(kMaxPerPacket * kMaxPackets);
    if (send.size() > budget) send.resize(budget);
    // Keepalive: every other live enemy at least about once a second (oldest first), so idle or
    // far replicas keep their state and are never mistaken for stale ones.
    std::sort(farIds.begin(), farIds.end(), [](uint16_t a, uint16_t b) { return g_host[a].lastSent < g_host[b].lastSent; });
    for (uint16_t id : farIds) {
        if (send.size() >= budget) break;
        if (now - g_host[id].lastSent >= 1.0) send.push_back(id);
    }
    for (uint16_t id : send) g_host[id].lastSent = now;
    // Roster of every live enemy id (unreliable, every 2 s): clients ask for ids they lack and
    // drop replicas the host no longer has.
    if (now - g_lastRoster >= 2.0) {
        g_lastRoster = now;
        std::vector<uint16_t> ids;
        for (auto& kv : g_host)
            if (!kv.second.dead) ids.push_back(kv.first);
        if (ids.size() > 480) ids.resize(480);
        Writer w;
        w.put(kWire);
        w.put(g_epoch);
        w.put(g_mapHash);
        w.put(static_cast<uint16_t>(ids.size()));
        for (uint16_t id : ids) w.put(id);
        SendMsg(kMsgRoster, w.b.data(), w.b.size(), kToAll, false);
        ++g_st.rosters;
    }

    for (size_t start = 0; start < send.size(); start += kMaxPerPacket) {
        const size_t end = std::min(send.size(), start + kMaxPerPacket);
        Writer w;
        w.put(kWire);
        w.put(g_epoch);
        w.put(g_mapHash);
        w.put(static_cast<uint8_t>(end - start));
        for (size_t i = start; i < end; ++i) {
            const uint16_t id = send[i];
            HostEnemy& e = g_host[id];
            if (g_apiOk && g_hostSample) {
                SampleChannel(e.obj, 0, e.ch[0], now);
                SampleChannel(e.obj, 2, e.ch[1], now);
            }
            if (g_hostSample && now - e.targetPoll > 0.5) {
                e.targetPoll = now;
                e.target = TargetId(e.obj, lp.pawn);
            }
            uint8_t flags = 0;
            if (Prop<uint8_t>(e.obj, "MovementRate", 0) == 1) flags |= kFRun;
            if (e.ch[0].nameId != kNoName) flags |= kFCh0;
            if (e.ch[1].nameId != kNoName) flags |= kFCh2;
            w.put(id);
            w.put(Loc(e.obj));
            w.put(static_cast<uint16_t>(Yaw(e.obj)));
            w.put(Q16(e.vel.X));
            w.put(Q16(e.vel.Y));
            w.put(Q16(e.vel.Z));
            w.put(Health(e.obj));
            w.put(Prop<float>(e.obj, "MaxHealth", 0.f));
            w.put(flags);
            w.put(e.target);
            for (int c = 0; c < 2; ++c) {
                const ChanSample& s = e.ch[c];
                if (s.nameId == kNoName) continue;
                double age = s.startAge + (now - s.startT);
                w.put(s.nameId);
                w.put(s.seq);
                w.put(static_cast<uint8_t>(age * 20.0 > 255.0 ? 255 : age * 20.0));
                w.put(s.flags);
            }
        }
        SendMsg(kMsgSnap, w.b.data(), w.b.size(), kToAll, false);
        ++g_st.snapsSent;
        g_st.entriesSent += static_cast<unsigned>(end - start);
    }
}

// Shift 14 (user: turrets "not aiming where they shoot", hacked state not shown): the host sends turret and camera
// state at 10 Hz: per enemy id, TurretRotation (the gun's aim; the snapshot carries only the base yaw) and
// bIsHacked. Clients write them on the replica.
bool TurretLike(void* a) { return IsA(a, "Turret") || IsA(a, "SecurityCamera"); }
void HostTurretTick(double now) {
    static double at = 0;
    if (now - at < 0.1) return;
    at = now;
    Writer w;
    w.put(kWire);
    w.put(g_epoch);
    w.put(g_mapHash);
    const size_t countAt = w.b.size();
    w.put(static_cast<uint8_t>(0));
    uint8_t count = 0;
    for (auto& kv : g_host) {
        HostEnemy& e = kv.second;
        if (e.dead || !e.obj || count >= 48 || e.dist > g_radius || !TurretLike(e.obj)) continue;
        const int off = FindPropertyOffset(e.obj, "TurretRotation");
        FRotator rot{};
        if (off < 0 || !Rd(U(e.obj) + off, rot)) continue;
        const int hacked = GetBoolProp(e.obj, "bIsHacked");
        w.put(kv.first);
        w.put(rot);
        w.put(static_cast<int8_t>(hacked));
        ++count;
    }
    if (!count) return;
    w.b[countAt] = count;
    SendMsg(kMsgTurret, w.b.data(), w.b.size(), kToAll, false);
}

void FlushHostFires() {
    if (g_pendingFires.empty()) return;
    std::vector<PendingFire> v;
    v.swap(g_pendingFires);
    for (auto& f : v) {
        auto it = g_host.find(f.id);
        if (it == g_host.end() || !Alive(f.weapon, f.index)) continue;
        const FVector s = Prop<FVector>(f.weapon, "LastTraceFireStart", FVector{});
        const FVector e = Prop<FVector>(f.weapon, "LastTraceFireEnd", FVector{});
        const bool fresh = (e.X != f.prevEnd.X || e.Y != f.prevEnd.Y || e.Z != f.prevEnd.Z) && (e.X != 0.f || e.Y != 0.f);
        uint8_t flags = 0;
        if (IsA(f.weapon, "AIMeleeWeapon")) flags |= 1;
        if (fresh) flags |= 2;
        Writer w;
        w.put(kWire);
        w.put(g_epoch);
        w.put(g_mapHash);
        w.put(f.id);
        w.put(flags);
        w.put(s);
        w.put(e);
        SendMsg(kMsgFire, w.b.data(), w.b.size(), kToAll, false);
        ++g_st.firesSent;
        if (g_verbose) Log("rep: host enemy #%u fired (%s%s)", f.id, (flags & 1) ? "melee" : "ranged", fresh ? ", trace" : "");
    }
}

void OnRequest(uint8_t from, const uint8_t* p, size_t n) {
    if (!IsHost()) return;
    Reader r{p, n};
    if (r.get<uint8_t>() != kWire) return;
    const uint16_t epoch = r.get<uint16_t>();
    const uint32_t mh = r.get<uint32_t>();
    if (!r.ok || epoch != g_epoch || mh != g_mapHash) return;
    const uint8_t kind = r.get<uint8_t>();
    const uint8_t count = r.get<uint8_t>();
    unsigned sent = 0;
    for (uint8_t i = 0; r.ok && i < count; ++i) {
        const uint16_t id = r.get<uint16_t>();
        if (!r.ok) break;
        if (kind == 1) {
            SendName(id, from);
            ++sent;
            continue;
        }
        auto it = g_host.find(id);
        if (it == g_host.end() || it->second.dead || !Alive(it->second.obj, it->second.index)) continue;
        SendAnnounce(id, it->second, from);
        ++sent;
    }
    if (g_verbose || sent) Log("rep: player %u asked for %u %s; sent %u", from, count, kind == 1 ? "clip name(s)" : "enemy(ies)", sent);
}

// ================================ CLIENT ============================================================
struct Sample {
    double t;
    FVector pos, vel;
    int32_t yaw;
};
struct Orig {
    uint8_t physics = 2, lod = 4;
    bool hidden = false, collide = true, block = true;
};
struct ChanPlay {
    uint16_t nameId = kNoName;
    uint8_t seq = 0;
    int handle = 0;
    bool loop = false;
    bool applied = false;
};
struct Replica {
    uint16_t id = 0;
    void* obj = nullptr;
    int32_t index = -1;
    std::string hostPath, cls, how;
    bool spawned = false, frozen = false, released = false;
    bool gone = false;    // the local object was destroyed (e.g. by a local script): re-create it
    bool noLoco = false;  // no AnimationLocomotion (turrets, cameras): don't try again
    double adoptedAt = 0;
    int inDamage = 0;
    Orig orig;
    std::deque<Sample> hist;
    double lastRecv = 0, lastLocalHit = -10, localDeadSince = 0;
    float hostHp = 0.f, hostMax = 0.f;
    bool run = false, lastRun = false, runSet = false;
    uint8_t target = kNoTarget;
    // host clip state (from snapshots) and what we play
    uint16_t wantName[2] = {kNoName, kNoName};
    uint8_t wantSeq[2] = {0, 0}, wantAge[2] = {0, 0}, wantFlags[2] = {0, 0};
    ChanPlay play[2];
    double locoT = 0, watchT = 0;
    // clip mode
    int clipSet = -2;  // -2 unknown, -1 none
    int clipState = -1, clipHandle = 0;
    // fire fx
    void* fxWeapon = nullptr;
    FNameValue fxTag{};
    double fxUntil = 0;
};
std::map<uint16_t, Replica> g_reps;
std::map<void*, uint16_t> g_repByObj;
std::map<std::string, uint16_t> g_repByPath;
struct Suppressed {
    int32_t index;
    Orig orig;
    bool hidden;  // false: "pending" (frozen but visible, may still be matched); true: hidden
};
std::map<void*, Suppressed> g_supp;
uint16_t g_cliEpoch = 0;
bool g_cliEpochKnown = false;
double g_lastSnap = -100;
bool g_cliActive = false;
std::map<uint16_t, std::string> g_cliNames;
std::map<uint16_t, double> g_asked, g_askedNames;  // id -> time asked
std::set<uint16_t> g_failed;
std::map<uint16_t, double> g_failedAt;
double g_suppScan = 0;
// Suppression policy (client): a local enemy that is not a replica is
//  - frozen but left visible ("pending") if it existed when replication became active: the host
//    may still announce it (names can differ between copies: puppets consume spawn numbers),
//  - hidden once the host's roster is fully matched ("settled": the host has no such enemy), or
//    right away if it appeared after activation (the client's own spawners: host spawns arrive as
//    announces and are matched to it or spawned).
double g_activeSince = 0;
std::set<void*> g_preexisting;
std::set<uint16_t> g_roster;
double g_rosterAt = -100;
bool g_settled = false;
void* g_spawnMgr = nullptr;
bool g_repopSaved = false;
uint32_t g_repopOrig = 0;
int g_repopOff = -1;
std::map<std::string, void*> g_classCache;
// !rep drivetest
bool g_testOn = false;
FVector g_testCenter{};
double g_testT0 = 0;

void ApplyFreeze(void* a, bool freeze, const Orig& o) {
    if (freeze) {
        SetLod(a, 0);
        SetVision(a, false);
        SetPhys(a, 0);
    } else {
        SetLod(a, o.lod ? o.lod : 4);
        SetVision(a, true);
        SetPhys(a, o.physics);
    }
}
Orig ReadOrig(void* a) {
    Orig o;
    o.physics = Prop<uint8_t>(a, "Physics", 2);
    if (o.physics == 0) o.physics = 2;  // a live enemy with PHYS_None was frozen by someone: walk
    o.lod = Prop<uint8_t>(a, "AI_LOD_Level", 4);
    if (o.lod == 0) o.lod = 4;
    o.hidden = (Prop<uint32_t>(a, "bHidden", 0) & 0x40) != 0;
    o.collide = (Prop<uint32_t>(a, "bCollideActors", 1) & 0x1) != 0;
    o.block = (Prop<uint32_t>(a, "bBlockActors", 4) & 0x4) != 0;
    return o;
}

void HideSuppressed(void* a, Suppressed& s, const char* why) {
    if (s.hidden) return;
    SetHiddenA(a, true);
    if (MayWrite(a, "SetCollision")) ActorSetCollision(a, false, false);
    s.hidden = true;
    ++g_st.suppressed;
    Log("rep: suppressed local enemy %s (%s): %s", ObjectPath(a).c_str(), ClassName(a).c_str(), why);
}
void Suppress(void* a, bool hide, const char* why) {
    Suppressed s{ObjIndex(a), ReadOrig(a), false};
    ApplyFreeze(a, true, s.orig);
    if (hide) HideSuppressed(a, s, why);
    else {
        ++g_st.pending;
        Log("rep: local enemy %s (%s) frozen, waiting for a host match", ObjectPath(a).c_str(), ClassName(a).c_str());
    }
    g_supp[a] = s;
}
void Unsuppress(void* a, const Suppressed& s, bool thaw) {
    if (!Alive(a, s.index)) return;
    if (s.hidden) {
        SetHiddenA(a, s.orig.hidden);
        if (MayWrite(a, "SetCollision")) ActorSetCollision(a, s.orig.collide, s.orig.block);
    }
    if (thaw && Health(a) > 0.f) ApplyFreeze(a, false, s.orig);
}

void ForgetReplica(std::map<uint16_t, Replica>::iterator it, bool thaw) {
    Replica& r = it->second;
    if (thaw && r.frozen && !r.released && Alive(r.obj, r.index) && Health(r.obj) > 0.f) {
        ApplyFreeze(r.obj, false, r.orig);
        if (r.play[0].handle && r.play[0].loop) EaseOut(r.obj, r.play[0].handle, 0.2f);
        Log("rep: replica #%u %s released to local AI", r.id, ObjectName(r.obj).c_str());
    }
    g_repByObj.erase(r.obj);
    if (!r.hostPath.empty()) g_repByPath.erase(r.hostPath);
    g_reps.erase(it);
}

void SetRepopulation(bool clientActive, void* localPawn) {
    if (clientActive && !g_repopSaved) {
        void* level = localPawn ? reinterpret_cast<void*>(P(U(localPawn) + kActLevel)) : nullptr;
        void* sm = level ? PropPtr(level, "SpawningManager") : nullptr;
        if (!sm || !IsA(sm, "SpawningManager")) {
            static void* warned = nullptr;
            if (warned != level) Log("rep: no SpawningManager on the level (%p); repopulation not touched", sm);
            warned = level;
            return;
        }
        g_repopOff = FindPropertyOffset(sm, "bRepopulationEnabled");
        uint32_t v = 0;
        if (g_repopOff < 0 || !Rd(U(sm) + g_repopOff, v)) return;
        g_spawnMgr = sm;
        g_repopOrig = v & 1;
        g_repopSaved = true;
        Wr(U(sm) + g_repopOff, v & ~1u);
        Log("rep: client spawner repopulation off (was %s)", g_repopOrig ? "on" : "off");
    } else if (!clientActive && g_repopSaved) {
        uint32_t v = 0;
        if (g_spawnMgr && Rd(U(g_spawnMgr) + g_repopOff, v)) {
            Wr(U(g_spawnMgr) + g_repopOff, (v & ~1u) | g_repopOrig);
            Log("rep: client spawner repopulation restored (%s)", g_repopOrig ? "on" : "off");
        }
        g_repopSaved = false;
        g_spawnMgr = nullptr;
    }
}

void ClientReleaseAll(bool touch, void* localPawn) {
    for (auto it = g_reps.begin(); it != g_reps.end();) {
        if (it->first == kTestId) {
            ++it;
            continue;
        }
        auto cur = it++;
        if (touch) ForgetReplica(cur, true);
        else {
            g_repByObj.erase(cur->second.obj);
            g_repByPath.erase(cur->second.hostPath);
            g_reps.erase(cur);
        }
    }
    if (touch)
        for (auto& kv : g_supp) Unsuppress(kv.first, kv.second, true);
    if (!g_supp.empty()) Log("rep: %s %u suppressed local enemies", touch ? "restored" : "forgot", static_cast<unsigned>(g_supp.size()));
    g_supp.clear();
    if (touch) SetRepopulation(false, localPawn);
    else g_repopSaved = false;
    g_cliNames.clear();
    g_asked.clear();
    g_askedNames.clear();
    g_failed.clear();
    g_failedAt.clear();
    g_preexisting.clear();
    g_roster.clear();
    g_rosterAt = -100;
    g_settled = false;
}

bool CheckEpoch(uint16_t epoch, uint32_t mh) {
    if (mh != g_mapHash || IsHost()) return false;
    if (!g_cliEpochKnown || epoch != g_cliEpoch) {
        if (g_cliEpochKnown) {
            Log("rep: host epoch %u -> %u (host reloaded); releasing replicas", g_cliEpoch, epoch);
            ClientReleaseAll(true, ReadLocalPlayer().pawn);
        }
        g_cliEpoch = epoch;
        g_cliEpochKnown = true;
    }
    return true;
}

void* LoadedClass(const std::string& name) {
    auto it = g_classCache.find(name);
    if (it != g_classCache.end()) return it->second;
    void* c = FindLoadedClass(name.c_str());
    if (!c) CapMap(g_classCache, 2048);  // class names come from the wire
    g_classCache[name] = c;
    return c;
}

// A body that can't take damage (arena-retired enemy, puppet clone) must never become a replica:
// LAN test, Horde after FFA: hits on such replicas lost 0 hp, so the host's enemy was invincible.
bool NoDamageBody(void* o) {
    if (FindPropertyOffset(o, "bDoNotTakeAnyDamage") != 0x74C) return false;
    uint32_t bits = 0;
    return Rd(U(o) + 0x74C, bits) && (bits & 0x2);
}

void Adopt(uint16_t id, const std::string& cls, const std::string& path, const FVector& loc, int32_t yaw, float hp,
           float maxHp) {
    if (g_reps.count(id)) return;
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn) return;
    void* obj = nullptr;
    const char* how = "";
    // 1. same object path and close by (map-placed / saved enemies). Runtime spawn names can differ
    //    between copies (each puppet takes a spawn number), so a same-named enemy far away is not it.
    if (void* o = FindObjectByPath(path)) {
        if (IsEnemy(o) && !Deleted(o) && !NoDamageBody(o) && Health(o) > 0.f && ClassName(o) == cls &&
            !g_repByObj.count(o) && Dist(Loc(o), loc) < 800.f) {
            obj = o;
            how = "path";
            ++g_st.adoptedPath;
        }
    }
    // 2. nearest unmatched local enemy of the same class, whatever its name (the client's own copy
    //    of the same spawn / scripted event; pending and suppressed ones included)
    if (!obj) {
        float best = 1500.f;
        for (void* p : LevelPawns(lp.pawn)) {
            if (!IsEnemy(p) || g_repByObj.count(p) || Deleted(p) || NoDamageBody(p) || Health(p) <= 0.f ||
                ClassName(p) != cls)
                continue;
            const float d = Dist(Loc(p), loc);
            if (d < best) {
                best = d;
                obj = p;
            }
        }
        if (obj) {
            how = "twin";
            ++g_st.adoptedTwin;
        }
    }
    // 3. spawn one
    bool spawned = false;
    if (!obj) {
        void* c = LoadedClass(cls);
        if (c) obj = SpawnActorOfClass(c, loc, FRotator{0, yaw, 0});
        if (!obj) {
            ++g_st.matchFailed;
            g_failed.insert(id);
            g_failedAt[id] = Now();
            Log("rep: enemy #%u %s (%s): no match and spawn failed (class %s); skipped", id, path.c_str(), cls.c_str(),
                c ? "loaded" : "NOT loaded");
            return;
        }
        spawned = true;
        how = "spawned";
        ++g_st.spawned;
    }
    Replica r;
    r.id = id;
    r.obj = obj;
    r.index = ObjIndex(obj);
    r.hostPath = path;
    r.cls = cls;
    r.how = how;
    r.spawned = spawned;
    auto s = g_supp.find(obj);
    if (s != g_supp.end()) {
        r.orig = s->second.orig;  // was pending/suppressed: frozen already; unhide, restore collision
        if (s->second.hidden) {
            SetHiddenA(obj, r.orig.hidden);
            if (MayWrite(obj, "SetCollision")) ActorSetCollision(obj, r.orig.collide, r.orig.block);
        }
        g_supp.erase(s);
    } else {
        r.orig = ReadOrig(obj);
        ApplyFreeze(obj, true, r.orig);
    }
    r.frozen = true;
    r.adoptedAt = Now();
    r.hostHp = hp;
    r.hostMax = maxHp;
    r.lastRecv = Now();
    r.hist.push_back(Sample{Now(), loc, FVector{}, yaw});
    MoveTo(obj, loc, yaw);
    if (maxHp > 0.f) SetProp(obj, "MaxHealth", maxHp);
    if (hp > 0.f) SetProp(obj, "Health", hp);
    if (!g_apiChecked) CheckApi(obj);
    g_repByObj[obj] = id;
    g_repByPath[path] = id;
    g_reps[id] = r;
    g_failed.erase(id);
    g_asked.erase(id);
    Log("rep: enemy #%u %s (%s) -> replica %s (%s), hp %.0f/%.0f", id, path.c_str(), cls.c_str(),
        ObjectPath(obj).c_str(), how, hp, maxHp);
}

void OnAnnounce(uint8_t from, const uint8_t* p, size_t n) {
    if (from != 0 || !g_follow) return;
    Reader r{p, n};
    if (r.get<uint8_t>() != kWire) return;
    const uint16_t epoch = r.get<uint16_t>();
    const uint32_t mh = r.get<uint32_t>();
    const uint16_t id = r.get<uint16_t>();
    const FVector loc = r.get<FVector>();
    const uint16_t yaw = r.get<uint16_t>();
    const float hp = r.get<float>();
    const float maxHp = r.get<float>();
    const std::string cls = r.str();
    const std::string path = r.str();
    if (!r.ok || !CheckEpoch(epoch, mh)) return;
    if (hp <= 0.f) return;
    Adopt(id, cls, path, loc, yaw, hp, maxHp);
}

void OnName(uint8_t from, const uint8_t* p, size_t n) {
    if (from != 0) return;
    Reader r{p, n};
    if (r.get<uint8_t>() != kWire) return;
    const uint16_t epoch = r.get<uint16_t>();
    const uint32_t mh = r.get<uint32_t>();
    const uint16_t id = r.get<uint16_t>();
    const std::string s = r.str();
    if (!r.ok || !CheckEpoch(epoch, mh)) return;
    g_cliNames[id] = s;
    g_askedNames.erase(id);
}

void KillReplica(Replica& r, const char* why) {
    if (r.released || !Alive(r.obj, r.index)) return;
    const float hp = Health(r.obj);
    if (hp <= 0.f) {
        r.released = true;
        return;
    }
    // Unfreeze first so the death (animation / ragdoll) runs like on a normal enemy.
    ApplyFreeze(r.obj, false, r.orig);
    r.released = true;
    r.frozen = false;
    struct {
        uint8_t type, pad[3];
        float amount, chance;
        void* damager;
    } sp{8 /*GenericPiercing*/, {}, 1e6f, 1.f, nullptr};
    bool ok = false;
    if (MayWrite(r.obj, "TakeSimpleDamage") && FunctionParmsSize(r.obj, L"TakeSimpleDamage") == sizeof(sp)) {
        ScopedNoScriptHooks quiet;
        ok = CallFunction(r.obj, L"TakeSimpleDamage", &sp, sizeof(sp));
    }
    // LAN test, Horde: some replicas ignored all damage, so the host's death left them standing
    // and shootable. Force the kill, and if even that fails take the body out of play.
    const char* extra = "";
    if (Health(r.obj) > 0.f) {
        if (CombatKillPawn(r.obj, "StandardBulletStimuliSet")) extra = "  (forced kill)";
        else {
            ArenaRemoveEnemy(r.obj);
            extra = "  (would not die: removed)";
        }
    }
    ++g_st.deathsApplied;
    Log("rep: replica #%u %s killed (%s) -> %d, health %.1f -> %.1f%s%s", r.id, ObjectName(r.obj).c_str(), why, ok, hp,
        Health(r.obj), Health(r.obj) > 0.f ? "  STILL ALIVE" : "", extra);
}

void OnDeath(uint8_t from, const uint8_t* p, size_t n) {
    if (from != 0) return;
    Reader r{p, n};
    if (r.get<uint8_t>() != kWire) return;
    const uint16_t epoch = r.get<uint16_t>();
    const uint32_t mh = r.get<uint32_t>();
    const uint16_t id = r.get<uint16_t>();
    if (!r.ok || !CheckEpoch(epoch, mh)) return;
    auto it = g_reps.find(id);
    if (it == g_reps.end()) {
        if (g_verbose) Log("rep: death of unknown enemy #%u ignored", id);
        return;
    }
    KillReplica(it->second, "host death");
}

// Shift 14 (6-Resi 21:58, user: "a security bot that is not flying, shooting at the co-op bots"): Destroy on a
// SpawnedDeck5MediumSecurityBot replica returned 1 but the bot stayed (hp 600, on the floor) after the host removed
// it. 1 s after a Destroy, a survivor is frozen, hidden with its attachments and loses collision.
struct DespawnCheck {
    void* obj;
    int32_t index;
    double at;
};
std::vector<DespawnCheck> g_despawnCheck;
void CheckDespawns(double now) {
    for (size_t i = 0; i < g_despawnCheck.size();) {
        DespawnCheck& d = g_despawnCheck[i];
        if (now < d.at) {
            ++i;
            continue;
        }
        if (Alive(d.obj, d.index) && !Deleted(d.obj) && !g_repByObj.count(d.obj)) {
            auto it = g_supp.find(d.obj);
            if (it == g_supp.end()) {
                Suppressed s{d.index, ReadOrig(d.obj), false};
                ApplyFreeze(d.obj, true, s.orig);
                HideSuppressed(d.obj, s, "survived Destroy after the host removed it");
                g_supp[d.obj] = s;
            } else if (!it->second.hidden) {
                HideSuppressed(d.obj, it->second, "survived Destroy after the host removed it");
            }
        }
        g_despawnCheck.erase(g_despawnCheck.begin() + i);
    }
}

void OnDespawn(uint8_t from, const uint8_t* p, size_t n) {
    if (from != 0) return;
    Reader r{p, n};
    if (r.get<uint8_t>() != kWire) return;
    const uint16_t epoch = r.get<uint16_t>();
    const uint32_t mh = r.get<uint32_t>();
    const uint16_t id = r.get<uint16_t>();
    if (!r.ok || !CheckEpoch(epoch, mh)) return;
    auto it = g_reps.find(id);
    if (it == g_reps.end()) return;
    Replica& rep = it->second;
    if (Alive(rep.obj, rep.index) && !rep.released && MayWrite(rep.obj, "Destroy")) {
        uint8_t parms[16] = {};
        const bool ok = CallFunction(rep.obj, L"Destroy", parms, sizeof(parms));
        Log("rep: replica #%u %s removed on the host -> Destroy %d", id, ObjectName(rep.obj).c_str(), ok);
        g_despawnCheck.push_back({rep.obj, rep.index, Now() + 1.0});
    }
    g_repByObj.erase(rep.obj);
    g_repByPath.erase(rep.hostPath);
    g_reps.erase(it);
}

void PlayFire(Replica& r, uint8_t flags, const FVector& end) {
    if (flags & 1) return;  // melee: the attack clip is the visual
    if (g_trigger.size < 0) {
        LocalPlayer lp = ReadLocalPlayer();
        ResolveLayout(lp.pawn, L"TriggerEffectEvent", g_trigger);
        ResolveLayout(lp.pawn, L"UnTriggerEffectEvent", g_untrigger);
    }
    void* weapon = PropPtr(r.obj, "ActiveHoldable");
    if (!weapon || !IsA(weapon, "Weapon")) return;
    void* ammo = PropPtr(weapon, "CurrentAmmoSelection");
    FNameValue tag{};
    if (ammo) Rd(U(ammo) + 0x28, tag);  // UObject.Name of the ammo class
    if (r.fxWeapon) TriggerFx(r.fxWeapon, L"Fired", r.fxTag, false);
    const bool a = TriggerFx(weapon, L"Fired", tag, true);
    const bool b = TriggerFx(weapon, L"FiredSound", tag, true);
    r.fxWeapon = weapon;
    r.fxTag = tag;
    r.fxUntil = Now() + 0.12;
    bool c = false, d = false;
    {
        struct { FNameValue ammo; } q{tag};
        if (FunctionParmsSize(weapon, L"RunOnFiredEmitters") == sizeof(q)) c = CallFunction(weapon, L"RunOnFiredEmitters", &q, sizeof(q));
    }
    if (flags & 2) {
        struct { FNameValue ammo; FVector s, e; } q{tag, Loc(weapon), end};
        if (FunctionParmsSize(weapon, L"RunTracerEmitters") == sizeof(q)) d = CallFunction(weapon, L"RunTracerEmitters", &q, sizeof(q));
    }
    ++g_st.firesPlayed;
    if (g_verbose) Log("rep: replica #%u fired: Fired=%d sound=%d emitters=%d tracer=%d", r.id, a, b, c, d);
}

void OnFire(uint8_t from, const uint8_t* p, size_t n) {
    if (from != 0) return;
    Reader r{p, n};
    if (r.get<uint8_t>() != kWire) return;
    const uint16_t epoch = r.get<uint16_t>();
    const uint32_t mh = r.get<uint32_t>();
    const uint16_t id = r.get<uint16_t>();
    const uint8_t flags = r.get<uint8_t>();
    r.get<FVector>();
    const FVector end = r.get<FVector>();
    if (!r.ok || !CheckEpoch(epoch, mh)) return;
    auto it = g_reps.find(id);
    if (it == g_reps.end() || it->second.released || !Alive(it->second.obj, it->second.index)) return;
    PlayFire(it->second, flags, end);
}

void Ask(uint8_t kind, std::vector<uint16_t>& ids) {
    if (ids.empty()) return;
    if (ids.size() > 200) ids.resize(200);
    Writer w;
    w.put(kWire);
    w.put(g_cliEpoch);
    w.put(g_mapHash);
    w.put(kind);
    w.put(static_cast<uint8_t>(ids.size()));
    for (uint16_t id : ids) w.put(id);
    SendMsg(kMsgRequest, w.b.data(), w.b.size(), kToHost, true);
    ++g_st.requests;
}

void OnRoster(uint8_t from, const uint8_t* p, size_t n) {
    if (from != 0 || !g_follow) return;
    Reader r{p, n};
    if (r.get<uint8_t>() != kWire) return;
    const uint16_t epoch = r.get<uint16_t>();
    const uint32_t mh = r.get<uint32_t>();
    const uint16_t count = r.get<uint16_t>();
    if (!r.ok || !CheckEpoch(epoch, mh)) return;
    std::set<uint16_t> ids;
    for (uint16_t i = 0; i < count && r.ok; ++i) {
        const uint16_t id = r.get<uint16_t>();
        if (r.ok) ids.insert(id);
    }
    if (!r.ok) return;
    const double now = Now();
    g_roster = ids;
    g_rosterAt = now;
    ++g_st.rostersRecv;
    // Every host enemy gets announced, even one that is never in a snapshot.
    std::vector<uint16_t> ask;
    for (uint16_t id : ids) {
        if (g_reps.count(id)) continue;
        if (g_failed.count(id) && now - g_failedAt[id] < 5.0) continue;
        auto a = g_asked.find(id);
        if (a != g_asked.end() && now - a->second < 2.0) continue;
        g_asked[id] = now;
        ask.push_back(id);
    }
    Ask(0, ask);
    // Replicas the host no longer has (a lost despawn): back to a suppressed local enemy.
    if (count >= 480) return;  // truncated roster: can't tell
    for (auto it = g_reps.begin(); it != g_reps.end();) {
        Replica& rep = it->second;
        if (it->first == kTestId || ids.count(it->first) || rep.released || now - rep.adoptedAt < 4.0 ||
            !Alive(rep.obj, rep.index)) {
            ++it;
            continue;
        }
        void* obj = rep.obj;
        Log("rep: replica #%u (%s) is not in the host roster; suppressing it", it->first, rep.hostPath.c_str());
        auto cur = it++;
        g_repByObj.erase(obj);
        g_repByPath.erase(cur->second.hostPath);
        Suppressed s{cur->second.index, cur->second.orig, false};
        g_reps.erase(cur);
        HideSuppressed(obj, s, "no longer on the host");
        g_supp[obj] = s;
    }
}

void OnOff(uint8_t from, const uint8_t* p, size_t n) {
    if (from != 0 || n < 1 || p[0] != kWire) return;
    Log("rep: the host switched enemy replication off");
    g_lastSnap = -100;  // inactive at the next frame: everything back to local AI
}

void OnTurret(uint8_t from, const uint8_t* p, size_t n) {
    if (from != 0 || !g_follow) return;
    Reader r{p, n};
    if (r.get<uint8_t>() != kWire) return;
    const uint16_t epoch = r.get<uint16_t>();
    const uint32_t mh = r.get<uint32_t>();
    const uint8_t count = r.get<uint8_t>();
    if (!r.ok || !g_cliEpochKnown || !CheckEpoch(epoch, mh)) return;
    for (uint8_t i = 0; i < count; ++i) {
        const uint16_t id = r.get<uint16_t>();
        const FRotator rot = r.get<FRotator>();
        const int8_t hacked = r.get<int8_t>();
        if (!r.ok) return;
        auto it = g_reps.find(id);
        if (it == g_reps.end() || it->second.gone || !it->second.obj || !Alive(it->second.obj, it->second.index)) continue;
        void* o = it->second.obj;
        if (!MayWrite(o, "turret state")) continue;
        const int off = FindPropertyOffset(o, "TurretRotation");
        if (off >= 0) Wr(U(o) + off, rot);
        if (hacked >= 0 && GetBoolProp(o, "bIsHacked") != hacked) {
            Log("rep: turret %s (id %u) hacked %d -> %d (host state)", ObjectName(o).c_str(), id, GetBoolProp(o, "bIsHacked"), hacked);
            SetBoolProp(o, "bIsHacked", hacked == 1);
        }
    }
}

void OnSnap(uint8_t from, const uint8_t* p, size_t n) {
    PERF_SCOPE("rep.snap-recv");
    if (from != 0 || !g_follow) return;
    Reader r{p, n};
    if (r.get<uint8_t>() != kWire) return;
    const uint16_t epoch = r.get<uint16_t>();
    const uint32_t mh = r.get<uint32_t>();
    const uint8_t count = r.get<uint8_t>();
    if (!r.ok || !CheckEpoch(epoch, mh)) return;
    const double now = Now();
    g_lastSnap = now;
    ++g_st.snapsRecv;
    std::vector<uint16_t> askIds, askNames;
    for (uint8_t i = 0; i < count; ++i) {
        const uint16_t id = r.get<uint16_t>();
        const FVector pos = r.get<FVector>();
        const uint16_t yaw = r.get<uint16_t>();
        const int16_t vx = r.get<int16_t>(), vy = r.get<int16_t>(), vz = r.get<int16_t>();
        const float hp = r.get<float>();
        const float maxHp = r.get<float>();
        const uint8_t flags = r.get<uint8_t>();
        const uint8_t target = r.get<uint8_t>();
        uint16_t nm[2] = {kNoName, kNoName};
        uint8_t sq[2] = {0, 0}, ag[2] = {0, 0}, fl[2] = {0, 0};
        for (int c = 0; c < 2; ++c) {
            if (!(flags & (c == 0 ? kFCh0 : kFCh2))) continue;
            nm[c] = r.get<uint16_t>();
            sq[c] = r.get<uint8_t>();
            ag[c] = r.get<uint8_t>();
            fl[c] = r.get<uint8_t>();
        }
        if (!r.ok) break;
        auto it = g_reps.find(id);
        if (it == g_reps.end()) {
            const bool failedRecently = g_failed.count(id) && now - g_failedAt[id] < 5.0;
            auto a = g_asked.find(id);
            if (!failedRecently && (a == g_asked.end() || now - a->second > 2.0)) {
                g_asked[id] = now;
                askIds.push_back(id);
            }
            continue;
        }
        Replica& rep = it->second;
        if (rep.released) {
            // Died here but the host still runs it: after 3 s let it be re-matched (a new replica).
            if (!(flags & kFDead) && rep.localDeadSince > 0 && now - rep.localDeadSince > 3.0) {
                Log("rep: replica #%u died here but lives on the host; making a new one", id);
                g_repByObj.erase(rep.obj);
                g_repByPath.erase(rep.hostPath);
                g_reps.erase(it);
            }
            continue;
        }
        rep.lastRecv = now;
        rep.hist.push_back(Sample{now, pos, FVector{static_cast<float>(vx), static_cast<float>(vy), static_cast<float>(vz)}, yaw});
        while (rep.hist.size() > 2 && now - rep.hist[1].t > 1.0) rep.hist.pop_front();
        rep.hostHp = hp;
        rep.hostMax = maxHp;
        rep.run = (flags & kFRun) != 0;
        rep.target = target;
        for (int c = 0; c < 2; ++c) {
            rep.wantName[c] = nm[c];
            rep.wantSeq[c] = sq[c];
            rep.wantAge[c] = ag[c];
            rep.wantFlags[c] = fl[c];
            if (nm[c] != kNoName && !g_cliNames.count(nm[c])) {
                auto a = g_askedNames.find(nm[c]);
                if (a == g_askedNames.end() || now - a->second > 2.0) {
                    g_askedNames[nm[c]] = now;
                    askNames.push_back(nm[c]);
                }
            }
        }
        if (flags & kFDead) KillReplica(rep, "snapshot");
    }
    Ask(0, askIds);
    Ask(1, askNames);
}

// Interpolated host state at render time.
bool Interp(const std::deque<Sample>& h, double rt, Sample& out) {
    if (h.empty()) return false;
    if (h.size() == 1 || rt <= h.front().t) {
        out = h.front();
        return true;
    }
    const Sample& last = h.back();
    if (rt >= last.t) {
        const float dt = static_cast<float>(std::min(rt - last.t, 0.25));
        out = last;
        out.pos.X += last.vel.X * dt;
        out.pos.Y += last.vel.Y * dt;
        return true;
    }
    for (size_t i = 1; i < h.size(); ++i) {
        if (h[i].t < rt) continue;
        const Sample& a = h[i - 1];
        const Sample& b = h[i];
        const float t = b.t > a.t ? static_cast<float>((rt - a.t) / (b.t - a.t)) : 1.f;
        out = b;
        out.pos = FVector{a.pos.X + (b.pos.X - a.pos.X) * t, a.pos.Y + (b.pos.Y - a.pos.Y) * t,
                          a.pos.Z + (b.pos.Z - a.pos.Z) * t};
        int32_t d = (b.yaw - a.yaw) & 0xFFFF;
        if (d > 32768) d -= 65536;
        out.yaw = (a.yaw + static_cast<int32_t>(d * t)) & 0xFFFF;
        return true;
    }
    out = last;
    return true;
}

void ApplyChannel(Replica& r, int c) {
    const int ch = c == 0 ? 0 : 2;
    ChanPlay& pl = r.play[c];
    const uint16_t want = r.wantName[c];
    if (want == kNoName) {
        if (pl.nameId != kNoName) {
            if (pl.handle && pl.loop) EaseOut(r.obj, pl.handle, 0.25f);
            pl = ChanPlay{};
        }
        return;
    }
    if (pl.applied && pl.nameId == want && pl.seq == r.wantSeq[c]) return;
    auto nm = g_cliNames.find(want);
    if (nm == g_cliNames.end()) return;  // asked for it; try again next frame
    pl.nameId = want;
    pl.seq = r.wantSeq[c];
    pl.applied = true;
    const int flags = r.wantFlags[c] ? r.wantFlags[c] : 1;
    const bool loop = (flags & 8) != 0;
    const float age = r.wantAge[c] / 20.f;
    if (!loop && age > 3.f) return;  // finished long ago on the host
    // 2026-12-25 (3-Market SeeDonkeyKong: the guest crashed 3 times at exe+0x2c1c01 reading 0x30, 1.4 s after the host's
    // DonkeyKong started ME_S_KickBarrel): a scripted one-shot clip (ME_S_*) carries notifies that act through the AI's
    // controller (the barrel kick); on a replica (no controller) that faulted. Scripted clips are not replayed on replicas.
    if (!g_scriptedClips && nm->second.size() > 5 && _strnicmp(nm->second.c_str(), "ME_S_", 5) == 0) {
        static std::set<std::string> noted;
        if (noted.insert(nm->second).second)
            Log("rep: replica #%u: scripted clip %s not replayed (its notifies need the host's AI controller; logged once per clip)", r.id,
                nm->second.c_str());
        return;
    }
    std::wstring w(nm->second.begin(), nm->second.end());
    FNameValue n;
    if (!LookupName(w.c_str(), n) || !AnimValid(r.obj, n)) {
        if (g_verbose) Log("rep: replica #%u clip %s not valid here", r.id, nm->second.c_str());
        return;
    }
    if (c == 0) r.clipState = -1;  // clip mode: replay the loop after the action
    const int h = PlayClip(r.obj, ch, n, 0.15f, flags);
    pl.handle = h;
    pl.loop = loop;
    if (h && age > 0.15f && !loop) SetAnimTime(r.obj, h, age);
    ++g_st.clipsPlayed;
    if (g_verbose) Log("rep: replica #%u ch%d plays %s (flags %d, age %.2f) -> %d", r.id, ch, nm->second.c_str(), flags, age, h);
}

// "anim clip" fallback: splicer locomotion loops on channel 0 (only when the host plays nothing there).
const wchar_t* const kClipSets[][3] = {
    {L"PI_Fidget_A_idle", L"PI_WalkFWD_A_Agg", L"PI_runFWD_agg"},
    {L"SMG_fidget_A_idle", L"smg_walkFWD_agg", L"smg_runFWD_agg"},
    {L"ME_Fidget_A_idle", L"ME_WalkFWD_A_agg", L"ME_runFWD_A_agg"},
};
void ClipLocomotion(Replica& r, float speed) {
    if (r.play[0].nameId != kNoName) return;  // host action on channel 0
    if (r.clipSet == -2) {
        r.clipSet = -1;
        for (int s = 0; s < 3 && r.clipSet < 0; ++s) {
            FNameValue n;
            if (LookupName(kClipSets[s][1], n) && AnimValid(r.obj, n)) r.clipSet = s;
        }
        if (g_verbose) Log("rep: replica #%u clip set %d", r.id, r.clipSet);
    }
    if (r.clipSet < 0) return;
    const int st = speed < 30.f ? 0 : (speed < 260.f ? 1 : 2);
    if (st != r.clipState) {
        FNameValue n;
        if (!LookupName(kClipSets[r.clipSet][st], n) || !AnimValid(r.obj, n)) return;
        r.clipHandle = PlayClip(r.obj, 0, n, 0.2f, 8);
        r.clipState = st;
    }
    if (r.clipHandle && st > 0) {
        const float base = st == 1 ? 150.f : 380.f;
        SetRate(r.obj, r.clipHandle, std::max(0.5f, std::min(2.f, speed / base)));
    }
}

void DriveReplica(Replica& r, double now) {
    if (r.released) return;
    if (!Alive(r.obj, r.index) || Deleted(r.obj)) {
        // Destroyed here (a local script cleaning up a scripted AI, ...) while the host may still run
        // it: forget it; the next snapshot / roster asks for it again and a new replica is made.
        r.released = true;
        r.gone = true;
        return;
    }
    const float hpLocal = Health(r.obj);
    if (hpLocal <= 0.f) {  // died here (local kill): leave it to the death code
        r.released = true;
        r.frozen = false;
        r.localDeadSince = now;
        Log("rep: replica #%u %s died here; no longer driven", r.id, ObjectName(r.obj).c_str());
        return;
    }
    Sample s;
    if (!Interp(r.hist, now - kInterpDelay, s)) return;
    MoveTo(r.obj, s.pos, s.yaw);
    SetProp(r.obj, "Velocity", s.vel);
    // health (scaling lives on the host): follow it, but don't undo a fresh local hit
    if (r.id != kTestId && r.hostHp > 0.f) {
        if (r.hostMax > 0.f) SetProp(r.obj, "MaxHealth", r.hostMax);
        const float want = (now - r.lastLocalHit < 0.5) ? std::min(hpLocal, r.hostHp) : r.hostHp;
        if (fabsf(want - hpLocal) > 0.01f) SetProp(r.obj, "Health", want);
    }
    // watchdog: something (script) may have woken it
    if (now - r.watchT > 0.5) {
        r.watchT = now;
        if (Prop<uint8_t>(r.obj, "AI_LOD_Level", 0) != 0) SetLod(r.obj, 0);
        if (Prop<uint8_t>(r.obj, "Physics", 0) != 0) SetPhys(r.obj, 0);
    }
    if (!g_apiOk) return;
    ApplyChannel(r, 0);
    ApplyChannel(r, 1);
    const float speed = sqrtf(s.vel.X * s.vel.X + s.vel.Y * s.vel.Y);
    if (g_anim == AnimMode::Loco) {
        if ((r.run != r.lastRun || !r.runSet) && MayWrite(r.obj, "SetShouldRun")) {
            CallFunction(r.obj, r.run ? L"SetShouldRun" : L"SetShouldWalk");
            r.lastRun = r.run;
            r.runSet = true;
        }
        if (now - r.locoT > g_locoInterval) {
            r.locoT = now;
            FVector to = s.pos;
            if (speed > 30.f) {  // where it is heading over the next second
                to.X += s.vel.X;
                to.Y += s.vel.Y;
            }
            if (r.noLoco) {
            } else if (LocoRequest(r.obj, to, s.yaw)) {
                ++g_st.locoReq;
            } else {
                r.noLoco = true;  // turrets, cameras...: no AnimationLocomotion; never retried
                ++g_st.locoFail;
                static std::set<std::string> told;
                if (told.insert(r.cls).second)
                    Log("rep: no locomotion requests for %s (no AnimationLocomotion or unexpected vtable)", r.cls.c_str());
            }
        }
    } else if (g_anim == AnimMode::Clip) {
        ClipLocomotion(r, speed);
    }
    if (r.fxWeapon && now >= r.fxUntil) {
        TriggerFx(r.fxWeapon, L"Fired", r.fxTag, false);
        r.fxWeapon = nullptr;
    }
}

// ---- player plasmid entities made on a client (2026-12-25 plasmid tests) ----
// Insect Swarm (SpawnedInsectSwarm pawns) and Target Dummy (SpawnedDecoyHumanAI) cast by a client player were made on
// that client only, and as ShockAI pawns the client spawner suppression hid them at once: the host never had them
// (its enemies were never swarmed or drawn to the decoy). Now the client reports each one (class, place) and the host
// spawns the same entity, which the host's enemies react to; it comes back to every client as a replica (the caster's
// own hidden one is adopted as the twin). Cyclone Trap launches go through combat.cpp (the launch call is forwarded).
#pragma pack(push, 1)
struct PlasmidSpawnMsg {
    uint8_t ver, kind;  // 1 swarm, 2 decoy
    char cls[48];
    FVector loc;
    int32_t yaw;
    char target[96];
};
#pragma pack(pop)
std::set<void*> g_plasmidFwd;  // client: local entities already reported
int PlasmidKind(void* a, void* localPawn) {
    const std::string c = ClassName(a);
    if (c.find("InsectSwarm") != std::string::npos) return Prop<void*>(a, "SwarmPlayerOwner", nullptr) == localPawn ? 1 : 0;
    if (c.find("DecoyHuman") != std::string::npos) return 2;
    return 0;
}
void ForwardPlasmidEntity(void* a, int kind) {
    if (!g_plasmidFwd.insert(a).second) return;
    PlasmidSpawnMsg m{};
    m.ver = kWire;
    m.kind = static_cast<uint8_t>(kind);
    const std::string c = ClassName(a);
    strncpy_s(m.cls, c.c_str(), _TRUNCATE);
    m.loc = Loc(a);
    m.yaw = Yaw(a);
    void* t = kind == 1 ? Prop<void*>(a, "ForcedAttackTarget", nullptr) : nullptr;
    if (!t && kind == 1) t = Prop<void*>(a, "CurrentAttackTarget", nullptr);
    if (t) strncpy_s(m.target, RepWirePath(t).c_str(), _TRUNCATE);
    SendMsg(kMsgPlasmidSpawn, &m, sizeof(m), kToHost, true);
    Log("rep: our plasmid entity %s (%s) at (%.0f, %.0f, %.0f) -> sent to the host (target %s)", ObjectName(a).c_str(), c.c_str(), m.loc.X,
        m.loc.Y, m.loc.Z, m.target[0] ? m.target : "none");
}
void* PlasmidClass(const std::string& cls, void* anyObj) {
    if (void* c = FindLoadedClass(cls.c_str())) return c;
    for (const char* pkg : {"ShockAIClasses.", "ShockGame.", "FXClass.", "ShockDesignerClasses."}) {
        const std::string path = pkg + cls;
        const std::wstring w(path.begin(), path.end());
        if (void* c = DynamicLoadByPath(anyObj, w.c_str(), "Class")) return c;
    }
    return nullptr;
}
void OnPlasmidSpawn(uint8_t from, const uint8_t* p, size_t n) {
    if (n < sizeof(PlasmidSpawnMsg) || !IsHost()) return;
    PlasmidSpawnMsg m;
    memcpy(&m, p, sizeof(m));
    if (m.ver != kWire || m.kind < 1 || m.kind > 2) return;
    m.cls[sizeof(m.cls) - 1] = 0;
    m.target[sizeof(m.target) - 1] = 0;
    const std::string cls = m.cls;
    if (cls != "SpawnedInsectSwarm" && cls.find("DecoyHuman") == std::string::npos) return;
    LocalPlayer lp = ReadLocalPlayer();
    void* c = PlasmidClass(cls, lp.pawn ? lp.pawn : lp.controller);
    void* e = c ? SpawnActorOfClass(c, m.loc, FRotator{0, m.yaw, 0}) : nullptr;
    std::string extra;
    if (e && m.kind == 1 && lp.pawn) {
        // the swarm needs a player owner; the host's own player stands in for the caster (their enemies are the same)
        struct { void* o; } a{lp.pawn};
        const bool called = FunctionParmsSize(e, L"SetSwarmPlayerOwner") == static_cast<int>(sizeof(a)) &&
                            CallFunction(e, L"SetSwarmPlayerOwner", &a, sizeof(a));
        if (!called) SetProp<void*>(e, "SwarmPlayerOwner", lp.pawn);
        extra = called ? " owner set (SetSwarmPlayerOwner)" : " owner set (property)";
        if (m.target[0]) {
            void* t = FindObjectByPath(m.target);
            if (t && !Deleted(t)) {
                SetProp<void*>(e, "ForcedAttackTarget", t);
                extra += std::string(", forced target ") + ObjectName(t);
            }
        }
    }
    Log("rep: player %u's plasmid entity %s (kind %u) at (%.0f, %.0f, %.0f): class %s -> spawned here %s%s", from, cls.c_str(), m.kind, m.loc.X,
        m.loc.Y, m.loc.Z, c ? "loaded" : "NOT loaded", e ? ObjectName(e).c_str() : "FAILED", extra.c_str());
}

// Host: a player's swarm (any player's: the host's own cast too) that goes for a player's body is turned onto the
// nearest real enemy within 2000 uu (ForcedAttackTarget), checked every 0.5 s.
void PlayerSwarmTick(void* localPawn, double now) {
    static double at = 0;
    if (now - at < 0.5 || !localPawn) return;
    at = now;
    static std::set<void*> told;
    for (void* s : LevelPawns(localPawn)) {
        if (Deleted(s) || Health(s) <= 0.f || ClassName(s) != "SpawnedInsectSwarm" || !Prop<void*>(s, "SwarmPlayerOwner", nullptr)) continue;
        void* t = Prop<void*>(s, "CurrentAttackTarget", nullptr);
        void* f = Prop<void*>(s, "ForcedAttackTarget", nullptr);
        const bool bad = (t && (PuppetOwnerOf(t) >= 0 || IsA(t, "ShockPlayer"))) || (f && (Deleted(f) || Health(f) <= 0.f));
        if (!bad && (t || f)) continue;
        void* best = nullptr;
        float bd = 2000.f;
        for (void* e : LevelPawns(localPawn)) {
            if (!IsEnemy(e) || Deleted(e) || Health(e) <= 0.f || e == s) continue;
            const std::string c = ClassName(e);
            if (c.find("InsectSwarm") != std::string::npos || c.find("Decoy") != std::string::npos || c.find("Gatherer") != std::string::npos ||
                c.find("Turret") != std::string::npos || c.find("Camera") != std::string::npos || c.find("Scout") != std::string::npos)
                continue;
            const float d = Dist(Loc(e), Loc(s));
            if (d < bd) bd = d, best = e;
        }
        if (!best && !bad) continue;
        SetProp<void*>(s, "ForcedAttackTarget", best);
        if (bad || best) SetProp<void*>(s, "CurrentAttackTarget", best);
        static std::map<void*, void*> lastPair;
        const bool fresh = lastPair[s] != t;
        lastPair[s] = t;
        if (told.insert(s).second || (bad && fresh))
            Log("rep: player swarm %s %s -> forced target %s (%.0f uu)", ObjectName(s).c_str(),
                t ? (std::string("was on ") + ObjectName(t)).c_str() : "had no target", best ? ObjectName(best).c_str() : "none", best ? bd : -1.f);
    }
}

void SuppressScan(void* localPawn) {
    for (auto it = g_supp.begin(); it != g_supp.end();) {
        if (!Alive(it->first, it->second.index)) it = g_supp.erase(it);
        else ++it;
    }
    const double now = Now();
    for (void* p : LevelPawns(localPawn)) {
        if (!IsEnemy(p) || g_repByObj.count(p) || g_supp.count(p) || Deleted(p) || Health(p) <= 0.f) continue;
        if (g_preexisting.count(p) && !g_settled) Suppress(p, false, "");
        else {
            const int pk = g_preexisting.count(p) ? 0 : PlasmidKind(p, localPawn);
            if (pk) ForwardPlasmidEntity(p, pk);
            Suppress(p, true, pk ? "our plasmid entity: the host makes it (replica follows)"
                                 : g_preexisting.count(p) ? "the host has no such enemy" : "appeared after activation (client spawner)");
        }
    }
    // Settled: a roster arrived after activation and every enemy in it has a replica (or could not be
    // matched); then the remaining pending enemies are not on the host.
    if (!g_settled && now - g_activeSince > 4.0 && g_rosterAt > g_activeSince) {
        bool all = true;
        for (uint16_t id : g_roster)
            if (!g_reps.count(id) && !g_failed.count(id)) all = false;
        if (all) {
            g_settled = true;
            Log("rep: host roster matched (%u enemies); hiding local enemies the host does not have",
                static_cast<unsigned>(g_roster.size()));
        }
    }
    if (g_settled)
        for (auto& kv : g_supp) HideSuppressed(kv.first, kv.second, "the host has no such enemy");
}

void ClientTick(const LocalPlayer& lp, double now) {
    if (!g_despawnCheck.empty()) CheckDespawns(now);
    const bool was = g_cliActive;
    g_cliActive = g_follow && !IsHost() && IsNetActive() && now - g_lastSnap < kActiveTimeout;
    if (g_cliActive != was) {
        Log("rep: client replication %s", g_cliActive ? "ACTIVE (host runs the enemies)" : "inactive -> local AI");
        if (!g_cliActive) ClientReleaseAll(true, lp.pawn);
        else {
            g_activeSince = now;
            g_settled = false;
            g_preexisting.clear();
            for (void* p : LevelPawns(lp.pawn))
                if (IsEnemy(p) && !Deleted(p) && Health(p) > 0.f) g_preexisting.insert(p);
            Log("rep: %u local enemies existed at activation (frozen until matched)", static_cast<unsigned>(g_preexisting.size()));
        }
    }
    if (g_cliActive) {
        SetRepopulation(true, lp.pawn);
        if (g_suppress && now - g_suppScan > 0.5) {
            g_suppScan = now;
            SuppressScan(lp.pawn);
        }
        // replicas without updates for a long time (out of the host's range): keep them frozen.
    }
    if (g_testOn) {
        auto it = g_reps.find(kTestId);
        if (it != g_reps.end()) {
            const double t = now - g_testT0;
            const float ang = static_cast<float>(t * 0.6);
            Sample s;
            s.t = now;
            s.pos = FVector{g_testCenter.X + cosf(ang) * 300.f, g_testCenter.Y + sinf(ang) * 300.f, g_testCenter.Z};
            s.vel = FVector{-sinf(ang) * 180.f, cosf(ang) * 180.f, 0.f};
            s.yaw = static_cast<int32_t>((ang + 1.5708f) * 10430.38f) & 0xFFFF;
            it->second.hist.push_back(s);
            while (it->second.hist.size() > 40) it->second.hist.pop_front();
            it->second.run = fmod(t, 10.0) > 5.0;
        }
    }
    for (auto& kv : g_reps) DriveReplica(kv.second, now);
    for (auto it = g_reps.begin(); it != g_reps.end();) {
        if (!it->second.gone) {
            ++it;
            continue;
        }
        Log("rep: replica #%u (%s) was removed here; will ask the host again", it->first, it->second.hostPath.c_str());
        ++g_st.regone;
        g_failed.insert(it->first);  // throttles the re-request (5 s)
        g_failedAt[it->first] = now;
        g_repByObj.erase(it->second.obj);
        g_repByPath.erase(it->second.hostPath);
        it = g_reps.erase(it);
    }
}

// ================================ shared hooks ======================================================
bool OnInitiateDamage(void* self, void* /*func*/, void* /*parms*/) {
    void* holder = PropPtr(self, "Holder");
    if (!holder) holder = PropPtr(self, "Owner");
    if (!holder) return false;
    if (IsHost()) {
        if (!g_hostActive) return false;
        auto it = g_hostIds.find(holder);
        if (it == g_hostIds.end()) return false;
        if (g_pendingFires.size() < 64)
            g_pendingFires.push_back({self, ObjIndex(self), it->second, Prop<FVector>(self, "LastTraceFireEnd", FVector{})});
        return false;
    }
    if (g_repByObj.count(holder) || g_supp.count(holder)) {
        ++g_st.initiateBlocked;
        return true;  // replicas / suppressed enemies never deal damage here
    }
    return false;
}

// 2026-12-25 (coordinator: the guest must see the scripted poses): the anim notifies of a clip replayed on a replica
// act as the AI (ShockAI.AnimNotify_Push, AnimNotify_AIEventNotification, Engine.AnimNotify_DispatchScriptingMessage...),
// and the replica has no controller. Every AnimNotify*.Notify event whose Owner is a replica is blocked here, except the
// cosmetic ones (footsteps, sounds, effects, attachment and grenade visibility). With these hooks in, ME_S_* clips can be
// replayed again. Retest 01:09:02: SeeDonkeyKong with the clips on and the notify hooks in, no crash (3 of 3 before).
bool g_notifyHooked = false;
bool OnReplicaNotify(void* self, void* /*func*/, void* parms) {
    if (IsHost() || !parms) return false;
    void* owner = *reinterpret_cast<void**>(parms);
    if (!owner || !(g_repByObj.count(owner) || g_supp.count(owner))) return false;
    const std::string cls = ClassName(self);
    for (const char* keep : {"FootStep", "Sound", "Effect", "Visibility", "Grenade", "Particle", "Camera"})
        if (cls.find(keep) != std::string::npos) return false;
    static std::set<std::string> noted;
    if (noted.insert(cls).second) Log("rep: anim notify %s on replica %s blocked (the host's AI runs it; logged once per class)", cls.c_str(), ObjectName(owner).c_str());
    return true;
}
void TryInstallNotifyHooks() {
    if (g_notifyHooked || !EnsureScriptHook()) return;
    int n = 0;
    for (void* fn : FindObjectsOfClassCached("Function", "Notify", 8192)) {  // a 2 s poll: the snapshot is enough
        const std::string path = ObjectPath(fn);
        if (path.find("AnimNotify") == std::string::npos || path.size() < 7 || path.compare(path.size() - 7, 7, ".Notify") != 0) continue;
        HookScriptFunction(fn, &OnReplicaNotify);
        ++n;
    }
    g_notifyHooked = n > 0;
    Log("rep: %d AnimNotify*.Notify events hooked (replica notifies blocked on clients)", n);
}

void TryInstallInitiate(void* localPawn) {
    if (g_fnInitiate || !EnsureScriptHook()) return;
    for (void* p : LevelPawns(localPawn)) {
        if (!IsEnemy(p)) continue;
        void* w = PropPtr(p, "ActiveHoldable");
        if (!w || !IsA(w, "Weapon")) continue;
        void* fn = FindFunctionObject(w, L"InitiateDamage");
        const std::string path = fn ? ObjectPath(fn) : std::string();
        if (path.size() >= 21 && path.compare(path.size() - 21, 21, "Weapon.InitiateDamage") == 0) {
            g_fnInitiate = fn;
            HookScriptFunction(fn, &OnInitiateDamage);
            Log("rep: Weapon.InitiateDamage %p hooked (host: fire events, client: replica weapons blocked)", fn);
            return;
        }
    }
}

void Frame(float dt) {
    if (TravelFrozen()) return;
    PERF_SCOPE("rep");
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn) return;
    const std::string map = CurrentMapName();
    void* level = reinterpret_cast<void*>(P(U(lp.pawn) + kActLevel));
    if (map != g_map || level != g_level) {
        if (!g_map.empty()) Log("rep: world changed (%s -> %s); forgetting enemy state", g_map.c_str(), map.c_str());
        g_map = map;
        g_level = level;
        g_mapHash = Hash(map);
        HostForgetAll();  // new epoch on the host
        ClientReleaseAll(false, nullptr);  // the old level's actors are gone: don't touch them
        g_reps.clear();
        g_repByObj.clear();
        g_repByPath.clear();
        g_cliEpochKnown = false;
        g_cliActive = false;
        g_lastSnap = -100;
        g_classCache.clear();
        g_touch.clear();
        g_testOn = false;
    }
    if (!g_clsShockAI) {
        static float retry = 0.f;
        if ((retry -= dt) > 0.f) return;
        retry = 2.f;
        g_clsShockAI = FindLoadedClass("ShockAI");
        if (!g_clsShockAI) return;
    }
    static float installIn = 0.f;
    if (!g_fnInitiate && (installIn -= dt) <= 0.f) {
        installIn = 2.f;
        TryInstallInitiate(lp.pawn);
        TryInstallNotifyHooks();
    }
    const double now = Now();
    if (IsHost()) {
        if (g_cliActive) {  // we were a client and now host (menu switch)
            ClientReleaseAll(true, lp.pawn);
            g_cliActive = false;
        }
        FlushHostFires();
        g_sendAccum += dt;
        const float interval = 1.f / std::max(1.f, std::min(30.f, g_rate));
        if (g_sendAccum >= interval) {
            g_sendAccum = std::fmod(g_sendAccum, interval);
            PERF_SCOPE("rep.snap-build");
            HostTick(lp, now);
        }
        if (g_hostActive) HostTurretTick(now);
        if (!IsNetActive()) g_hostActive = false;
        if (g_testOn) ClientTick(lp, now);  // !rep drivetest on the host / without a session
    } else {
        g_hostActive = false;
        PERF_SCOPE("rep.apply");
        ClientTick(lp, now);
    }
    const bool active = EnemyReplicationActive() && g_tellScaling;
    if (active != g_scalingTold) {
        g_scalingTold = active;
        SetEnemyReplicationActive(active);
        Log("rep: scaling told replication %s", active ? "active" : "inactive");
    }
}

bool HostOwns(const void* a) {
    if (!IsHost() || !g_hostIds.count(const_cast<void*>(a))) return false;
    return !(g_testOn && g_repByObj.count(const_cast<void*>(a)));  // !rep drivetest on the host: allowed
}

// ---- !rep check: self-check of the AI the host streams (on a client: of the replicas) ----
// thiscall predicate from a vtable slot (the same slots ai.cpp patches on puppets), SEH-guarded.
int VPred(void* self, uintptr_t slot, void* arg, bool withArg) {
    __try {
        const uintptr_t fn = P(P(U(self)) + slot);
        if (!InImage(fn)) return -1;  // not in the game's code
        return withArg ? reinterpret_cast<int(__thiscall*)(void*, void*)>(fn)(self, arg)
                       : reinterpret_cast<int(__thiscall*)(void*)>(fn)(self);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -2;
    }
}
constexpr uintptr_t kSlotPerceivePlayer = 0x40C, kSlotIsInterestedIn = 0x4A8;  // re/m5_ai_damage.md
std::string WhoIs(void* t, void* localPawn) {
    if (!t) return "None";
    if (t == localPawn) return "LOCAL player";
    const int id = PuppetOwnerOf(t);
    if (id >= 0) return "PUPPET of player " + std::to_string(id);
    return ObjectName(t);
}
void HostCheck(const LocalPlayer& lp) {
    const auto puppets = PuppetBodies();
    Log("rep: check (%s): enabled=%d active=%d sample=%d scaling-told=%d (scaling applies locally %d) "
        "initiateHook=%p host writes refused %u",
        IsHost() ? "host" : "client", g_enabled, EnemyReplicationActive(), g_hostSample, g_scalingTold,
        ScalingAppliesLocally(), g_fnInitiate, g_hostWritesBlocked);
    for (auto& [id, body] : puppets)
        Log("rep:  puppet of player %u %s: perceived as player %d, hidden %d", id, ObjectName(body).c_str(),
            VPred(body, kSlotPerceivePlayer, nullptr, false), (Prop<uint32_t>(body, "bHidden", 0) & 0x40) != 0);
    unsigned touched = 0, shown = 0;
    std::vector<void*> objs;
    if (IsHost()) {
        for (auto& kv : g_host)
            if (!kv.second.dead && Alive(kv.second.obj, kv.second.index)) objs.push_back(kv.second.obj);
    } else {
        for (auto& kv : g_reps)
            if (Alive(kv.second.obj, kv.second.index)) objs.push_back(kv.second.obj);
    }
    for (void* p : objs) {
        void* target = nullptr;
        if (FunctionParmsSize(p, L"GetAttackTarget") == 4) CallFunction(p, L"GetAttackTarget", &target, sizeof(target));
        float d = Dist(Loc(p), lp.location);
        for (auto& pp : puppets) d = std::min(d, Dist(Loc(p), Loc(pp.second)));
        const auto t = g_touch.find(p);
        const Touch tc = t == g_touch.end() ? Touch{} : t->second;
        if (tc.writes || tc.blocked) ++touched;
        std::string interest = "local " + std::to_string(VPred(p, kSlotIsInterestedIn, lp.pawn, true));
        for (auto& pp : puppets)
            interest += " p" + std::to_string(pp.first) + " " + std::to_string(VPred(p, kSlotIsInterestedIn, pp.second, true));
        const uint8_t aiState = Prop<uint8_t>(p, "AIState", 255);
        const std::string ai = aiState == 1 ? "Passive" : aiState == 2 ? "Agg" : std::to_string(aiState);
        Log("rep:  %-36s lod %u (orig %u) ai %s vision %d hearing %d visstate %u phys %u ctrl %d dist %5.0f target=%s "
            "interested(%s) | rep: %u writes%s%s, %u blocked, %u reads",
            ObjectName(p).c_str(), Prop<uint8_t>(p, "AI_LOD_Level", 255), Prop<uint8_t>(p, "AI_LOD_LevelOrig", 255),
            ai.c_str(), (Prop<uint32_t>(p, "bVisionEnabled", 0) & 1) != 0, (Prop<uint32_t>(p, "bHearingEnabled", 0) & 1) != 0,
            Prop<uint8_t>(p, "VisionState", 255), Prop<uint8_t>(p, "Physics", 255),
            Prop<void*>(p, "Controller", nullptr) != nullptr, d, WhoIs(target, lp.pawn).c_str(),
            interest.c_str(), tc.writes, tc.writes ? " last " : "", tc.writes ? tc.last : "", tc.blocked, tc.reads);
        if (++shown >= 40) break;
    }
    if (IsHost())
        Log("rep: check: %u tracked enemies listed; %s", shown,
            touched ? "REP WROTE TO HOST ENEMIES (bug, see 'blocked' above)" : "rep wrote nothing to any host enemy (reads only)");
    else
        Log("rep: check: %u replicas listed (frozen replicas are expected to have lod 0 and writes)", shown);
}

Replica* FindRep(const void* obj) {
    auto it = g_repByObj.find(const_cast<void*>(obj));
    if (it == g_repByObj.end()) return nullptr;
    auto r = g_reps.find(it->second);
    return r == g_reps.end() ? nullptr : &r->second;
}

void* NearestEnemy(void* localPawn, const FVector& at) {
    void* best = nullptr;
    float bd = 4000.f;
    for (void* p : LevelPawns(localPawn)) {
        if (!IsEnemy(p) || Deleted(p) || Health(p) <= 0.f || g_repByObj.count(p)) continue;
        const float d = Dist(Loc(p), at);
        if (d < bd) {
            bd = d;
            best = p;
        }
    }
    return best;
}
}  // namespace

// ================================ public API ========================================================
void StartReplication() {
    RegisterMsgHandler(kMsgAnnounce, &OnAnnounce);
    RegisterMsgHandler(kMsgSnap, &OnSnap);
    RegisterMsgHandler(kMsgDeath, &OnDeath);
    RegisterMsgHandler(kMsgName, &OnName);
    RegisterMsgHandler(kMsgFire, &OnFire);
    RegisterMsgHandler(kMsgRequest, &OnRequest);
    RegisterMsgHandler(kMsgDespawn, &OnDespawn);
    RegisterMsgHandler(kMsgRoster, &OnRoster);
    RegisterMsgHandler(kMsgOff, &OnOff);
    RegisterMsgHandler(kMsgTurret, &OnTurret);
    RegisterMsgHandler(kMsgPlasmidSpawn, &OnPlasmidSpawn);
    for (uint8_t t : {kMsgAnnounce, kMsgSnap, kMsgDeath, kMsgName, kMsgFire, kMsgRequest, kMsgDespawn, kMsgRoster, kMsgTurret})
        MarkMsgTravelFragile(t);
    // coop.ini [Coop] EnemyReplication=0/1: the host's choice (clients follow the host's stream).
    g_enabled = GetPrivateProfileIntW(L"Coop", L"EnemyReplication", 1, ConfigPath().c_str()) != 0;
    Log("rep: [Coop] EnemyReplication=%d (host setting; clients follow the host)", g_enabled ? 1 : 0);
    g_epoch = static_cast<uint16_t>(GetTickCount() & 0xFFFF);
    AddFrameCallback(&Frame);
}

bool EnemyReplicationActive() { return IsHost() ? (g_hostActive && IsNetActive()) : g_cliActive; }

void RepPerfCounts(unsigned& hostTracked, unsigned& replicas) {
    hostTracked = static_cast<unsigned>(g_host.size());
    replicas = static_cast<unsigned>(g_reps.size());
}

bool IsEnemyReplica(const void* actor) {
    if (!actor) return false;
    return g_repByObj.count(const_cast<void*>(actor)) != 0 || g_supp.count(const_cast<void*>(actor)) != 0;
}

bool RepIsSuppressed(const void* actor) { return actor && g_supp.count(const_cast<void*>(actor)) != 0; }

std::string RepWirePath(const void* obj) {
    if (const Replica* r = FindRep(obj))
        if (r->id != kTestId && !r->hostPath.empty()) return r->hostPath;
    return ObjectPath(obj);
}

void* RepFindByHostPath(const std::string& hostPath) {
    auto it = g_repByPath.find(hostPath);
    if (it == g_repByPath.end()) return nullptr;
    auto r = g_reps.find(it->second);
    if (r == g_reps.end() || !Alive(r->second.obj, r->second.index)) return nullptr;
    return r->second.obj;
}

void RepBeforeDamage(void* victim) {
    Replica* r = FindRep(victim);
    if (!r || r->released || !r->frozen) return;
    r->lastLocalHit = Now();
    if (r->inDamage++ == 0) {
        SetLod(victim, r->orig.lod);
        SetPhys(victim, r->orig.physics);
    }
}

void RepAfterDamage(void* victim) {
    Replica* r = FindRep(victim);
    if (!r || r->inDamage <= 0) return;
    if (--r->inDamage > 0) return;
    if (r->released) return;
    if (Health(victim) > 0.f) {
        SetLod(victim, 0);
        SetPhys(victim, 0);
    } else {
        r->released = true;
        r->frozen = false;
        r->localDeadSince = Now();
        Log("rep: replica #%u %s died from a hit here", r->id, ObjectName(victim).c_str());
    }
}

bool RepReleaseForLocalSequence(void* actor, const char* why) {
    Replica* r = FindRep(actor);
    if (!r) return false;
    if (!r->released) {
        r->released = true;
        r->frozen = false;
        ApplyFreeze(actor, false, r->orig);
        Log("rep: replica #%u %s thawed and released for a local sequence (%s)", r->id, ObjectName(actor).c_str(), why);
    }
    return true;
}

// 2026-12-26 (Shift 36, 6-Slums): a guest's choice that never ended (interrupted after 15 s) left the thawed replica
// to local physics: she dropped 130 uu through the floor, out of use reach, and no longer followed the host. The
// replica of a sister still alive is frozen again and put back on the host's latest position.
bool RepRetakeAfterLocalSequence(void* actor, const char* why) {
    Replica* r = FindRep(actor);
    if (!r || !r->released || !Alive(r->obj, r->index) || Health(actor) <= 0.f) return false;
    r->orig = ReadOrig(actor);
    ApplyFreeze(actor, true, r->orig);
    r->frozen = true;
    r->released = false;
    r->localDeadSince = 0;
    if (!r->hist.empty()) MoveTo(actor, r->hist.back().pos, r->hist.back().yaw);
    Log("rep: replica #%u %s frozen again and back on the host's position (%s)", r->id, ObjectName(actor).c_str(), why);
    return true;
}

bool RepCommand(const char* line) {
    if (strncmp(line, "rep", 3) != 0 || (line[3] != 0 && line[3] != ' ')) return false;
    const char* a = line[3] ? line + 4 : "";
    while (*a == ' ') ++a;
    LocalPlayer lp = ReadLocalPlayer();
    auto onoff = [](const char* s) { return !(strncmp(s, "off", 3) == 0 || *s == '0'); };
    if (!*a || strcmp(a, "status") == 0) {
        Log("rep: follow=%d settled=%d roster %u (%u received)", g_follow, g_settled,
            static_cast<unsigned>(g_roster.size()), g_st.rostersRecv);
        Log("rep: enabled=%d role=%s active=%d map=%s epoch=%u anim=%s loco=%.2fs radius=%.0f rate=%.0f suppress=%d "
            "api=%d initiateHook=%p",
            g_enabled, IsHost() ? "host" : "client", EnemyReplicationActive(), g_map.c_str(),
            IsHost() ? g_epoch : g_cliEpoch, g_anim == AnimMode::Loco ? "loco" : g_anim == AnimMode::Clip ? "clip" : "off",
            g_locoInterval, g_radius, g_rate, g_suppress, g_apiOk, g_fnInitiate);
        Log("rep: host: tracked %u, announced %u, snapshots %u (%u entries), deaths %u, fires %u, names %u",
            static_cast<unsigned>(g_host.size()), g_st.announced, g_st.snapsSent, g_st.entriesSent, g_st.deathsSent,
            g_st.firesSent, g_st.namesSent);
        Log("rep: client: replicas %u (path %u, twin %u, spawned %u, failed %u), suppressed %u now / %u total, "
            "snapshots %u, deaths %u, fires %u, clips %u, loco req %u (fail %u), InitiateDamage blocked %u, requests %u, "
            "last snapshot %.1f s ago",
            static_cast<unsigned>(g_reps.size()), g_st.adoptedPath, g_st.adoptedTwin, g_st.spawned, g_st.matchFailed,
            static_cast<unsigned>(g_supp.size()), g_st.suppressed, g_st.snapsRecv, g_st.deathsApplied, g_st.firesPlayed,
            g_st.clipsPlayed, g_st.locoReq, g_st.locoFail, g_st.initiateBlocked, g_st.requests, Now() - g_lastSnap);
    } else if (strcmp(a, "on") == 0 || strcmp(a, "off") == 0) {
        // Host: start/stop streaming (clients follow). Client: same as !rep follow on|off.
        const bool on = strcmp(a, "on") == 0;
        if (IsHost() || !IsNetActive()) {
            const bool was = g_enabled;
            g_enabled = on;
            if (was && !on && IsNetActive()) {
                const uint8_t b[1] = {kWire};
                SendMsg(kMsgOff, b, sizeof(b), kToAll, true);
            }
            Log("rep: host enemy replication %s%s", on ? "ON" : "OFF", on ? "" : " (clients told to use local AI)");
        } else {
            g_follow = on;
            Log("rep: this client %s the host's enemies", on ? "follows" : "ignores (local AI)");
        }
    } else if (strcmp(a, "check") == 0) {
        if (lp.pawn) HostCheck(lp);
    } else if (strncmp(a, "sample", 6) == 0) {
        g_hostSample = onoff(a + 6 + (a[6] == ' '));
        Log("rep: host clip/target sampling %s", g_hostSample ? "on" : "OFF (no engine calls on host enemies)");
    } else if (strncmp(a, "scaling", 7) == 0) {
        g_tellScaling = onoff(a + 7 + (a[7] == ' '));
        Log("rep: scaling %s told about replication%s", g_tellScaling ? "is" : "is NOT",
            g_tellScaling ? "" : " (host: no extra spawns; clients: scaling runs locally)");
    } else if (strncmp(a, "follow", 6) == 0) {
        g_follow = onoff(a + 6 + (a[6] == ' '));
        Log("rep: this client %s the host's enemies", g_follow ? "follows" : "ignores (local AI)");
    } else if (strcmp(a, "scan") == 0) {
        // Why is (or isn't) each pawn of the level replicated?
        int shown = 0;
        for (void* p : LevelPawns(lp.pawn)) {
            if (p == lp.pawn) continue;
            const bool shock = InheritsFrom(p, g_clsShockAI);
            const int puppet = PuppetOwnerOf(p);
            const char* state = !shock ? "not ShockAI" : puppet >= 0 ? "puppet" : Deleted(p) ? "deleted"
                              : Health(p) <= 0.f ? "dead" : "enemy";
            std::string role = "-";
            if (IsHost()) {
                auto it = g_hostIds.find(p);
                if (it != g_hostIds.end()) role = "host #" + std::to_string(it->second);
            } else {
                auto it = g_repByObj.find(p);
                if (it != g_repByObj.end()) role = "replica #" + std::to_string(it->second);
                auto s = g_supp.find(p);
                if (s != g_supp.end()) role = s->second.hidden ? "suppressed" : "pending";
            }
            Log("rep:  %-40s %-34s hp %6.1f lod %u phys %u %-11s %s", ObjectPath(p).c_str(), ClassName(p).c_str(),
                Health(p), Prop<uint8_t>(p, "AI_LOD_Level", 255), Prop<uint8_t>(p, "Physics", 255), state, role.c_str());
            if (++shown >= 80) break;
        }
    } else if (strcmp(a, "list") == 0) {
        if (IsHost()) {
            for (auto& kv : g_host)
                Log("rep:  #%-4u %-40s %-30s hp %6.1f dist %5.0f target %u ch0 %s%s", kv.first, kv.second.path.c_str(),
                    kv.second.cls.c_str(), Health(kv.second.obj), kv.second.dist, kv.second.target,
                    kv.second.ch[0].nameId < g_names.size() ? g_names[kv.second.ch[0].nameId].c_str() : "-",
                    kv.second.dead ? " DEAD" : "");
        }
        const double now = Now();
        for (auto& kv : g_reps) {
            const Replica& r = kv.second;
            const bool ok = Alive(r.obj, r.index);
            Log("rep:  replica #%-4u host %-36s local %-30s (%s) hp %6.1f host hp %6.1f/%5.1f %s%s last %.1fs ago target %u",
                kv.first, r.hostPath.c_str(), ok ? ObjectName(r.obj).c_str() : "(gone)", r.how.c_str(),
                ok ? Health(r.obj) : -1.f, r.hostHp, r.hostMax, r.released ? "RELEASED " : "", r.run ? "run" : "walk",
                now - r.lastRecv, r.target);
        }
        for (auto& kv : g_supp) Log("rep:  suppressed %s (%s)", ObjectPath(kv.first).c_str(), ClassName(kv.first).c_str());
    } else if (strncmp(a, "radius", 6) == 0) {
        const float v = static_cast<float>(atof(a + 6));
        if (v > 500.f) g_radius = v;
        Log("rep: relevance radius %.0f uu", g_radius);
    } else if (strncmp(a, "rate", 4) == 0) {
        const float v = static_cast<float>(atof(a + 4));
        if (v >= 1.f && v <= 30.f) g_rate = v;
        Log("rep: snapshot rate %.0f Hz", g_rate);
    } else if (strncmp(a, "scriptedclips", 13) == 0) {
        g_scriptedClips = strstr(a, "on") != nullptr;
        Log("rep: scripted ME_S_* clips on replicas: %s (notifies on replicas blocked: %d)", g_scriptedClips ? "replayed" : "skipped", g_notifyHooked);
    } else if (strncmp(a, "anim", 4) == 0) {
        const char* m = a + 4;
        while (*m == ' ') ++m;
        g_anim = strcmp(m, "clip") == 0 ? AnimMode::Clip : strcmp(m, "off") == 0 ? AnimMode::Off : AnimMode::Loco;
        for (auto& kv : g_reps) {
            kv.second.clipState = -1;
            kv.second.runSet = false;
        }
        Log("rep: replica locomotion animation: %s", g_anim == AnimMode::Loco ? "loco (movement requests)" : g_anim == AnimMode::Clip ? "clip (splicer loops)" : "off");
    } else if (strncmp(a, "loco", 4) == 0) {
        const float v = static_cast<float>(atof(a + 4));
        if (v >= 0.05f && v <= 5.f) g_locoInterval = v;
        Log("rep: locomotion request interval %.2f s", g_locoInterval);
    } else if (strncmp(a, "suppress", 8) == 0) {
        g_suppress = onoff(a + 8 + (a[8] == ' '));
        if (!g_suppress) {
            for (auto& kv : g_supp) Unsuppress(kv.first, kv.second, true);
            g_supp.clear();
        }
        Log("rep: suppression of local enemies %s", g_suppress ? "on" : "off");
    } else if (strncmp(a, "log", 3) == 0) {
        g_verbose = onoff(a + 3 + (a[3] == ' '));
        Log("rep: verbose %s", g_verbose ? "on" : "off");
    } else if (strcmp(a, "release") == 0) {
        ClientReleaseAll(true, lp.pawn);
        Log("rep: released everything locally (comes back with the next announces)");
    } else if (strcmp(a, "drivetest") == 0) {
        // Single-copy test of the client side: the nearest enemy becomes a replica that walks a
        // 300 uu circle (run for 5 s, walk for 5 s); run again to stop.
        auto it = g_reps.find(kTestId);
        if (it != g_reps.end()) {
            g_testOn = false;
            ForgetReplica(it, true);
            Log("rep: drivetest off");
            return true;
        }
        void* e = lp.pawn ? NearestEnemy(lp.pawn, lp.location) : nullptr;
        if (!e) {
            Log("rep: drivetest: no living enemy within 4000 uu (try !ai spawn)");
            return true;
        }
        Replica r;
        r.id = kTestId;
        r.obj = e;
        r.index = ObjIndex(e);
        r.hostPath = ObjectPath(e);
        r.cls = ClassName(e);
        r.how = "drivetest";
        r.orig = ReadOrig(e);
        ApplyFreeze(e, true, r.orig);
        r.frozen = true;
        if (!g_apiChecked) CheckApi(e);
        g_reps[kTestId] = r;
        g_repByObj[e] = kTestId;
        g_testCenter = Loc(e);
        g_testT0 = Now();
        g_testOn = true;
        Log("rep: drivetest on %s (%s): frozen, walking a circle; anim mode %s", ObjectPath(e).c_str(), r.cls.c_str(),
            g_anim == AnimMode::Loco ? "loco" : g_anim == AnimMode::Clip ? "clip" : "off");
    } else {
        Log("rep: commands: !rep [status] | on|off | follow on|off | scan | list | radius N | rate N | anim loco|clip|off | loco SECONDS | "
            "suppress on|off | log on|off | release | drivetest | check | sample on|off | scaling on|off");
    }
    return true;
}
}  // namespace coop
