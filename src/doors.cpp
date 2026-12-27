// Shared doors (re/m4_world_objects.md section 2.1). Two mechanisms:
//  1. Proximity: BioShock doors open on Touch and stay open while a live pawn is in their
//     PawnsInsideDoor list. A remote player's body (puppet) is moved with FarMoveActor and never
//     produces a real Touch, so each frame we test every puppet against every door's collision
//     cylinder and call ShockDoor.Touch(puppet) on entry and ShockDoor.PawnInDoorWasDestroyed(puppet)
//     (which just removes it from the list) on exit. The door's own script then does the rest:
//     locked doors stay locked (Touch only plays an effect for real players), unpowered or broken
//     doors behave as usual, and the door closes once nobody is inside.
//  2. Events: script calls that change a door (unlock, Lock, SetBrokenState, Open, OpenAndHold,
//     ForceClose, GivePermissionToClose) are seen through the shared ProcessRemoteFunction hook and
//     sent as {op, arg, door path}; the other copies replay them under ScopedNoScriptHooks (so they
//     are not sent back), skipping replays that would not change anything (unlock of an unlocked
//     door, Open of a locked door, ...). This covers keypads, buttons, hacking and level scripts.
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <map>
#include <set>

#include "engine.h"
#include "log.h"
#include "net.h"
#include "puppets.h"
#include "scripthook.h"
#include "pullin.h"
#include "worldsync.h"

