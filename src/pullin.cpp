// Pull-in on lock (see pullin.h).
//
// Host only. A door function that closes or locks a door (ShockDoor.Lock, LockWithoutEffectEvents,
// ForceClose) ran here (doors.cpp sees it through the script hook; replays are not reported). 1.5 s
// (8 s since shift 18) later, when the script has finished closing everything, for that door if it is still closed:
//   - the "inside" player is the one nearest the door (within 1500 uu);
//   - every other player in the same map whose straight line to that player passes through the door
//     (the door within its radius + 120 uu of the segment, between the two) is on the other side;
//   - each of those is sent message 178 {map, spot}: a collision-checked spot next to the inside player.
// A door pulls in at most once per 30 s.
#include "pullin.h"

#include <windows.h>
#include <algorithm>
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
#include "perf.h"
#include "net.h"
#include "autopilot.h"

namespace coop {
namespace {
constexpr uint8_t kMsgPullIn = 178;
constexpr uintptr_t kActLocation = 0x1D8;

#pragma pack(push, 1)
struct PullInMsg {
    uint8_t ver;
    char map[48];
    char door[48];
    float x, y, z;
    int32_t yaw;
    uint8_t inside;  // player id of the player inside
};
#pragma pack(pop)

bool g_on = true;
float g_now = 0.f;
struct Pending {
    void* door;
    std::string name, op;
    float at;
    bool reopened = false;  // seen open or unlocked while pending (a cycling airlock): no pull-in
};
std::vector<Pending> g_pending;
std::map<void*, float> g_lastPull;
// Shift 18 (7-Science guardian airlocks ScienceDoors41/42 and ScienceDoors20: lock, then unlock + open 3-13 s later;
// pull-ins moved guests 1200-2700 uu through them): doors seen cycling on this map.
std::map<void*, float> g_lockedAt;
std::set<void*> g_cycled;
std::string g_cycledMap;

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
    Rd(reinterpret_cast<uintptr_t>(a) + kActLocation, v);
    return v;
}
float FProp(const void* o, const char* n, float def) {
    const int off = o ? FindPropertyOffset(o, n) : -1;
    float v = def;
    return off >= 0 && Rd(reinterpret_cast<uintptr_t>(o) + off, v) ? v : def;
}
float Dist(const FVector& a, const FVector& b) {
    const float x = a.X - b.X, y = a.Y - b.Y, z = a.Z - b.Z;
    return sqrtf(x * x + y * y + z * z);
}
bool DoorLockedNow(void* d) {
    int32_t locked = 0;
    return FunctionParmsSize(d, L"IsLocked") == 4 && CallFunction(d, L"IsLocked", &locked, sizeof(locked)) && (locked & 1);
}
bool DoorClosed(void* d) {
    if (FunctionParmsSize(d, L"IsOpen") != 4) return true;
    int32_t r = 0;
    if (!CallFunction(d, L"IsOpen", &r, sizeof(r))) return true;
    return (r & 1) == 0;
}

// Does the door lie on the way from a to b (between them, within its radius + 120 uu)?
bool DoorBetween(const FVector& a, const FVector& b, const FVector& g, float rad, float& tOut) {
    const float abx = b.X - a.X, aby = b.Y - a.Y;
    const float len2 = abx * abx + aby * aby;
    if (len2 < 1.f) return false;
    const float t = ((g.X - a.X) * abx + (g.Y - a.Y) * aby) / len2;
    tOut = t;
    if (t <= 0.02f || t >= 0.98f) return false;
    const FVector c{a.X + abx * t, a.Y + aby * t, a.Z + (b.Z - a.Z) * t};
    const float dx = c.X - g.X, dy = c.Y - g.Y;
    return sqrtf(dx * dx + dy * dy) < rad + 120.f && fabsf(c.Z - g.Z) < 300.f;
}

// A free spot next to `at` for `pawn` (collision-checked moves; the pawn is moved there).
bool MoveNextTo(void* pawn, const FVector& at, FVector& landed) {
    static const float off[][2] = {{110, 0}, {-110, 0}, {0, 110}, {0, -110}, {80, 80}, {-80, 80}, {80, -80}, {-80, -80}, {0, 0}};
    for (auto& o : off) {
        const FVector to{at.X + o[0], at.Y + o[1], at.Z + 10.f};
        if (MoveActorTo(pawn, to, false)) {
            landed = Loc(pawn);
            return true;
        }
    }
    return false;
}

void OnPullIn(uint8_t from, const uint8_t* payload, size_t len) {
    if (len < sizeof(PullInMsg) || from != 0) return;
    PullInMsg m;
    memcpy(&m, payload, sizeof(m));
    m.map[sizeof(m.map) - 1] = 0;
    m.door[sizeof(m.door) - 1] = 0;
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn || CurrentMapName() != m.map) {
        Log("coop pull-in: request for %s ignored (not in that map)", m.map);
        return;
    }
    // Shift 18 (coordinator): re-check the door here, right before the move. Opened or unlocked again since the host
    // decided (an airlock cycling): no move.
    for (void* o : FindObjectsOfClass("ShockDoor", m.door, 50))
        if (!_stricmp(ObjectName(o).c_str(), m.door) && (!DoorClosed(o) || !DoorLockedNow(o))) {
            Log("coop pull-in: %s is open or unlocked here now: no move", m.door);
            return;
        }
    const FVector before = p.location;
    FVector landed{};
    const bool ok = MoveNextTo(p.pawn, FVector{m.x, m.y, m.z}, landed);
    if (ok) SetViewRotation(FRotator{0, m.yaw, 0});
    Log("coop pull-in: %s locked between us and player %u: moved from (%.0f, %.0f, %.0f) to (%.0f, %.0f, %.0f) -> %d", m.door, m.inside,
        before.X, before.Y, before.Z, landed.X, landed.Y, landed.Z, ok);
}

