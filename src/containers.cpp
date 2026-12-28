// Shared loot containers (re/m4_world_objects.md sections 2.4 and 5.6) and loot scaling.
//
// Shared mode (host authority, one opener at a time):
//  - Every container open goes through the script function ShockPlayer.OpenContainer(Container,
//    Material) (StaticMeshContainer, AnimatedContainer, KeypadContainer once unlocked, corpses...).
//    We hook it through the shared ProcessRemoteFunction hook.
//  - Host opening: refused while a client holds the container's lease; otherwise the host takes
//    the lease and the open goes ahead.
//  - Client opening: blocked; the client asks the host for the lease. The host rolls the loot on its
//    copy if it never was (so both see the same items), then grants with the contents. The client
//    writes those contents into its copy and replays OpenContainer (bypassing the hook).
//  - While a container is open (InventoryManager.CurrentContainer), its 3 slots are compared every
//    0.1 s; any change (take, take-all, partial take, re-roll, the per-open difficulty pass) is sent
//    as the full contents: client -> host, host applies and relays to the others. On close the final
//    contents are sent and the lease is released.
// Personal mode: nothing is synced; every copy keeps its own containers and pickups.
// LootScale: containers we roll (and pickups on first use) get money/ammo/consumable stacks scaled.
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <map>
#include <set>

#include "engine.h"
#include "log.h"
#include "net.h"
#include "scripthook.h"
#include "wire_policy.h"
#include "worldsync.h"