namespace coop {
namespace {
enum DoorOp : uint8_t {
    kOpUnlock = 1,
    kOpLock,
    kOpLockQuiet,
    kOpSetBroken,
    kOpOpen,
    kOpOpenAndHold,
    kOpForceClose,
    kOpPermitClose,
    kOpCount
};
const wchar_t* const kOpFunc[kOpCount] = {nullptr,          L"unlock",     L"Lock",       L"LockWithoutEffectEvents",
                                          L"SetBrokenState", L"Open",       L"OpenAndHold", L"ForceClose",
                                          L"GivePermissionToClose"};
const char* const kOpName[kOpCount] = {"?", "unlock", "lock", "lock(quiet)", "set-broken", "open", "open-and-hold",
                                       "force-close", "permit-close"};

struct Door {
    void* actor;
    std::string path;
};
std::vector<Door> g_doors;
std::string g_doorMap;
float g_rescanIn = 0.f;
float g_tickIn = 0.f;
bool g_proximityOn = true;

void* g_opFunc[kOpCount] = {};  // hooked UFunction* per op (global ShockDoor versions)

// (door, puppet) pairs we put into a door's PawnsInsideDoor, with a retry cooldown for Touch.
struct Inside {
    float touchCooldown = 0.f;
};
std::map<std::pair<void*, void*>, Inside> g_inside;

void* LocalLevel() {
    LocalPlayer p = ReadLocalPlayer();
    return p.pawn ? ReadPtr(p.pawn, 0xFC) : nullptr;  // Actor.XLevel
}

bool ActorDeleted(void* a) {
    const int off = FindPropertyOffset(a, "bDeleteMe");  // Actor, bit 0x200 (as in puppets.cpp)
    uint32_t v = 0;
    if (off < 0 || !SafeReadU32(reinterpret_cast<uint8_t*>(a) + off, v)) return true;
    return (v & 0x200) != 0;
}

float ReadFloatProp(void* a, const char* name, float def) {
    const int off = FindPropertyOffset(a, name);
    uint32_t v = 0;
    if (off < 0 || !SafeReadU32(reinterpret_cast<uint8_t*>(a) + off, v)) return def;
    float f;
    memcpy(&f, &v, 4);
    return f;
}

bool CallBool(void* obj, const wchar_t* fn, bool& out) {
    if (FunctionParmsSize(obj, fn) != 4) return false;
    int32_t ret = 0;
    if (!CallFunction(obj, fn, &ret, sizeof(ret))) return false;
    out = ret != 0;
    return true;
}

bool CallWithObject(void* obj, const wchar_t* fn, void* arg) {
    if (FunctionParmsSize(obj, fn) != 4) {
        Log("doors: %ls has an unexpected parameter layout (%d); not calling", fn, FunctionParmsSize(obj, fn));
        return false;
    }
    void* parms[1] = {arg};
    return CallFunction(obj, fn, parms, sizeof(parms));
}

// PawnsInsideDoor (array<ShockPawn>) contains pawn?
bool DoorHasPawn(void* door, void* pawn, int* countOut = nullptr) {
    const int off = FindPropertyOffset(door, "PawnsInsideDoor");
    if (off < 0) return false;
    void* data = ReadPtr(door, off);
    uint32_t num = 0;
    if (!SafeReadU32(reinterpret_cast<uint8_t*>(door) + off + 4, num) || num > 256) return false;
    if (countOut) *countOut = static_cast<int>(num);
    for (uint32_t i = 0; i < num; ++i)
        if (ReadPtr(data, i * 4) == pawn) return true;
    return false;
}

std::string ParentName(const std::string& path) {
    const size_t last = path.find_last_of('.');
    if (last == std::string::npos) return {};
    const size_t prev = path.find_last_of('.', last - 1);
    return path.substr(prev == std::string::npos ? 0 : prev + 1, last - (prev == std::string::npos ? 0 : prev + 1));
}

bool OnDoorFunction(void* self, void* func, void* parms);

void InstallDoorHooks() {
    if (!EnsureScriptHook()) return;
    for (int op = 1; op < kOpCount; ++op) {
        if (g_opFunc[op]) continue;
        // Use the class-level function, not a state override (FindFunction looks in the current
        // state first): accept it only when its Outer is the ShockDoor class.
        for (auto& d : g_doors) {
            void* f = FindFunctionObject(d.actor, kOpFunc[op]);
            if (f && ParentName(ObjectPath(f)) == "ShockDoor") {
                g_opFunc[op] = f;
                HookScriptFunction(f, &OnDoorFunction);
                Log("doors: watching %s (%s)", ObjectPath(f).c_str(), kOpName[op]);
                break;
            }
        }
    }
}

void RescanDoors() {
    g_doors.clear();
    void* level = LocalLevel();
    if (!level) return;
    for (void* a : ScanObjectsOfClass("ShockDoor", 2000)) {
        if (ReadPtr(a, 0xFC) != level || ActorDeleted(a)) continue;
        g_doors.push_back({a, ObjectPath(a)});
    }
    InstallDoorHooks();
}

int OpOf(void* func) {
    for (int op = 1; op < kOpCount; ++op)
        if (g_opFunc[op] == func) return op;
    return 0;
}

// A door function ran on this copy (not a replay: replays run with hooks suppressed).
bool OnDoorFunction(void* self, void* func, void* parms) {
    const int op = OpOf(func);
    if (!op || !IsNetActive()) return false;
    uint32_t arg = 0;
    if (op == kOpSetBroken && parms) SafeReadU32(parms, arg);
    const std::string path = ObjectPath(self);
    ByteWriter w;
    w.u8(static_cast<uint8_t>(op));
    w.u8(arg ? 1 : 0);
    w.str(path);
    SendMsg(kMsgDoorEvent, w.b.data(), w.b.size(), kToAll);
    Log("doors: %s %s%s -> others", kOpName[op], path.c_str(), op == kOpSetBroken ? (arg ? " (broken)" : " (fixed)") : "");
    if (op == kOpLock || op == kOpLockQuiet || op == kOpForceClose) PullInDoorClosed(self, kOpName[op]);  // pull-in on lock
    if (op == kOpLock || op == kOpLockQuiet || op == kOpForceClose) PullInDoorOp(self, true);
    else if (op == kOpUnlock || op == kOpOpen || op == kOpOpenAndHold) PullInDoorOp(self, false);
    return false;
}

void ApplyDoorOp(int op, bool arg, void* door, const std::string& path, uint8_t from) {
    // Shift 18: airlock cycle memory for pull-in (a replayed lock + unlock counts too).
    if (op == kOpLock || op == kOpLockQuiet || op == kOpForceClose) PullInDoorOp(door, true);
    else if (op == kOpUnlock || op == kOpOpen || op == kOpOpenAndHold) PullInDoorOp(door, false);
    ScopedNoScriptHooks quiet;
    bool locked = false;
    const bool haveLocked = CallBool(door, L"IsLocked", locked);
    bool ok = false;
    const char* skip = nullptr;
    switch (op) {
        case kOpUnlock:
            if (haveLocked && !locked) skip = "already unlocked";
            else ok = CallFunction(door, L"unlock");
            break;
        case kOpLock:
        case kOpLockQuiet:
            if (haveLocked && locked) skip = "already locked";
            else ok = CallFunction(door, kOpFunc[op]);
            break;
        case kOpSetBroken: {
            int32_t b = arg ? 1 : 0;
            if (FunctionParmsSize(door, L"SetBrokenState") == 4) ok = CallFunction(door, L"SetBrokenState", &b, sizeof(b));
            break;
        }
        case kOpOpen:
            if (haveLocked && locked) skip = "locked here";
            else ok = CallFunction(door, L"Open");
            break;
        case kOpOpenAndHold:
            if (haveLocked && locked) skip = "locked here";
            else ok = CallFunction(door, L"OpenAndHold");
            break;
        case kOpForceClose:
        case kOpPermitClose:
            ok = CallFunction(door, kOpFunc[op]);
            break;
        default:
            skip = "unknown op";
    }
    if (skip) Log("doors: player %u %s %s -> skipped (%s)", from, kOpName[op], path.c_str(), skip);
    else Log("doors: player %u %s %s -> replayed (%d)", from, kOpName[op], path.c_str(), ok);
}

void OnDoorEvent(uint8_t from, const uint8_t* p, size_t n) {
    ByteReader r(p, n);
    const int op = r.u8();
    const bool arg = r.u8() != 0;
    const std::string path = r.str();
    if (!r.ok || op <= 0 || op >= kOpCount) return;
    if (!ReadLocalPlayer().pawn) return;
    void* door = ResolvePath(path);
    if (!door || !IsA(door, "ShockDoor")) {
        Log("doors: player %u %s %s, but that door is not in this world", from, kOpName[op], path.c_str());
        return;
    }
    ApplyDoorOp(op, arg, door, path, from);
}

// Puppet vs door collision cylinders.
void UpdateProximity(float dt) {
    std::vector<void*> puppets = g_proximityOn ? PuppetActors() : std::vector<void*>{};
    std::set<void*> live(puppets.begin(), puppets.end());
    for (auto& kv : g_inside) kv.second.touchCooldown -= dt;

    // Puppets that went away: take them out of the doors we put them in.
    for (auto it = g_inside.begin(); it != g_inside.end();) {
        void* door = it->first.first;
        void* pup = it->first.second;
        if (!live.count(pup)) {
            if (!ActorDeleted(door) && DoorHasPawn(door, pup)) {
                ScopedNoScriptHooks quiet;
                CallWithObject(door, L"PawnInDoorWasDestroyed", pup);
            }
            it = g_inside.erase(it);
        } else {
            ++it;
        }
    }
    if (puppets.empty()) return;

    for (void* pup : puppets) {
        float pl[3];
        if (!ReadActorLocation(pup, pl)) continue;
        const float pr = ReadFloatProp(pup, "CollisionRadius", 34.f);
        const float ph = ReadFloatProp(pup, "CollisionHeight", 72.f);
        for (auto& d : g_doors) {
            float dl[3];
            if (!ReadActorLocation(d.actor, dl)) continue;
            const float dr = ReadFloatProp(d.actor, "CollisionRadius", 0.f);
            const float dh = ReadFloatProp(d.actor, "CollisionHeight", 0.f);
            if (dr <= 0.f || dh <= 0.f) continue;
            const float dx = pl[0] - dl[0], dy = pl[1] - dl[1], dz = fabsf(pl[2] - dl[2]);
            const float d2 = sqrtf(dx * dx + dy * dy);
            const auto key = std::make_pair(d.actor, pup);
            auto it = g_inside.find(key);
            const bool tracked = it != g_inside.end();
            const float margin = tracked ? 16.f : 0.f;  // hysteresis so the edge does not flicker
            const bool inside = d2 <= dr + pr + margin && dz <= dh + ph + margin;
            if (inside) {
                Inside& in = g_inside[key];
                if (in.touchCooldown <= 0.f && !DoorHasPawn(d.actor, pup)) {
                    in.touchCooldown = 0.5f;
                    ScopedNoScriptHooks quiet;
                    bool ok = CallWithObject(d.actor, L"Touch", pup);
                    if (!tracked) Log("doors: remote body entered %s -> Touch (%d)", d.path.c_str(), ok);
                }
            } else if (tracked) {
                if (DoorHasPawn(d.actor, pup)) {
                    ScopedNoScriptHooks quiet;
                    CallWithObject(d.actor, L"PawnInDoorWasDestroyed", pup);
                }
                Log("doors: remote body left %s", d.path.c_str());
                g_inside.erase(it);
            }
        }
    }
}

void* FindDoorArg(const char* s) {
    for (auto& d : g_doors)
        if (d.path == s) return d.actor;
    void* o = ResolvePath(s);
    return o && IsA(o, "ShockDoor") ? o : nullptr;
}
}  // namespace

void StartDoors() { RegisterMsgHandler(kMsgDoorEvent, &OnDoorEvent); }

std::vector<void*> LevelDoors() {
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn) return {};
    if (CurrentMapName() != g_doorMap || g_doors.empty()) {
        g_doorMap = CurrentMapName();
        g_inside.clear();
        RescanDoors();
    }
    std::vector<void*> out;
    for (auto& d : g_doors)
        if (!ActorDeleted(d.actor)) out.push_back(d.actor);
    return out;
}