void Evaluate(const Pending& pd) {
    void* door = pd.door;
    if (CurrentMapName().empty() || !DoorClosed(door)) {
        Log("coop pull-in: %s (%s) is open again: nothing to do", pd.name.c_str(), pd.op.c_str());
        return;
    }
    if (g_cycled.count(door) && g_cycledMap == CurrentMapName()) {
        Log("coop pull-in: %s (%s) is a cycling airlock (locked then reopened before): no pull-in", pd.name.c_str(), pd.op.c_str());
        return;
    }
    if (pd.reopened) {
        Log("coop pull-in: %s (%s) was open or unlocked again while waiting (airlock?): no pull-in", pd.name.c_str(), pd.op.c_str());
        return;
    }
    if (g_now - g_lastPull[door] < 30.f) return;
    // Shift 14 (6-Resi 21:44:58, user: "the door closed and pulled me back to the bots"): CloseGateScript locked
    // GathererDoorDouble1 behind the leader; the nearest player (a bot) counted as "inside" and the human leader was
    // moved back to it. In leader mode the leader leads: no pull-in at all.
    if (!AutopilotLeaderName().empty()) {
        Log("coop pull-in: %s %s: leader mode (%s leads): no pull-in", pd.name.c_str(), pd.op.c_str(), AutopilotLeaderName().c_str());
        return;
    }
    // Only a door a script has locked (an elevator closing its doors is not a lock-in: 13:53:19 the host
    // was pulled into the elevator the guest was riding).
    if (IsA(door, "ElevatorDoor")) return;
    {
        int32_t locked = 0;
        if (FunctionParmsSize(door, L"IsLocked") != 4 || !CallFunction(door, L"IsLocked", &locked, sizeof(locked)) || !(locked & 1)) {
            Log("coop pull-in: %s %s but not locked: no pull-in", pd.name.c_str(), pd.op.c_str());
            return;
        }
    }
    struct P {
        uint8_t id;
        FVector loc;
        int32_t yaw;
    };
    std::vector<P> ps;
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn) return;
    const std::string map = CurrentMapName();
    ps.push_back({LocalPlayerId(), lp.location, lp.rotation.Yaw});
    for (const PlayerState& r : RemotePlayers())
        if (r.map == map && !(r.flags & kPlayerDead)) ps.push_back({r.id, r.location, r.rotation.Yaw});
    if (ps.size() < 2) return;
    const FVector g = Loc(door);
    const float rad = std::min(400.f, std::max(64.f, FProp(door, "CollisionRadius", 96.f)));
    const P* inside = nullptr;
    for (const P& x : ps)
        if (!inside || Dist(x.loc, g) < Dist(inside->loc, g)) inside = &x;
    if (!inside || Dist(inside->loc, g) > 1500.f) {
        Log("coop pull-in: %s %s, but no player is within 1500 uu of it: nothing to do", pd.name.c_str(), pd.op.c_str());
        return;
    }
    int pulled = 0;
    for (const P& x : ps) {
        if (&x == inside) continue;
        float t = 0.f;
        if (!DoorBetween(inside->loc, x.loc, g, rad, t)) {
            Log("coop pull-in: %s %s: player %u is not behind it (%.0f uu from it, t=%.2f): stays", pd.name.c_str(), pd.op.c_str(), x.id,
                Dist(x.loc, g), t);
            continue;
        }
        ++pulled;
        Log("coop pull-in: %s %s with player %u inside (%.0f uu from it) and player %u outside (%.0f uu): pulling player %u in",
            pd.name.c_str(), pd.op.c_str(), inside->id, Dist(inside->loc, g), x.id, Dist(x.loc, g), x.id);
        if (x.id == LocalPlayerId()) {  // the host itself is outside
            FVector landed{};
            const bool ok = MoveNextTo(lp.pawn, inside->loc, landed);
            Log("coop pull-in: host moved to (%.0f, %.0f, %.0f) next to player %u -> %d", landed.X, landed.Y, landed.Z, inside->id, ok);
        } else {
            PullInMsg m{};
            m.ver = 1;
            strncpy_s(m.map, map.c_str(), _TRUNCATE);
            strncpy_s(m.door, pd.name.c_str(), _TRUNCATE);
            m.x = inside->loc.X;
            m.y = inside->loc.Y;
            m.z = inside->loc.Z;
            m.yaw = inside->yaw;
            m.inside = inside->id;
            SendMsg(kMsgPullIn, &m, sizeof(m), x.id);
        }
    }
    if (pulled) g_lastPull[door] = g_now;
}