namespace coop {
namespace {
// UContainer (plain UObject, offsets confirmed from natives).
constexpr size_t kSlotsOff = 0x40;     // LootSlot* LootSlots[3]
constexpr size_t kRolledOff = 0x50;    // int NumTimesRolled
constexpr size_t kFlagsOff = 0x54;     // bit0 EverInteracted, bit1 PlayerSearched
constexpr size_t kInvMgrOff = 0x58;    // InventoryManager (set by OpenContainer, used for UI refresh)
constexpr size_t kOwnerOff = 0x5C;     // owner actor
constexpr size_t kLootOff = 0x44;      // LootSlot.Loot (ItemStack*)
constexpr size_t kItemClassOff = 0x50;
constexpr size_t kStackSizeOff = 0x54;
constexpr size_t kRefCountOff = 0x40;
constexpr size_t kCurContainerOff = 0x50;  // InventoryManager.CurrentContainer
constexpr int kSlots = 3;

enum LeaseResult : uint8_t { kGranted = 0, kBusy = 1, kUnknown = 2 };

struct SlotSnap {
    bool present = false;
    void* cls = nullptr;  // local class pointer (not sent)
    std::string clsPath;
    int32_t size = 0;
};
struct Snap {
    int32_t rolled = 0;
    uint32_t flags = 0;
    SlotSnap s[kSlots];
};

void* g_fnOpenContainer = nullptr;  // ShockPlayer.OpenContainer
void* g_fnPickupOnUsed = nullptr;   // Pickup.OnUsed (loot scaling)
void* g_bypass = nullptr;           // container being replayed (let it through the hook)
std::string g_map;

// Host: container path -> player holding it open (0 = host).
std::map<std::string, uint8_t> g_leases;
// Client: our outstanding lease request.
struct Pending {
    void* container = nullptr;
    void* material = nullptr;
    std::string path;
    float timeout = 0.f;
    DWORD askedAt = 0;  // GetTickCount when the lease was asked
};
Pending g_pending;
// Shift 45 (3-Market cash register): a guest whose loot screen was still open from an earlier grant used the box
// again; its autopilot took the credits and closed it while the new request was on its way, then the grant (contents
// read before the host saw the close) was applied and sent to all: the credits were back for everyone (a dupe). A
// grant asked before this copy's last close of that container is released, not applied.
std::map<std::string, DWORD> g_closedAt;  // container path -> GetTickCount of this copy's last close
// The container the local player has open.
struct Open {
    void* c = nullptr;
    std::string path;
    bool haveSent = false;
    Snap lastSent;
    float sendIn = 0.f;
};
Open g_open;
std::set<void*> g_scaled;         // containers/pickups whose loot we already scaled (this map)
std::map<std::string, void*> g_classCache;
float g_leaseCheckIn = 1.f;

bool SharedActive() { return IsNetActive() && !LootIsPersonal(); }

// Tenenbaum's present (TenenbaumPresent, label TenenbaumGift) is each player's own (user 2026-12-25: gifts follow
// the rescuer): its level scripts fill it on the rescuer's copy only (sisters.cpp), so it is never shared.
bool PersonalContainer(void* c) {
    if (!c) return false;
    void* owner = ReadPtr(c, kOwnerOff);
    if (owner && IsA(owner, "TenenbaumPresent")) return true;
    return ObjectPath(c).find("TenenbaumPresent") != std::string::npos;
}

void* SlotStack(void* c, int i) { return ReadPtr(ReadPtr(c, kSlotsOff + 4 * i), kLootOff); }

void* InventoryManagerOf(void* pawn) {
    const int off = pawn ? FindPropertyOffset(pawn, "InventoryManager") : -1;
    void* im = off >= 0 ? ReadPtr(pawn, off) : nullptr;
    return im && IsA(im, "InventoryManager") ? im : nullptr;
}

void* LocalOpenContainer() {
    void* im = InventoryManagerOf(ReadLocalPlayer().pawn);
    return im ? ReadPtr(im, kCurContainerOff) : nullptr;
}

void* ResolveClass(const std::string& path) {
    auto it = g_classCache.find(path);
    if (it != g_classCache.end()) return it->second;
    void* c = FindObjectByPath(path);
    if (c && ClassName(c) != "Class") c = nullptr;
    if (!c) CapMap(g_classCache, 2048);  // class paths come from the wire
    g_classCache[path] = c;
    return c;
}

bool ReadSnap(void* c, Snap& out) {
    out = Snap{};
    uint32_t v = 0;
    if (!SafeReadU32(reinterpret_cast<uint8_t*>(c) + kRolledOff, v)) return false;
    out.rolled = static_cast<int32_t>(v);
    if (!SafeReadU32(reinterpret_cast<uint8_t*>(c) + kFlagsOff, v)) return false;
    out.flags = v & 3;
    for (int i = 0; i < kSlots; ++i) {
        void* st = SlotStack(c, i);
        if (!st) continue;
        uint32_t size = 0;
        void* cls = ReadPtr(st, kItemClassOff);
        if (!cls || !SafeReadU32(reinterpret_cast<uint8_t*>(st) + kStackSizeOff, size)) continue;
        out.s[i].present = true;
        out.s[i].cls = cls;
        out.s[i].clsPath = ObjectPath(cls);
        out.s[i].size = static_cast<int32_t>(size);
    }
    return true;
}

bool SameSnap(const Snap& a, const Snap& b) {
    if (a.rolled != b.rolled || a.flags != b.flags) return false;
    for (int i = 0; i < kSlots; ++i) {
        if (a.s[i].present != b.s[i].present) return false;
        if (a.s[i].present && (a.s[i].clsPath != b.s[i].clsPath || a.s[i].size != b.s[i].size)) return false;
    }
    return true;
}

std::string Describe(const Snap& s) {
    std::string out = "rolled=" + std::to_string(s.rolled) + " flags=" + std::to_string(s.flags) + " [";
    for (int i = 0; i < kSlots; ++i) {
        if (i) out += ", ";
        if (!s.s[i].present) out += "-";
        else {
            const size_t dot = s.s[i].clsPath.find_last_of('.');
            out += s.s[i].clsPath.substr(dot == std::string::npos ? 0 : dot + 1) + " x" + std::to_string(s.s[i].size);
        }
    }
    return out + "]";
}

void WriteSnap(ByteWriter& w, const std::string& path, const Snap& s) {
    w.str(path);
    w.i32(s.rolled);
    w.u8(static_cast<uint8_t>(s.flags & 3));
    for (int i = 0; i < kSlots; ++i) {
        w.u8(s.s[i].present ? 1 : 0);
        if (s.s[i].present) {
            w.str(s.s[i].clsPath);
            w.i32(s.s[i].size);
        }
    }
}

bool ReadSnapMsg(ByteReader& r, std::string& path, Snap& s) {
    path = r.str();
    s = Snap{};
    s.rolled = r.i32();
    s.flags = r.u8() & 3;
    for (int i = 0; i < kSlots; ++i) {
        s.s[i].present = r.u8() != 0;
        if (s.s[i].present) {
            s.s[i].clsPath = r.str();
            s.s[i].size = r.i32();
        }
    }
    return r.ok;
}

// Runs `fn` with Container.InventoryManager cleared, so native slot refreshes (0x2710D0) never push
// this container's slots into a container screen that shows another container.
template <typename F>
void WithoutContainerUi(void* c, F&& fn) {
    void* im = ReadPtr(c, kInvMgrOff);
    if (im) SafeWriteU32(reinterpret_cast<uint8_t*>(c) + kInvMgrOff, 0);
    fn();
    if (im) SafeWriteU32(reinterpret_cast<uint8_t*>(c) + kInvMgrOff, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(im)));
}

bool AddItem(void* c, int slot, void* stack) {
    if (FunctionParmsSize(c, L"AddItem") != 12) {
        Log("containers: Container.AddItem has an unexpected layout (%d)", FunctionParmsSize(c, L"AddItem"));
        return false;
    }
    struct { int32_t slot; void* item; void* outer; } p{slot, stack, ReadPtr(c, kOwnerOff)};
    return CallFunction(c, L"AddItem", &p, sizeof(p));
}

// A new ShockGame.ItemStack, made the way script does it (ItemStack.static.Allocate): the native
// execAllocate constructs an object of the class of the object it is called on, so call it on any
// existing ItemStack.
void* NewItemStack(void* c) {
    void* proto = nullptr;
    for (int i = 0; i < kSlots && !proto; ++i) {
        void* st = SlotStack(c, i);
        if (st && ClassName(st) == "ItemStack") proto = st;
    }
    if (!proto) {
        for (void* o : ScanObjectsOfClass("ItemStack", 64)) {
            if (ClassName(o) == "ItemStack") {
                proto = o;
                break;
            }
        }
    }
    if (!proto) {
        Log("containers: no ItemStack exists to allocate from");
        return nullptr;
    }
    const int ps = FunctionParmsSize(proto, L"Allocate");
    if (ps != 0x20) {
        Log("containers: Object.Allocate has an unexpected layout (%d)", ps);
        return nullptr;
    }
    // Context, Outer, string n (FString 12 bytes), Flags, Template, return value.
    uint8_t parms[0x20] = {};
    *reinterpret_cast<void**>(parms + 0) = c;
    if (!CallFunction(proto, L"Allocate", parms, sizeof(parms))) return nullptr;
    void* st = *reinterpret_cast<void**>(parms + 0x1C);
    if (!st || !IsA(st, "ItemStack")) {
        Log("containers: Allocate returned %p (%s)", st, st ? ClassName(st).c_str() : "-");
        return nullptr;
    }
    return st;
}

// Makes the local copy of container c hold exactly `s`. Not while the local player has it open.
bool ApplySnap(void* c, const Snap& s, const char* why) {
    if (c == LocalOpenContainer()) {
        Log("containers: not applying %s to %s: open here", why, ObjectPath(c).c_str());
        return false;
    }
    Snap cur;
    if (!ReadSnap(c, cur)) return false;
    if (SameSnap(cur, s)) return true;
    WithoutContainerUi(c, [&] {
        for (int i = 0; i < kSlots; ++i) {
            const SlotSnap& want = s.s[i];
            if (!ReadPtr(c, kSlotsOff + 4 * i)) continue;  // no LootSlot object: AddItem would crash
            void* st = SlotStack(c, i);
            if (!want.present) {
                if (st) AddItem(c, i, nullptr);  // empties the slot (releases the stack)
                continue;
            }
            void* cls = ResolveClass(want.clsPath);
            if (!cls) {
                Log("containers: item class %s is not loaded here; slot %d left as is", want.clsPath.c_str(), i);
                continue;
            }
            uint32_t refs = 0;
            if (st && ReadPtr(st, kItemClassOff) == cls && SafeReadU32(reinterpret_cast<uint8_t*>(st) + kRefCountOff, refs) &&
                refs <= 1) {
                SafeWriteU32(reinterpret_cast<uint8_t*>(st) + kStackSizeOff, static_cast<uint32_t>(want.size));
                continue;
            }
            void* ns = NewItemStack(c);
            if (!ns) continue;
            SafeWriteU32(reinterpret_cast<uint8_t*>(ns) + kItemClassOff, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(cls)));
            SafeWriteU32(reinterpret_cast<uint8_t*>(ns) + kStackSizeOff, static_cast<uint32_t>(want.size));
            if (!AddItem(c, i, ns)) Log("containers: AddItem failed for slot %d", i);
        }
        SafeWriteU32(reinterpret_cast<uint8_t*>(c) + kRolledOff, static_cast<uint32_t>(s.rolled));
        uint32_t f = 0;
        SafeReadU32(reinterpret_cast<uint8_t*>(c) + kFlagsOff, f);
        SafeWriteU32(reinterpret_cast<uint8_t*>(c) + kFlagsOff, (f & ~3u) | (s.flags & 3));
    });
    Snap after;
    ReadSnap(c, after);
    Log("containers: %s %s -> %s%s", why, ObjectPath(c).c_str(), Describe(after).c_str(),
        SameSnap(after, s) ? "" : " (MISMATCH)");
    return true;
}