void UpdateDoors(float dt) {
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn) return;
    const std::string map = CurrentMapName();
    static uintptr_t s_lvlSwap1 = 0;  // same-map reloads too (see LevelSwapped)
    if (LevelSwapped(s_lvlSwap1) | (map != g_doorMap)) {
        g_doorMap = map;
        g_doors.clear();
        g_inside.clear();  // the old level's actors are gone
        g_rescanIn = 0.f;
    }
    g_rescanIn -= dt;
    if (g_rescanIn <= 0.f) {
        // Doors rarely appear at runtime; a slow rescan is enough (also retries missing hooks).
        g_rescanIn = g_doors.empty() ? 5.f : 30.f;
        RescanDoors();
    }
    g_tickIn -= dt;
    if (g_tickIn > 0.f) return;
    const float step = 0.1f - g_tickIn;
    g_tickIn = 0.1f;
    UpdateProximity(step);
}

bool HandleDoorCommand(const char* line) {
    if (strcmp(line, "doors") == 0) {
        LocalPlayer p = ReadLocalPlayer();
        std::vector<std::pair<float, Door*>> nearDoors;
        for (auto& d : g_doors) {
            float l[3];
            if (!ReadActorLocation(d.actor, l)) continue;
            const float dx = l[0] - p.location.X, dy = l[1] - p.location.Y, dz = l[2] - p.location.Z;
            nearDoors.push_back({sqrtf(dx * dx + dy * dy + dz * dz), &d});
        }
        std::sort(nearDoors.begin(), nearDoors.end(), [](auto& a, auto& b) { return a.first < b.first; });
        Log("doors: %u doors in level, %u hooks, %u puppet/door contacts", static_cast<unsigned>(g_doors.size()),
            static_cast<unsigned>(std::count_if(std::begin(g_opFunc), std::end(g_opFunc), [](void* f) { return f; })),
            static_cast<unsigned>(g_inside.size()));
        for (size_t i = 0; i < nearDoors.size() && i < 10; ++i) {
            void* a = nearDoors[i].second->actor;
            bool locked = false, open = false, closed = false;
            CallBool(a, L"IsLocked", locked);
            CallBool(a, L"IsOpen", open);
            CallBool(a, L"IsClosed", closed);
            int inside = 0;
            DoorHasPawn(a, nullptr, &inside);
            Log("doors: %6.0f uu  %s (%s) locked=%d open=%d closed=%d pawnsInside=%d r=%.0f h=%.0f", nearDoors[i].first,
                nearDoors[i].second->path.c_str(), ClassName(a).c_str(), locked, open, closed, inside,
                ReadFloatProp(a, "CollisionRadius", 0.f), ReadFloatProp(a, "CollisionHeight", 0.f));
        }
        return true;
    }
    if (strncmp(line, "door ", 5) == 0) {
        // !door <open|unlock|lock|close|hold|release|broken|fixed> <door path>  (runs locally; syncs)
        char op[32] = {};
        char path[256] = {};
        if (sscanf_s(line + 5, "%31s %255s", op, static_cast<unsigned>(sizeof(op)), path,
                     static_cast<unsigned>(sizeof(path))) != 2) {
            Log("doors: usage !door <open|unlock|lock|close|hold|release|broken|fixed> <path>");
            return true;
        }
        void* d = FindDoorArg(path);
        if (!d) {
            Log("doors: no door '%s'", path);
            return true;
        }
        bool ok = false;
        if (!strcmp(op, "open")) ok = CallFunction(d, L"Open");
        else if (!strcmp(op, "unlock")) ok = CallFunction(d, L"unlock");
        else if (!strcmp(op, "lock")) ok = CallFunction(d, L"Lock");
        else if (!strcmp(op, "close")) ok = CallFunction(d, L"ForceClose");
        else if (!strcmp(op, "hold")) ok = CallFunction(d, L"OpenAndHold");
        else if (!strcmp(op, "release")) ok = CallFunction(d, L"GivePermissionToClose");
        else if (!strcmp(op, "broken") || !strcmp(op, "fixed")) {
            int32_t b = !strcmp(op, "broken");
            ok = FunctionParmsSize(d, L"SetBrokenState") == 4 && CallFunction(d, L"SetBrokenState", &b, sizeof(b));
        }
        Log("doors: !door %s %s -> %d", op, path, ok);
        return true;
    }
    if (strncmp(line, "doortouch ", 10) == 0) {
        void* d = FindDoorArg(line + 10);
        auto pups = PuppetActors();
        if (!d || pups.empty()) {
            Log("doors: doortouch needs a door path and a puppet (door %p, %u puppets)", d,
                static_cast<unsigned>(pups.size()));
            return true;
        }
        ScopedNoScriptHooks quiet;
        bool ok = CallWithObject(d, L"Touch", pups[0]);
        Log("doors: Touch(%p) on %s -> %d, inside=%d", pups[0], line + 10, ok, DoorHasPawn(d, pups[0]));
        return true;
    }
    if (strncmp(line, "doorsync ", 9) == 0) {
        g_proximityOn = strcmp(line + 9, "off") != 0;
        Log("doors: remote-body door opening %s", g_proximityOn ? "on" : "off");
        return true;
    }
    return false;
}
}  // namespace coop