void EvaluateGuarded(const Pending& pd) {
    __try {
        Evaluate(pd);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("coop pull-in: exception while checking a door");
    }
}

void Frame(float dt) {
    if (TravelFrozen()) return;
    PERF_SCOPE("pullin");
    g_now += dt;
    if (g_pending.empty()) return;
    std::vector<Pending> due;
    for (auto it = g_pending.begin(); it != g_pending.end();) {
        // Sampled from 1.5 s after the op (the script has finished closing by then) until the 8 s check.
        if (!it->reopened && it->at - g_now < 6.5f && (!DoorClosed(it->door) || !DoorLockedNow(it->door))) it->reopened = true;
        if (g_now >= it->at) {
            due.push_back(*it);
            it = g_pending.erase(it);
        } else {
            ++it;
        }
    }
    for (auto& pd : due) EvaluateGuarded(pd);
}
}  // namespace

void StartPullIn() {
    g_on = GetPrivateProfileIntW(L"Coop", L"PullInOnLock", 1, ConfigPath().c_str()) != 0;
    RegisterMsgHandler(kMsgPullIn, &OnPullIn);
    AddFrameCallback(&Frame);
    Log("coop pull-in: PullInOnLock=%d (message 178)", g_on);
}

void PullInDoorOp(void* door, bool locked) {
    if (!door) return;
    const std::string map = CurrentMapName();
    static uintptr_t s_lvlSwap13 = 0;  // same-map reloads too (see LevelSwapped)
    if (LevelSwapped(s_lvlSwap13) | (map != g_cycledMap)) {
        g_cycledMap = map;
        g_cycled.clear();
        g_lockedAt.clear();
    }
    if (locked) {
        g_lockedAt[door] = g_now;
        return;
    }
    auto it = g_lockedAt.find(door);
    if (it != g_lockedAt.end() && g_now - it->second < 20.f && !g_cycled.count(door)) {
        g_cycled.insert(door);
        Log("coop pull-in: %s reopened %.1f s after its lock: a cycling airlock, never a pull-in on %s", ObjectName(door).c_str(),
            g_now - it->second, map.c_str());
    }
}

void PullInDoorClosed(void* door, const char* op) {
    if (!g_on || !IsHost() || !IsNetActive() || !door) return;
    for (auto& p : g_pending)
        if (p.door == door) return;
    // Shift 18 (7-Science 01:17:42, GuardianAirlockE2Script): an airlock locks both doors for ~3 s, then unlocks and
    // opens them; checked at 1.5 s, Guest2 was pulled 1150 uu through the locked ScienceDoors41. Check at 8 s: a seal
    // stays locked, a cycling airlock is open again by then.
    g_pending.push_back({door, ObjectName(door), op, g_now + 8.f});
}

bool PullInCommand(const char* line) {
    if (strncmp(line, "pullin", 6) != 0) return false;
    const char* a = line + 6;
    while (*a == ' ') ++a;
    if (!strcmp(a, "on") || !strcmp(a, "off")) {
        g_on = a[1] == 'n';
        Log("coop pull-in: %s", g_on ? "on" : "off");
    } else if (!strncmp(a, "test ", 5)) {
        void* d = nullptr;
        for (void* o : FindObjectsOfClass("ShockDoor", a + 5, 50))
            if (!_stricmp(ObjectName(o).c_str(), a + 5)) d = o;
        Log("coop pull-in: test with %s -> %s", a + 5, d ? "checking now" : "no such door");
        if (d) EvaluateGuarded(Pending{d, ObjectName(d), "test", g_now});
    } else {
        Log("coop pull-in: %s, %u pending", g_on ? "on" : "off", static_cast<unsigned>(g_pending.size()));
    }
    return true;
}
}  // namespace coop