// Rolls the loot now if it never was (so the roll is ours to scale and the host's to share).
void EnsureRolled(void* c) {
    uint32_t rolled = 0;
    if (!SafeReadU32(reinterpret_cast<uint8_t*>(c) + kRolledOff, rolled)) return;
    if (rolled == 0) {
        LocalPlayer p = ReadLocalPlayer();
        const int offLevel = p.pawn ? FindPropertyOffset(p.pawn, "Level") : -1;
        void* level = offLevel >= 0 ? ReadPtr(p.pawn, offLevel) : nullptr;
        if (!level || FunctionParmsSize(c, L"RollLoot") != 4) {
            Log("containers: cannot roll %s (level %p, RollLoot parms %d)", ObjectPath(c).c_str(), level,
                FunctionParmsSize(c, L"RollLoot"));
            return;
        }
        bool ok = false;
        WithoutContainerUi(c, [&] {
            void* parms[1] = {level};
            ok = CallFunction(c, L"RollLoot", parms, sizeof(parms));
        });
        Snap s;
        ReadSnap(c, s);
        Log("containers: rolled %s (%d) -> %s", ObjectPath(c).c_str(), ok, Describe(s).c_str());
        if (g_scaled.insert(c).second)
            for (int i = 0; i < kSlots; ++i) ScaleLootStack(SlotStack(c, i));
    }
}

bool g_testNoMaterial = false;
void ReplayOpen(void* c, void* material, const char* why, bool granted) {
    if (g_testNoMaterial && material) {
        Log("containers: TEST material dropped for %s", ObjectPath(c).c_str());
        material = nullptr;
    }
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn || FunctionParmsSize(p.pawn, L"OpenContainer") != 8) return;
    // The Material comes from the game's own call, held while the host answered. Corpses faulted in the replay
    // (exe+0x37e806 reading [null+0x2cc] in TriggerEffectEvent('OpenedContainer', , Material), 8 of 470 opens, all
    // corpses, 2026-12-24): only a live Material object is passed on, else None (the effect then uses its default).
    if (material && (!ObjectInGObjects(material) || !IsA(material, "Material"))) {
        Log("containers: material %p for %s is no longer a Material: None passed", material, ObjectPath(c).c_str());
        material = nullptr;
    }
    void* parms[2] = {c, material};
    g_bypass = c;
    bool ok = CallFunction(p.pawn, L"OpenContainer", parms, sizeof(parms));
    g_bypass = nullptr;
    const bool opened = LocalOpenContainer() == c;
    Log("containers: opening %s (%s) -> %d, open=%d", ObjectPath(c).c_str(), why, ok, opened);
    if (!opened && !IsHost() && granted) {  // granted but nothing opened: give the lease back
        ByteWriter w;
        w.str(ObjectPath(c));
        SendMsg(kMsgLeaseRelease, w.b.data(), w.b.size(), kToHost);
    }
}

bool PlayerPresent(uint8_t id) {
    for (auto& r : RemotePlayers())
        if (r.id == id) return true;
    return false;
}

// Host: does the host itself have this container open right now?
bool HostHasOpen(const std::string& path) {
    void* c = LocalOpenContainer();
    return c && ObjectPath(c) == path;
}

// Host: who holds this container (255 = nobody)?
uint8_t LeaseHolder(const std::string& path) {
    auto it = g_leases.find(path);
    if (it == g_leases.end()) return 255;
    if (it->second == 0 ? HostHasOpen(path) : PlayerPresent(it->second)) return it->second;
    g_leases.erase(it);
    return 255;
}

// ---- hook ------------------------------------------------------------------------------------------
bool OnOpenContainer(void* self, void* /*func*/, void* parms) {
    LocalPlayer p = ReadLocalPlayer();
    if (!parms || self != p.pawn) return false;
    void* c = reinterpret_cast<void**>(parms)[0];
    void* material = reinterpret_cast<void**>(parms)[1];
    if (!c || c == g_bypass || !IsA(c, "Container")) return false;
    const std::string path = ObjectPath(c);
    if (SharedActive() && PersonalContainer(c)) {
        Log("containers: %s is Tenenbaum's present: this player's own (not shared)", path.c_str());
        return false;
    }
    if (!SharedActive()) {
        if (fabsf(CurrentLootScale() - 1.f) >= 0.001f) EnsureRolled(c);  // so the roll gets scaled
        return false;
    }
    if (IsHost()) {
        const uint8_t holder = LeaseHolder(path);
        if (holder != 255 && holder != 0) {
            Log("containers: %s is being searched by player %u; not opening", path.c_str(), holder);
            return true;
        }
        g_leases[path] = 0;
        EnsureRolled(c);
        return false;
    }
    if (g_pending.container) {
        Log("containers: still waiting for the host about %s", g_pending.path.c_str());
        return true;
    }
    g_pending = {c, material, path, 3.f, GetTickCount()};
    Log("containers: open of %s asked with material %s", path.c_str(), material ? ObjectName(material).c_str() : "None");
    ByteWriter w;
    w.str(path);
    SendMsg(kMsgLeaseRequest, w.b.data(), w.b.size(), kToHost);
    Log("containers: asking the host to open %s", path.c_str());
    return true;
}

// The pickup's rolled ItemStack (rolled now if it was not yet, as OnUsed would), scaled once like OnPickupUsed does;
// nullptr without a LootSlot (GetLoot reads through it) or a stack.
void* PickupLootStack(void* self, bool scale) {
    if (!self || !GetObjectProp(self, "LootSlot")) return nullptr;
    const int offRolled = FindPropertyOffset(self, "EverRolled");  // bool, first in its dword: bit 0x1
    uint32_t bits = 0;
    if (offRolled < 0 || !SafeReadU32(reinterpret_cast<uint8_t*>(self) + offRolled, bits)) return nullptr;
    if (!(bits & 1)) {
        // Roll now (what OnUsed would do next) so the stack exists to scale; mark it rolled so
        // OnUsed does not roll again.
        if (FunctionParmsSize(self, L"RollLoot") != 0 || !CallFunction(self, L"RollLoot")) return nullptr;
        SafeWriteU32(reinterpret_cast<uint8_t*>(self) + offRolled, bits | 1);
    }
    void* stack = nullptr;
    if (FunctionParmsSize(self, L"GetLoot") == 4) CallFunction(self, L"GetLoot", &stack, sizeof(stack));
    if (stack && !IsA(stack, "ItemStack")) return nullptr;
    if (scale && fabsf(CurrentLootScale() - 1.f) >= 0.001f && g_scaled.insert(self).second) ScaleLootStack(stack);
    return stack;
}

bool OnPickupUsed(void* self, void* /*func*/, void* /*parms*/) {
    if (fabsf(CurrentLootScale() - 1.f) < 0.001f || !self || g_scaled.count(self)) return false;
    PickupLootStack(self, true);
    return false;
}

std::string ParentName(const std::string& path) {
    const size_t last = path.find_last_of('.');
    if (last == std::string::npos || last == 0) return {};
    const size_t prev = path.find_last_of('.', last - 1);
    const size_t start = prev == std::string::npos ? 0 : prev + 1;
    return path.substr(start, last - start);
}

void InstallHooks() {
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn || !EnsureScriptHook()) return;
    if (!g_fnOpenContainer) {
        void* f = FindFunctionObject(p.pawn, L"OpenContainer");
        if (f && ParentName(ObjectPath(f)) == "ShockPlayer" && FunctionParmsSize(p.pawn, L"OpenContainer") == 8) {
            g_fnOpenContainer = f;
            HookScriptFunction(f, &OnOpenContainer);
            Log("containers: watching %s", ObjectPath(f).c_str());
        }
    }
    static float pickupRetry = 0.f;
    if (!g_fnPickupOnUsed && (pickupRetry -= 1.f) <= 0.f) {
        pickupRetry = 600.f;  // ~10 s of frames between scans
        for (void* pk : ScanObjectsOfClass("Pickup", 50)) {
            void* f = FindFunctionObject(pk, L"OnUsed");
            if (f && ParentName(ObjectPath(f)) == "Pickup") {
                g_fnPickupOnUsed = f;
                HookScriptFunction(f, &OnPickupUsed);
                Log("containers: watching %s (loot scaling)", ObjectPath(f).c_str());
                break;
            }
        }
    }
}

// ---- messages --------------------------------------------------------------------------------------
void SendLeaseReply(uint8_t to, LeaseResult res, uint8_t holder, const std::string& path, void* c) {
    ByteWriter w;
    w.u8(res);
    w.u8(holder);
    Snap s;
    if (c) ReadSnap(c, s);
    WriteSnap(w, path, s);
    SendMsg(kMsgLeaseReply, w.b.data(), w.b.size(), to);
}

void OnLeaseRequest(uint8_t from, const uint8_t* p, size_t n) {
    if (!IsHost()) return;
    ByteReader r(p, n);
    const std::string path = r.str();
    if (!r.ok) return;
    void* c = ReadLocalPlayer().pawn ? ResolvePath(path) : nullptr;
    if (LootIsPersonal() || !c || !IsA(c, "Container")) {
        Log("containers: player %u asked for %s: %s here", from, path.c_str(), LootIsPersonal() ? "personal loot" : "unknown");
        SendLeaseReply(from, kUnknown, 255, path, nullptr);
        return;
    }
    const uint8_t holder = LeaseHolder(path);
    if (holder != 255 && holder != from) {
        Log("containers: player %u asked for %s: busy (player %u)", from, path.c_str(), holder);
        SendLeaseReply(from, kBusy, holder, path, nullptr);
        return;
    }
    g_leases[path] = from;
    EnsureRolled(c);
    SendLeaseReply(from, kGranted, from, path, c);
    Snap s;
    ReadSnap(c, s);
    Log("containers: player %u may open %s: %s", from, path.c_str(), Describe(s).c_str());
}

void OnLeaseReply(uint8_t from, const uint8_t* p, size_t n) {
    if (IsHost() || from != 0) return;
    ByteReader r(p, n);
    const uint8_t res = r.u8();
    const uint8_t holder = r.u8();
    std::string path;
    Snap s;
    if (!ReadSnapMsg(r, path, s)) return;
    if (!g_pending.container || g_pending.path != path) {
        Log("containers: late answer for %s ignored", path.c_str());
        if (res == kGranted) {  // we no longer want it
            ByteWriter w;
            w.str(path);
            SendMsg(kMsgLeaseRelease, w.b.data(), w.b.size(), kToHost);
        }
        return;
    }
    Pending pend = g_pending;
    g_pending = Pending{};
    if (res == kBusy) {
        Log("containers: %s is being searched by player %u", path.c_str(), holder);
        return;
    }
    auto ca = g_closedAt.find(path);
    if (res == kGranted && ca != g_closedAt.end() && static_cast<int32_t>(ca->second - pend.askedAt) >= 0) {
        Log("containers: %s granted after this copy closed it (asked %lu ms before the close): released, host contents "
            "not applied", path.c_str(), static_cast<unsigned long>(ca->second - pend.askedAt));
        ByteWriter w;
        w.str(path);
        SendMsg(kMsgLeaseRelease, w.b.data(), w.b.size(), kToHost);
        return;
    }
    if (res == kGranted) {
        ApplySnap(pend.container, s, "host contents for");
        ReplayOpen(pend.container, pend.material, "granted", true);
    } else {
        EnsureRolled(pend.container);
        ReplayOpen(pend.container, pend.material, "not shared by the host, local only", false);
    }
}

void OnContainerState(uint8_t from, const uint8_t* p, size_t n) {
    ByteReader r(p, n);
    std::string path;
    Snap s;
    if (!ReadSnapMsg(r, path, s) || LootIsPersonal()) return;
    if (!ReadLocalPlayer().pawn) return;
    void* c = ResolvePath(path);
    if (c && IsA(c, "Container")) {
        char why[48];
        snprintf(why, sizeof(why), "player %u changed", from);
        ApplySnap(c, s, why);
    } else {
        Log("containers: player %u changed %s, not in this world", from, path.c_str());
    }
    if (IsHost()) {  // relay to everyone else
        for (auto& rp : RemotePlayers())
            if (rp.id != from) SendMsg(kMsgContainerState, p, n, rp.id);
    }
}

void OnLeaseRelease(uint8_t from, const uint8_t* p, size_t n) {
    if (!IsHost()) return;
    ByteReader r(p, n);
    const std::string path = r.str();
    if (!r.ok) return;
    auto it = g_leases.find(path);
    if (it != g_leases.end() && it->second == from) {
        g_leases.erase(it);
        Log("containers: player %u closed %s", from, path.c_str());
    }
}

void SendState(const std::string& path, const Snap& s) {
    ByteWriter w;
    WriteSnap(w, path, s);
    SendMsg(kMsgContainerState, w.b.data(), w.b.size(), IsHost() ? kToAll : kToHost);
}

void ResetAll() {
    g_leases.clear();
    g_pending = Pending{};
    g_open = Open{};
    g_scaled.clear();
    g_classCache.clear();
}
}  // namespace

// Game thread (world.cpp, partial pickups): the pickup's ItemStack, rolled and scaled the way its own use would.
void* PickupStackForSync(void* pickup) { return PickupLootStack(pickup, true); }

void OnLootPolicyChanged() {
    g_leases.clear();
    g_pending = Pending{};
}

void StartContainers() {
    RegisterMsgHandler(kMsgLeaseRequest, &OnLeaseRequest);
    RegisterMsgHandler(kMsgLeaseReply, &OnLeaseReply);
    RegisterMsgHandler(kMsgContainerState, &OnContainerState);
    RegisterMsgHandler(kMsgLeaseRelease, &OnLeaseRelease);
}

void UpdateContainers(float dt) {
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn) return;
    const std::string map = CurrentMapName();
    static uintptr_t s_lvlSwap3 = 0;  // same-map reloads too (see LevelSwapped)
    if (LevelSwapped(s_lvlSwap3) | (map != g_map)) {
        g_map = map;
        ResetAll();
    }
    InstallHooks();

    if (g_pending.container) {
        g_pending.timeout -= dt;
        if (g_pending.timeout <= 0.f) {
            Pending pend = g_pending;
            g_pending = Pending{};
            Log("containers: no answer from the host about %s", pend.path.c_str());
            EnsureRolled(pend.container);
            ReplayOpen(pend.container, pend.material, "host did not answer, local only", false);
        }
    }

    // Track the container the local player has open.
    void* cur = LocalOpenContainer();
    if (cur != g_open.c) {
        if (g_open.c) {
            Snap s;
            const bool personal = PersonalContainer(g_open.c);
            if (personal) ReadSnap(g_open.c, s);  // for the log only
            if (SharedActive() && !personal && ReadSnap(g_open.c, s)) {
                if (!g_open.haveSent || !SameSnap(s, g_open.lastSent)) SendState(g_open.path, s);
                if (!IsHost()) {
                    ByteWriter w;
                    w.str(g_open.path);
                    SendMsg(kMsgLeaseRelease, w.b.data(), w.b.size(), kToHost);
                }
            }
            if (IsHost()) {
                auto it = g_leases.find(g_open.path);
                if (it != g_leases.end() && it->second == 0) g_leases.erase(it);
            }
            g_closedAt[g_open.path] = GetTickCount();
            Log("containers: closed %s -> %s", g_open.path.c_str(), Describe(s).c_str());
        }
        g_open = Open{};
        if (cur) {
            g_open.c = cur;
            g_open.path = ObjectPath(cur);
            if (IsHost() && SharedActive() && !PersonalContainer(cur)) g_leases[g_open.path] = 0;
            Snap s;
            ReadSnap(cur, s);
            Log("containers: opened %s -> %s", g_open.path.c_str(), Describe(s).c_str());
        }
    }
    if (g_open.c && SharedActive() && !PersonalContainer(g_open.c)) {
        g_open.sendIn -= dt;
        if (g_open.sendIn <= 0.f) {
            g_open.sendIn = 0.1f;
            Snap s;
            if (ReadSnap(g_open.c, s) && (!g_open.haveSent || !SameSnap(s, g_open.lastSent))) {
                SendState(g_open.path, s);
                g_open.lastSent = s;
                g_open.haveSent = true;
                Log("containers: %s now %s -> others", g_open.path.c_str(), Describe(s).c_str());
            }
        }
    }

    // Host: drop leases of players that left.
    if (IsHost() && (g_leaseCheckIn -= dt) <= 0.f) {
        g_leaseCheckIn = 1.f;
        for (auto it = g_leases.begin(); it != g_leases.end();) {
            const bool alive = it->second == 0 ? HostHasOpen(it->first) : PlayerPresent(it->second);
            it = alive ? std::next(it) : g_leases.erase(it);
        }
    }
}

bool HandleContainerCommand(const char* line) {
    if (strcmp(line, "containers") == 0) {
        LocalPlayer p = ReadLocalPlayer();
        std::vector<std::pair<float, void*>> owners;
        for (const char* cls : {"StaticMeshContainer", "AnimatedContainer", "Booty"})
            for (auto& x : FindNearestActors(cls, p.location, 8)) owners.push_back(x);
        std::sort(owners.begin(), owners.end(), [](auto& a, auto& b) { return a.first < b.first; });
        Log("containers: mode=%s, open=%s, %u lease(s), pending=%s", LootIsPersonal() ? "personal" : "shared",
            g_open.c ? g_open.path.c_str() : "-", static_cast<unsigned>(g_leases.size()),
            g_pending.container ? g_pending.path.c_str() : "-");
        for (size_t i = 0; i < owners.size() && i < 10; ++i) {
            void* c = nullptr;
            if (FunctionParmsSize(owners[i].second, L"GetContainer") == 4)
                CallFunction(owners[i].second, L"GetContainer", &c, sizeof(c));
            Snap s;
            if (c) ReadSnap(c, s);
            Log("containers: %6.0f uu  %s -> %s %s", owners[i].first, ObjectPath(owners[i].second).c_str(),
                c ? ObjectPath(c).c_str() : "(no container)", c ? Describe(s).c_str() : "");
        }
        return true;
    }
    if (strcmp(line, "leases") == 0) {
        Log("containers: %u lease(s)%s", static_cast<unsigned>(g_leases.size()), IsHost() ? "" : " (host keeps them)");
        for (auto& kv : g_leases) Log("containers:   %s -> player %u", kv.first.c_str(), kv.second);
        return true;
    }
    if (strncmp(line, "container ", 10) == 0) {
        void* c = ResolvePath(line + 10);
        Snap s;
        if (c && IsA(c, "Container") && ReadSnap(c, s)) Log("containers: %s -> %s", line + 10, Describe(s).c_str());
        else Log("containers: no container '%s' (give the Container object path, see !containers)", line + 10);
        return true;
    }
    if (strncmp(line, "lootopen ", 9) == 0) {
        // Opens a container through the normal path (hook, lease, scaling) as if used.
        void* c = ResolvePath(line + 9);
        LocalPlayer p = ReadLocalPlayer();
        if (!c || !IsA(c, "Container") || !p.pawn || FunctionParmsSize(p.pawn, L"OpenContainer") != 8) {
            Log("containers: lootopen: no container '%s'", line + 9);
            return true;
        }
        void* parms[2] = {c, nullptr};
        bool ok = CallFunction(p.pawn, L"OpenContainer", parms, sizeof(parms));
        Log("containers: lootopen %s -> %d (open=%d)", line + 9, ok, LocalOpenContainer() == c);
        return true;
    }
    if (strncmp(line, "lootremove ", 11) == 0) {
        // !lootremove <slot 0-2> <container path>: empties a slot here and tells the others.
        int slot = -1;
        char path[256] = {};
        if (sscanf_s(line + 11, "%d %255s", &slot, path, static_cast<unsigned>(sizeof(path))) != 2 || slot < 0 ||
            slot >= kSlots) {
            Log("containers: usage !lootremove <slot 0-2> <container path>");
            return true;
        }
        void* c = ResolvePath(path);
        Snap s;
        if (!c || !IsA(c, "Container") || !ReadSnap(c, s)) {
            Log("containers: no container '%s'", path);
            return true;
        }
        s.s[slot] = SlotSnap{};
        s.flags |= 1;
        ApplySnap(c, s, "!lootremove on");
        if (SharedActive()) SendState(ObjectPath(c), s);
        return true;
    }
    return false;
}
void ContainersTestNoMaterial(bool on) {
    g_testNoMaterial = on;
    Log("containers: TEST no-material replay %d", on);
}
}  // namespace coop
