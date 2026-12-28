// Shared world objects, phase 1: every player "use" goes through
// ShockPlayerController.DispatchOnUsedEvents(UsableObject). We see it by hooking
// AActor::ProcessRemoteFunction (vtable slot 6 of every actor; called before every script function
// body runs on an actor, with parameters already evaluated). The used object is identified by its
// object path, which is the same in every copy that loaded the same save.
//   - doors, buttons, switches, levers: the other copies replay the same use on their own player;
//   - pickups: the user keeps it, the item is removed (not granted) for everyone else;
//   - anything else (containers, machines, keypads with UI): only logged for now.
// See re/m4_world_objects.md.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include "world.h"
#include "story.h"

#include <windows.h>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "engine.h"
#include "frontend.h"
#include "puppets.h"
#include "log.h"
#include "net.h"
#include "rep.h"
#include "scripthook.h"
#include "wire_policy.h"
#include "worldsync.h"

namespace coop {
namespace {
void* g_fnDispatchUse = nullptr;  // UFunction* of ShockPlayerController.DispatchOnUsedEvents

struct Pending {
    WorldEventKind kind;
    std::string path;
    uint8_t from;
};
std::mutex g_inMutex;
std::deque<Pending> g_incoming;  // network thread -> game thread

const char* KindName(WorldEventKind k) {
    switch (k) {
        case WorldEventKind::Used: return "used";
        case WorldEventKind::PickedUp: return "picked up";
        case WorldEventKind::Hacked: return "hacked";
        case WorldEventKind::HackFailed: return "failed a hack of";
        case WorldEventKind::RemoteUse: return "used (host runs it)";
        case WorldEventKind::HostState: return "state of";
        case WorldEventKind::PickupLeft: return "took part of";
        case WorldEventKind::PickupHeld: return "is taking (its box is open)";
        case WorldEventKind::PickupBack: return "did not take";
    }
    return "?";
}

bool NameHas(const std::string& s, const char* part) {
    std::string a = s, b = part;
    for (auto& c : a) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    for (auto& c : b) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return a.find(b) != std::string::npos;
}

// Which objects are replayed on the other side as a "use": world switches, buttons, padlocks,
// story panels, audio diaries... (ReactiveActors). Not: pickups (handled separately), loot
// containers, and machines/keypads/stations that open a menu (later milestones). Doors themselves
// are not usable (they open on touch).
bool ReplayableUse(void* obj) {
    if (!IsA(obj, "ReactiveActor") || IsA(obj, "Pickup")) return false;
    if (IsA(obj, "StaticMeshContainer") || IsA(obj, "AnimatedContainer") || IsA(obj, "KeypadContainer")) return false;
    const std::string cls = ClassName(obj);
    for (const char* menu : {"Keypad", "Vend", "Machine", "Gatherer", "Station", "Bank", "Circus", "Inventor",
                             "Upgrade", "Hack", "Camera", "Turret", "Booty", "Corpse",
                             // Metro switch: opens the "Select a destination" screen; replayed it
                             // opened on every copy. The host's ChangeLevel moves everyone.
                             "BathysphereSwitch"}) {
        if (NameHas(cls, menu)) return false;
    }
    // Loot on a body or a prop (AggToastyBooty & co: a ReactiveActor holding a Container): a replayed
    // use opened the loot UI on every copy. containers.cpp shares the contents instead.
    if (GetObjectProp(obj, "Container")) return false;
    // 2026-12-26 (Shift 37, 6-Resi): IceShardSpawn is an FXClass actor (ice debris, spawned at runtime on one copy:
    // the guest had IceShardSpawn0, the host none). Using it does nothing; its melt is shared by autocombat's melt
    // message, which tolerates a copy without it. Its use is not sent ("not in this world" on the host).
    if (NameHas(cls, "IceShard")) return false;
    // Golden Film Reel collectible (Remastered): its use shows the pause movie's "You've unlocked an
    // episode of the Director's Commentary" splash; replayed, it popped up on every other copy.
    // Its class is named after the map ("1-Welcome2" of class "1-Welcome").
    if (IsA(obj, "DeveloperFilm") || cls == CurrentMapName()) return false;
    return true;
}

struct LocalPickup {
    void* obj;
    std::string path;
    uint64_t at;
    // 2026-12-28 (3-Market, ShotgunAnd00BuckPickup0 near the ammo cap): a partial take left the pickup in place with
    // less in it; the other copies kept the full stack and gave it all again. What it held and what the player had.
    void* stack = nullptr;
    void* itemCls = nullptr;
    int stackBefore = -1, invBefore = -1;
    bool partialChecked = false;
    // 2026-12-28 (3-Market, WeaponsPlasmidPickup4, Photographer's Eye): a first-of-its-kind pickup opens a box that
    // pauses the game; the actor stays until it is closed, and after 4 s the watch gave up ("did not happen"), so the
    // guest took the same tonic. used: the use's time; at: the wait's start, moved on while the game is paused.
    uint64_t used = 0;
    bool held = false;  // the others put it away already (PickupHeld)
};
std::vector<LocalPickup> g_pickups;  // local pickups waiting to be confirmed
std::set<std::string> g_pickedSent;  // pickups this copy already announced as picked up (this level)
// Another player's pickup put away here while its box is open (PickupHeld): who, and the collision to give back.
struct HeldAway {
    uint8_t from;
    bool collide, block;
};
std::map<std::string, HeldAway> g_heldAway;
bool LevelPaused(void* pawn);

constexpr size_t kStackItemClassOff = 0x50, kStackSizeOff = 0x54;  // ItemStack (confirmed, re/m4_world_objects.md)
int StackCount(void* stack) {
    uint32_t n = 0;
    if (!stack || !SafeReadU32(static_cast<uint8_t*>(stack) + kStackSizeOff, n) || static_cast<int32_t>(n) < 0 ||
        n > static_cast<uint32_t>(kMaxPickupStack))
        return -1;
    return static_cast<int>(n);
}
// ShockPlayer.GetNumberOfItems(class<Item>) of the local player, -1 if unknown.
int LocalItemCount(void* itemCls) {
    void* pawn = ReadLocalPlayer().pawn;
    if (!pawn || !itemCls || FunctionParmsSize(pawn, L"GetNumberOfItems") != 8) return -1;
    const int ro = FunctionParamOffset(pawn, L"GetNumberOfItems", "ReturnValue");
    if (ro != 4) return -1;
    uint8_t parms[8] = {};
    memcpy(parms, &itemCls, sizeof(itemCls));
    bool ok = false;
    {
        ScopedNoScriptHooks quiet;
        ok = CallFunction(pawn, L"GetNumberOfItems", parms, sizeof(parms));
    }
    int n = -1;
    if (ok) memcpy(&n, parms + 4, 4);
    return ok && n >= 0 ? n : -1;
}

// Another player's loot here: Destroy, or when the level refuses it (bNoDelete / bStatic) hidden with collision off,
// so nobody can see or use (pick up) it here any more.
void PutAwayPickup(void* obj, const char* who, const std::string& path) {
    uint8_t parms[16] = {};
    bool ok = CallFunction(obj, L"Destroy", parms, sizeof(parms));
    const bool gone = GetBoolProp(obj, "bDeleteMe") == 1 || GetBoolProp(obj, "bPendingDelete") == 1;
    if (!gone) {
        const bool hid = SetBoolProp(obj, "bHidden", true);
        const bool col = ActorSetCollision(obj, false, false);
        Log("world: %s picked up %s -> Destroy refused (%d); hidden %d, collision off %d", who, path.c_str(), ok, hid, col);
    } else {
        Log("world: %s picked up %s -> removed here (%d)", who, path.c_str(), ok);
    }
}

void SendPickedUp(const std::string& path) {
    CapMap(g_pickedSent, 4096);
    if (!g_pickedSent.insert(path).second) {
        Log("world: %s was announced as picked up already; not sent again", path.c_str());
        return;
    }
    Log("world: picked up %s -> remove for others", path.c_str());
    SendWorldEvent(WorldEventKind::PickedUp, path);
}

// The picker's copy, once after the use: a partial take is announced with what is left.
void CheckPartialTake(LocalPickup& lp, uint64_t now) {
    // The use hook runs before Pickup.OnUsed; its take is done by the next frames (a full take fades in 0.2 s).
    if (lp.partialChecked || now - lp.at < 150) return;
    lp.partialChecked = true;
    if (lp.stackBefore < 1 || !ObjectInGObjects(lp.obj)) return;
    const bool tookAll = GetBoolProp(lp.obj, "bShowHudElements") == 0;
    // The stack the pickup holds now (LootSlot.Loot), not a pointer kept from before the take.
    void* slot = GetObjectProp(lp.obj, "LootSlot");
    void* stack = slot ? GetObjectProp(slot, "Loot") : nullptr;
    if (stack != lp.stack) stack = nullptr;
    const int cur = StackCount(stack);
    const int inv = lp.invBefore >= 0 ? LocalItemCount(lp.itemCls) : -1;
    const int left = PartialTakeLeft(tookAll, lp.stackBefore, cur, lp.invBefore, inv);
    if (left == 0) return;
    if (left < 0) {
        // Everything came in but the game left the pickup: a full pick, put away here too.
        Log("world: %s: all %d taken (inventory %d -> %d) but the pickup stayed; full pick", lp.path.c_str(), lp.stackBefore,
            lp.invBefore, inv);
        PutAwayPickup(lp.obj, "we", lp.path);
        return;
    }
    if (stack && cur != left) SafeWriteU32(static_cast<uint8_t*>(stack) + kStackSizeOff, static_cast<uint32_t>(left));
    const std::string wire = PickupLeftWire(lp.path, left, 127);  // WorldMsg.path is 128 bytes
    Log("world: partial pickup of %s: %d -> %d left (inventory %d -> %d) -> others lower theirs%s", lp.path.c_str(),
        lp.stackBefore, left, lp.invBefore, inv, wire.empty() ? " (path too long: not sent)" : "");
    if (!wire.empty()) SendWorldEvent(WorldEventKind::PickupLeft, wire);
}

bool PickupGone(const LocalPickup& lp) {
    // Shift 13 (user: "interacting in quick succession drops the FPS"): FindObjectByPath scanned every object
    // (~74,000, a name string each) every frame for each pickup awaiting confirmation (up to 4 s each). The
    // object's own GObjects slot says the same in O(1).
    if (!ObjectInGObjects(lp.obj) || ObjectName(lp.obj) != lp.path.substr(lp.path.find_last_of('.') + 1)) return true;
    // A pickup whose LootSlot was freed has given its item away (a take that left the actor standing): gone, the same
    // rule that refuses a use of it (PickupUseGone).
    return GetBoolProp(lp.obj, "bDeleteMe") == 1 || GetBoolProp(lp.obj, "bPendingDelete") == 1 || GetBoolProp(lp.obj, "bHidden") == 1 ||
           GetBoolProp(lp.obj, "bCollideActors") == 0 || GetObjectProp(lp.obj, "LootSlot") == nullptr;
}

void ConfirmPickups() {
    const uint64_t now = GetTickCount64();
    static uint64_t lastAt = 0;  // every 100 ms is plenty
    static uint64_t pausedSince = 0;
    if (now - lastAt < 100) return;
    const uint64_t gap = now - lastAt;
    lastAt = now;
    // The pause onset is followed with no pickup waiting too: a pause from before the use (a menu, another box) is not
    // that pickup's box.
    const bool paused = LevelPaused(ReadLocalPlayer().pawn);
    if (!paused) pausedSince = 0;
    else if (!pausedSince) pausedSince = now;
    if (g_pickups.empty()) return;
    // The wait counts unpaused time only (a box can stay open for as long as the player reads it).
    const uint64_t hold = paused ? gap : (gap > 300 ? gap - 100 : 0);
    for (auto it = g_pickups.begin(); it != g_pickups.end();) {
        if (hold && it->at < now) it->at = it->at + hold > now ? now : it->at + hold;
        if (!paused && !PickupGone(*it)) CheckPartialTake(*it, now);
        const PickupStep step = JudgeLocalPickup(it->held, paused, pausedSince, it->used, PickupGone(*it), now - it->at >= 4000);
        if (step == PickupStep::Wait) {
            ++it;
            continue;
        }
        if (step == PickupStep::Held) {
            it->held = true;
            if (!LootIsPersonal()) {
                Log("world: picked up %s (its box paused the game %llu ms after the use) -> put away for others now", it->path.c_str(),
                    static_cast<unsigned long long>(pausedSince - it->used));
                SendWorldEvent(WorldEventKind::PickupHeld, it->path);
            }
            ++it;
            continue;
        }
        if (step == PickupStep::Final) {
            SendPickedUp(it->path);
        } else if (step == PickupStep::Undo) {
            Log("world: pickup of %s did not happen after its box (still there after 4 s) -> the others get it back", it->path.c_str());
            if (!LootIsPersonal()) SendWorldEvent(WorldEventKind::PickupBack, it->path);
        } else {  // a plasmid pickup plays its injection first: the 4 s cover it
            Log("world: pickup of %s did not happen (still there after 4 s); others keep theirs", it->path.c_str());
        }
        it = g_pickups.erase(it);
    }
}

// ---- remote use (2026-12-25, user: "the guest should see and do everything the host can") -------------------
// A client's use of an actor whose state only the host's copy decides (Fontaine in his chair: the drain, its ADAM and the
// fight phases live in the host's Atlas and AtlasCommanderAction) ran on the client's replica only: "local only", and
// the host's Fontaine never knew. Such a use now also goes to the host as "remote use"; the host runs it as if that
// player had used it. Not a "used" replay: the replay calls the host player's own use, which for Fontaine starts the
// host's harvesting (wrong player, refused away from the marker).
FVector ObjLoc(const void* a) {
    FVector v{};
    const int off = a ? FindPropertyOffset(a, "Location") : -1;
    if (off >= 0) memcpy(&v, reinterpret_cast<const uint8_t*>(a) + off, sizeof(v));
    return v;
}
float ObjFloat(const void* o, const char* n, float def) {
    const int off = o ? FindPropertyOffset(o, n) : -1;
    float v = def;
    if (off >= 0) memcpy(&v, reinterpret_cast<const uint8_t*>(o) + off, sizeof(v));
    return v;
}
int ObjInt(const void* o, const char* n, int def) {
    const int off = o ? FindPropertyOffset(o, n) : -1;
    int v = def;
    if (off >= 0) memcpy(&v, reinterpret_cast<const uint8_t*>(o) + off, sizeof(v));
    return v;
}
float Dist3(const FVector& a, const FVector& b) {
    const float dx = a.X - b.X, dy = a.Y - b.Y, dz = a.Z - b.Z;
    return sqrtf(dx * dx + dy * dy + dz * dz);
}
// Which client uses only the host can decide.
// 2026-12-25: a Little Sister vent (GathererVent.OnUsed: Player.EscortedGatherer = SpawnGatherer(local player)) used by
// the guest spawned a sister on the guest's copy only; rep.cpp hid her ("appeared after activation (client spawner)")
// and the host's vent stayed closed, so the escort did not start (7-Gauntlet 17:47:20). The guest's use now runs on
// the host only (the escorted sister is a host AI the clients see as a replica).
bool HostRunsUse(void* obj) { return IsA(obj, "Atlas") || IsA(obj, "GathererVent"); }
// A client's use that must not run on the client at all (it would spawn a second, local-only actor).
bool HostOnlyUse(void* obj) { return IsA(obj, "GathererVent"); }

// Host: a drain of the host's Fontaine by another player (no harvesting hands here: the Atlas side of it is run by hand).
// Atlas.OnHarvestingStarted -> bAdamDraining, AdamDrainCounter, MessageAtlasAdamDrainStarted (the level script); his own
// Tick then takes the ADAM after AdamDrainDuration (bAdamWasDrained) and the commander action gets him out of the chair.
// Hands would call OnHarvestingFinished when the needle comes out; here it is called once he is drained (or after a
// time-out). While it runs: no force move of the host player to the marker (Atlas.Tick asks for it every frame for
// "the local player"), and the game's POPINPUTCONTEXT NullInput at his get-up is dropped (the host never pushed it).
struct RemoteDrain {
    void* atlas = nullptr;
    uint8_t from = 0;
    ULONGLONG start = 0, drainedAt = 0;
    float limitSecs = 0.f;
};
RemoteDrain g_rd;
void* g_fnForceMove = nullptr;
bool OnForceMove(void* self, void* /*func*/, void* /*parms*/) {
    if (!g_rd.atlas) return false;
    LocalPlayer lp = ReadLocalPlayer();
    if (lp.pawn && GetObjectProp(lp.pawn, "CurrentHarvestTarget") == g_rd.atlas) return false;  // the host drains too
    static ULONGLONG said = 0;
    if (GetTickCount64() - said > 5000) {
        said = GetTickCount64();
        Log("world: remote drain: force move of %s to the drain marker blocked (player %u drains, not this one)",
            ObjectName(self).c_str(), g_rd.from);
    }
    return true;
}
void CallAtlasHands(void* atlas, const wchar_t* fn) {
    uint8_t parms[16] = {};  // (Hands Hands) = None
    const int size = FunctionParmsSize(atlas, fn);
    CallFunction(atlas, fn, parms, size > 0 && size <= 16 ? static_cast<size_t>(size) : 0);
}
void StartRemoteDrain(void* atlas, uint8_t from) {
    void* marker = GetObjectProp(atlas, "PlayerDrainPosition");
    void* body = PuppetActor(from);
    const float d = marker && body ? Dist3(ObjLoc(marker), ObjLoc(body)) : -1.f;
    const int inChair = GetBoolProp(atlas, "bInChair"), draining = GetBoolProp(atlas, "bAdamDraining");
    if (inChair != 1 || draining == 1 || g_rd.atlas) {
        Log("world: remote use: player %u drains %s -> refused here (in chair %d, draining %d, remote drain %s; body %.0f uu from %s)",
            from, ObjectName(atlas).c_str(), inChair, draining, g_rd.atlas ? "running" : "none", d,
            marker ? ObjectName(marker).c_str() : "?");
        return;
    }
    const float adam = ObjFloat(atlas, "AdamPercentage", -1.f);
    CallAtlasHands(atlas, L"OnHarvestingStarted");
    g_rd = RemoteDrain{atlas, from, GetTickCount64(), 0, ObjFloat(atlas, "AdamDrainDuration", 4.f) + 8.f};
    SwallowConsoleCommand(L"POPINPUTCONTEXT NullInput", static_cast<unsigned>((g_rd.limitSecs + 15.f) * 1000.f), 1);
    Log("world: remote use: player %u drains %s on the host (body %.0f uu from %s, ADAM %.2f, drain #%d, phase %d): "
        "OnHarvestingStarted -> draining %d",
        from, ObjectName(atlas).c_str(), d, marker ? ObjectName(marker).c_str() : "?", adam, ObjInt(atlas, "AdamDrainCounter", -1),
        ObjInt(atlas, "PhaseIndex", -1), GetBoolProp(atlas, "bAdamDraining"));
}
void UpdateRemoteDrain() {
    if (!g_rd.atlas) return;
    void* a = g_rd.atlas;
    const ULONGLONG now = GetTickCount64();
    if (!ObjectInGObjects(a) || GetBoolProp(a, "bDeleteMe") == 1) {
        Log("world: remote drain: Fontaine is gone; stopped");
        g_rd = RemoteDrain{};
        return;
    }
    if (!g_rd.drainedAt && GetBoolProp(a, "bAdamWasDrained") == 1) {
        g_rd.drainedAt = now;
        Log("world: remote drain: %s drained by player %u after %.1f s (ADAM now %.2f, drains done %d)", ObjectName(a).c_str(),
            g_rd.from, (now - g_rd.start) / 1000.0, ObjFloat(a, "AdamPercentage", -1.f), ObjInt(a, "NumTimesAdamDrainCompleted", -1));
    }
    const char* why = nullptr;
    if (g_rd.drainedAt && GetBoolProp(a, "bInChair") != 1) why = "drained, out of the chair";
    else if (g_rd.drainedAt && now - g_rd.drainedAt > 2500) why = "drained 2.5 s ago";
    else if (now - g_rd.start > static_cast<ULONGLONG>(g_rd.limitSecs * 1000.f)) why = "time-out, not drained";
    else if (!g_rd.drainedAt && GetBoolProp(a, "bAdamDraining") != 1) why = "the drain was broken off here";
    if (!why) return;
    if (GetBoolProp(a, "bAdamDraining") == 1) CallAtlasHands(a, L"OnHarvestingFinished");
    Log("world: remote drain by player %u ended (%s, %.1f s): OnHarvestingFinished -> draining %d, in chair %d, ADAM %.2f",
        g_rd.from, why, (now - g_rd.start) / 1000.0, GetBoolProp(a, "bAdamDraining"), GetBoolProp(a, "bInChair"),
        ObjFloat(a, "AdamPercentage", -1.f));
    g_rd = RemoteDrain{};
}

// Client: its own drain of the replica. The replica has no commander action, so nothing pulls the needle out and the
// game's PUSHINPUTCONTEXT NullInput (Atlas.OnUsed) was never popped. Once the host's Fontaine leaves the chair (his
// replica moves off the drain marker) or after a time-out: EndHarvestingAdam on the own player and the pop.
struct ClientDrain {
    void* atlas = nullptr;
    ULONGLONG start = 0;
    bool started = false;
};
ClientDrain g_cd;
void UpdateClientDrain(void* pawn) {
    if (!g_cd.atlas || !pawn) return;
    void* a = g_cd.atlas;
    const ULONGLONG now = GetTickCount64();
    if (!ObjectInGObjects(a)) {
        g_cd = ClientDrain{};
        return;
    }
    const bool harvesting = GetObjectProp(pawn, "CurrentHarvestTarget") == a;
    if (!g_cd.started) {
        if (harvesting) {
            g_cd.started = true;
            Log("world: own drain of %s started here (needle in; the host runs his side)", ObjectName(a).c_str());
        } else if (now - g_cd.start > 1500) {
            Log("world: own use of %s did not start a drain here", ObjectName(a).c_str());
            g_cd = ClientDrain{};
        }
        return;
    }
    void* marker = GetObjectProp(a, "PlayerDrainPosition");
    const float d = marker ? Dist3(ObjLoc(marker), ObjLoc(a)) : 0.f;
    const char* why = nullptr;
    if (!harvesting) why = "the needle is out already";
    else if (WorldHostChairKnown() ? GetBoolProp(a, "bInChair") != 1 : d > 400.f) why = "he left the chair";
    else if (now - g_cd.start > 25000) why = "time-out";
    if (!why) return;
    bool ended = false;
    if (harvesting) {
        ScopedNoScriptHooks quiet;
        ended = CallFunction(pawn, L"EndHarvestingAdam");
    }
    const bool popped = ExecConsole(L"POPINPUTCONTEXT NullInput");
    if (void* p = pawn) {
        ScopedNoScriptHooks quiet;
        CallFunction(p, L"EnableReticle");
    }
    Log("world: own drain of %s ended (%s, %.1f s, %.0f uu from the marker): EndHarvestingAdam %d, input context popped %d",
        ObjectName(a).c_str(), why, (now - g_cd.start) / 1000.0, d, ended, popped);
    g_cd = ClientDrain{};
}

void RestoreEscortSummoner(const char* why);
bool OnLocalUse(void* obj) {
    const std::string path = ObjectPath(obj);
    const std::string cls = ClassName(obj);
    // A pickup already taken here (deleted, its LootSlot freed): the game's use faulted in GetLoot, and the pickup was
    // announced a second time.
    if (IsA(obj, "Pickup") && PickupUseGone(true, GetBoolProp(obj, "bDeleteMe") == 1, GetBoolProp(obj, "bPendingDelete") == 1,
                                            GetObjectProp(obj, "LootSlot") != nullptr)) {
        Log("world: use of %s refused: it is already gone here", path.c_str());
        return true;
    }
    // Another player's loot, put away here (Destroy refused: hidden, collision off) is gone for this player too: a use
    // of the hidden copy gave the item a second time (BS2 round 20, RedLight Beer_Pickup1; same path here).
    if (LootUseRefused(IsA(obj, "Pickup"), GetBoolProp(obj, "bHidden") == 1, GetBoolProp(obj, "bCollideActors") != 0,
                       LootIsPersonal())) {
        Log("world: use of %s refused: another player took it (loot is the picker's)", path.c_str());
        return true;
    }
    if (IsA(obj, "Pickup") && LootIsPersonal()) {
        Log("world: picked up %s (%s) -> personal loot, others keep theirs", path.c_str(), cls.c_str());
    } else if (IsA(obj, "Pickup")) {
        // Sent once the pickup is really gone here: a refused pickup (a plasmid with no free slot,
        // inventory full) took the item away from everyone else.
        // A second use while the first is still watched (room made in between) starts the watch afresh.
        LocalPickup lp{obj, path, GetTickCount64()};
        lp.used = lp.at;
        lp.stack = PickupStackForSync(obj);
        lp.stackBefore = StackCount(lp.stack);
        if (lp.stackBefore >= 1) {
            lp.itemCls = ReadPtr(lp.stack, kStackItemClassOff);
            lp.invBefore = LocalItemCount(lp.itemCls);
        }
        Log("world: use of pickup %s: stack %d, inventory %d", path.c_str(), lp.stackBefore, lp.invBefore);
        bool pending = false;
        for (auto& w : g_pickups)
            if (w.obj == obj) lp.held = w.held, w = lp, pending = true;
        if (!pending) g_pickups.push_back(lp);
    } else if (ReplayableUse(obj)) {
        Log("world: used %s (%s) -> replay for others", path.c_str(), cls.c_str());
        SendWorldEvent(WorldEventKind::Used, path);
    } else if (IsHost() && IsA(obj, "GathererVent")) {
        RestoreEscortSummoner("a vent is used on the host");
        Log("world: used %s (%s) -> local only (host)", path.c_str(), cls.c_str());
    } else if (!IsHost() && HostRunsUse(obj)) {
        const std::string wire = RepWirePath(obj);
        Log("world: used %s (%s) -> here and on the host (remote use %s)", path.c_str(), cls.c_str(), wire.c_str());
        if (!wire.empty()) SendWorldEvent(WorldEventKind::RemoteUse, wire);
        if (IsA(obj, "Atlas")) g_cd = ClientDrain{obj, GetTickCount64(), false};
        if (HostOnlyUse(obj) && !wire.empty()) {
            // What OnUsed would have done to the vent here (the host's own script actions open it again).
            SetBoolProp(obj, "bPlayerCanSpawn", false);
            Log("world: %s: not run here (the host spawns the sister; we see her replica); bPlayerCanSpawn off here", path.c_str());
            return true;
        }
    } else {
        Log("world: used %s (%s) -> local only", path.c_str(), cls.c_str());
    }
    return false;
}

bool OnDispatchUse(void* /*self*/, void* /*func*/, void* parms) {
    void* obj = parms ? *static_cast<void**>(parms) : nullptr;  // +0 UsableObject
    return obj ? OnLocalUse(obj) : false;
}

// ---- hacking (shift 11, user: "I hacked turrets and they are still shooting me") ----------------------
// A hack done on any copy (Turret.SetHacked, also the auto-hack path; SecurityCamera.OnHackSucceeded;
// SecurityBot.Hack) is sent as world event "hacked" with the host's path of the actor (replicas: RepWirePath)
// and applied on every other copy by the same function with the local player as the hacker.
const wchar_t* const kHackFns[][2] = {{L"Turret", L"SetHacked"}, {L"SecurityCamera", L"OnHackSucceeded"}, {L"SecurityBot", L"Hack"}};
// Shift 14: actors hacked on any copy this level (SecurityBot has no bIsHacked and its IsPlayersFriend reads true when hostile).
std::set<void*> g_hackedSeen;
// 2026-12-24 (user: the guest must hack turrets, cameras, bots, vending and safes, synced host-authoritatively): every
// machine's minigame ends in ShockMachine.OnHackSucceeded / OnHackFailed (VendingStation and others override them).
// All their overrides are hooked too. A success on any copy goes out as "hacked" (the host applies it and relays it);
// a failure goes out as "failed a hack of" and only the host runs it (the alarm fires once, from the host's machine).
// One send per machine per 2 s (Turret.OnHackSucceeded calls SetHacked: one hack, two hooked calls).
std::map<void*, DWORD> g_hackSentAt;
// An FString {Data, Num, Max} at `at` as ASCII ("" if unreadable).
std::string ReadFStringAt(const uint8_t* at) {
    uint32_t data = 0, num = 0;
    if (!SafeReadU32(at, data) || !SafeReadU32(at + 4, num) || !data || num == 0 || num > 256) return std::string();
    std::string out;
    for (uint32_t i = 0; i < num; i += 2) {
        uint32_t two = 0;
        if (!SafeReadU32(reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(data)) + i * 2, two)) break;
        const wchar_t a = static_cast<wchar_t>(two & 0xFFFF), b = static_cast<wchar_t>(two >> 16);
        if (!a) break;
        out += a < 128 ? static_cast<char>(a) : '?';
        if (i + 1 >= num || !b) break;
        out += b < 128 ? static_cast<char>(b) : '?';
    }
    return out;
}
// 2026-12-26 (5-Ryan alarm test): the hack minigame's ending (HackResult) is decided on the hacker's copy, and
// ShockPlayer.OnFinishedHacking starts the security alarm there for an 'Alarm' ending (the flow reached an alarm
// tile). On a guest that alarm's bots are client spawns (hidden by enemy replication), so nobody fought them and the
// host had no alarm. A failed hack now carries its ending ("<path>|Alarm"); the host runs the same alarm.
std::string g_hackFailResult;
bool OnLocalHackKind(void* self, void* func, WorldEventKind kind) {
    if (!self || ScriptHooksSuppressed()) return false;
    // Only machines in the world: the AI actions (CameraSearchAction, TurretCommanderAction...) and the Little
    // Sister (Gatherer) have their own OnHack* that the machine's call passes on to.
    if (!IsA(self, "Actor") || IsA(self, "Gatherer")) return false;
    const std::string path = RepWirePath(self);
    if (path.empty()) return false;
    const DWORD now = GetTickCount();
    auto it = g_hackSentAt.find(self);
    if (it != g_hackSentAt.end() && now - it->second < 2000) return false;
    g_hackSentAt[self] = now;
    if (kind == WorldEventKind::Hacked) g_hackedSeen.insert(self);
    const bool alarmEnd = kind == WorldEventKind::HackFailed && g_hackFailResult == "Alarm";
    SendWorldEvent(kind, alarmEnd ? path + "|Alarm" : path);
    if (kind == WorldEventKind::HackFailed)
        Log("hack: %s failed here with the ending '%s'%s", ObjectName(self).c_str(), g_hackFailResult.c_str(),
            alarmEnd ? " (alarm: the host runs it)" : "");
    Log("hack: %s %s here (%s) -> sent to the other players as %s", ObjectName(self).c_str(),
        kind == WorldEventKind::Hacked ? "hacked" : "hack failed", ObjectName(func).c_str(), path.c_str());
    return false;
}
bool OnLocalHack(void* self, void* func, void* /*parms*/) { return OnLocalHackKind(self, func, WorldEventKind::Hacked); }
bool OnLocalHackFail(void* self, void* func, void* parms) {
    g_hackFailResult.clear();
    const int ho = parms ? FunctionParamOffset(self, L"OnHackFailed", "HackResult") : -1;
    if (ho >= 0) g_hackFailResult = ReadFStringAt(static_cast<const uint8_t*>(parms) + ho);
    return OnLocalHackKind(self, func, WorldEventKind::HackFailed);
}
// Host: the alarm branch of ShockPlayer.OnFinishedHacking for another player's 'Alarm' ending: the machine's HackInfo
// (AlarmBotType, AlarmBotCount), then SecurityManager.StartAlarm with that player's body as source and target.
void HostAlarmForHack(void* obj, uint8_t from, void* pawn) {
    // The hacker's body here; on 5-Ryan only one remote player has one (a decoy, one at a time): then another
    // player's body, else the host itself, so the alarm still runs once for everyone.
    void* body = PuppetActor(from);
    const char* whose = "the hacker's body";
    if (!body)
        for (auto& [id, b] : PuppetBodies())
            if (b) { body = b; whose = "another player's body (the hacker has none here)"; break; }
    if (!body) body = pawn, whose = "the host (no player body here)";
    const int size = FunctionParmsSize(obj, L"OnHackFailed");
    const int po = FunctionParamOffset(obj, L"OnHackFailed", "Player"), ro = FunctionParamOffset(obj, L"OnHackFailed", "ReturnValue"),
              ho = FunctionParamOffset(obj, L"OnHackFailed", "HackResult");
    void* info = nullptr;
    if (size > 0 && size <= 64 && po >= 0 && ro >= 0) {
        uint8_t parms[64] = {};
        memcpy(parms + po, &body, 4);  // the machine turns on the hacker (TurretCommanderAction.BeAttacking), not the host
        static const wchar_t kAlarm[] = L"Alarm";
        struct FStr { const wchar_t* d; int32_t num, max; } fs{kAlarm, 6, 6};
        if (ho >= 0 && ho + 12 <= size) memcpy(parms + ho, &fs, sizeof(fs));
        ScopedNoScriptHooks quiet;
        if (CallFunction(obj, L"OnHackFailed", parms, static_cast<size_t>(size))) memcpy(&info, parms + ro, 4);
    }
    std::string botType;
    uint32_t count = 0;
    if (info) {
        const int to = FindPropertyOffset(info, "AlarmBotType"), co = FindPropertyOffset(info, "AlarmBotCount");
        if (to >= 0) botType = ReadFStringAt(static_cast<const uint8_t*>(info) + to);
        if (co >= 0) SafeReadU32(static_cast<const uint8_t*>(info) + co, count);
    }
    const std::string shortType = botType.substr(botType.rfind('.') == std::string::npos ? 0 : botType.rfind('.') + 1);
    void* botClass = shortType.empty() ? nullptr : FindLoadedClass(shortType.c_str());
    void* level = pawn ? GetObjectProp(pawn, "Level") : nullptr;
    void* game = level ? GetObjectProp(level, "Game") : nullptr;
    void* mgr = nullptr;
    if (game) CallFunction(game, L"GetSecurityManager", &mgr, sizeof(mgr));
    bool ok = false;
    if (mgr && body && botClass && count > 0) {
        const int ssz = FunctionParmsSize(mgr, L"StartAlarm");
        const int os = FunctionParamOffset(mgr, L"StartAlarm", "AlarmSource"), ot = FunctionParamOffset(mgr, L"StartAlarm", "AlarmTarget"),
                  oc = FunctionParamOffset(mgr, L"StartAlarm", "BotClass"), on = FunctionParamOffset(mgr, L"StartAlarm", "NumDesiredBots"),
                  of = FunctionParamOffset(mgr, L"StartAlarm", "bForceNewSecurityTarget");
        if (ssz > 0 && ssz <= 64 && os >= 0 && ot >= 0 && oc >= 0 && on >= 0) {
            uint8_t sp[64] = {};
            memcpy(sp + os, &body, 4);
            memcpy(sp + ot, &body, 4);
            memcpy(sp + oc, &botClass, 4);
            memcpy(sp + on, &count, 4);
            const uint32_t one = 1;
            if (of >= 0) memcpy(sp + of, &one, 4);
            ok = CallFunction(mgr, L"StartAlarm", sp, static_cast<size_t>(ssz));
        }
    }
    Log("hack: player %u's hack of %s ended on an alarm -> host alarm: %s x%u on %s, %s (manager %s, class %s) -> %d", from,
        ObjectName(obj).c_str(), botType.c_str(), count, body ? ObjectName(body).c_str() : "no body", whose, mgr ? ObjectName(mgr).c_str() : "none",
        botClass ? "loaded" : "missing", ok);
}
void HookHackFunctions() {
    static std::set<void*> hooked;
    static DWORD lastTry = 0;
    static std::set<void*> classesSeen;
    if (GetTickCount() - lastTry < 5000) return;
    lastTry = GetTickCount();
    for (int i = 0; i < 3; ++i) {
        char cls[32] = {};
        for (int k = 0; kHackFns[i][0][k] && k < 31; ++k) cls[k] = static_cast<char>(kHackFns[i][0][k]);
        for (void* a : FindObjectsOfClass(cls, "", 4)) {
            void* fn = FindFunctionObject(a, kHackFns[i][1]);
            if (!fn || !hooked.insert(fn).second) continue;
            HookScriptFunction(fn, &OnLocalHack);
            Log("hack: watching %s.%ls %p", cls, kHackFns[i][1], fn);
            break;
        }
    }
    // Every loaded override of OnHackSucceeded / OnHackFailed (the UFunction objects themselves: an instance lookup
    // returned the base ShockMachine one for VendingStation, which overrides it).
    (void)classesSeen;
    for (void* f : FindObjectsOfClassCached("Function", "OnHack", 256)) {  // a 5 s poll: the snapshot is enough
        const std::string n = ObjectName(f);
        const bool ok = n == "OnHackSucceeded", bad = n == "OnHackFailed";
        if ((!ok && !bad) || !hooked.insert(f).second) continue;
        HookScriptFunction(f, ok ? &OnLocalHack : &OnLocalHackFail);
        void* outer = GetObjectProp(f, "Outer");
        Log("hack: watching %s.%s %p", outer ? ObjectName(outer).c_str() : "?", n.c_str(), f);
    }
}
bool CallWithPawn(void* obj, const wchar_t* fn, void* pawn) {
    const int size = FunctionParmsSize(obj, fn);
    if (size < 0 || size > 256) return false;
    uint8_t parms[256] = {};
    if (size >= 4) memcpy(parms, &pawn, 4);
    ScopedNoScriptHooks quiet;
    return CallFunction(obj, fn, size ? parms : nullptr, static_cast<size_t>(size));
}
// 2026-12-24 (6-Resi, guest hacked VendingStation3): OnHackSucceeded run here for another player's hack also
// shows this copy the "Hack successful" popup, which pauses it (LevelInfo.Pauser) until a key is pressed: the
// host stopped for 2 s. Another player's hack is no popup for us: for 4 s after one is applied, a pause that
// starts is closed the way the popup closes itself (stopmovie warning + ForceUnpause).
DWORD g_remoteHackAt = 0;
bool g_remoteHackPausedBefore = false;
bool LevelPaused(void* pawn) {
    void* level = pawn ? GetObjectProp(pawn, "Level") : nullptr;
    return level && GetObjectProp(level, "Pauser") != nullptr;
}
void RemoteHackPopupGuard(void* pawn) {
    if (!g_remoteHackAt) return;
    if (GetTickCount() - g_remoteHackAt > 4000) {
        g_remoteHackAt = 0;
        return;
    }
    if (g_remoteHackPausedBefore || !LevelPaused(pawn)) return;
    const bool a = ExecConsole(L"stopmovie warning"), b = ExecConsole(L"ForceUnpause");
    Log("hack: another player's hack paused this copy (its popup): closed (stopmovie warning %d, ForceUnpause %d)", a, b);
    g_remoteHackAt = 0;
}

void ApplyHack(const Pending& e) {
    std::string path = e.path;
    const bool alarmEnd = path.size() > 6 && path.compare(path.size() - 6, 6, "|Alarm") == 0;
    if (alarmEnd) path.resize(path.size() - 6);
    void* obj = RepFindByHostPath(path);
    if (!obj) obj = FindObjectByPath(path);
    LocalPlayer lp = ReadLocalPlayer();
    if (!obj || !lp.pawn) {
        Log("hack: player %u %s %s, but it is not in this world", e.from, KindName(e.kind), e.path.c_str());
        return;
    }
    g_hackSentAt[obj] = GetTickCount();  // what this applies here is not sent back
    g_remoteHackAt = GetTickCount();
    g_remoteHackPausedBefore = LevelPaused(lp.pawn);
    if (e.kind == WorldEventKind::HackFailed) {
        // Host only: the machine's own failure (alarm, shock) once, from the host's machine; clients see its results.
        if (!IsHost()) return;
        if (alarmEnd) {
            HostAlarmForHack(obj, e.from, lp.pawn);
            return;
        }
        // The machine turns on the hacker (Turret: BeAttacking(Player)): that player's body here, else the host.
        void* hacker = PuppetActor(e.from);
        const bool ok = CallWithPawn(obj, L"OnHackFailed", hacker ? hacker : lp.pawn);
        Log("hack: player %u failed the hack of %s -> OnHackFailed on host (%d, against %s)", e.from, ObjectPath(obj).c_str(), ok,
            hacker ? ObjectName(hacker).c_str() : "the host: no body of that player here");
        return;
    }
    for (auto& h : kHackFns) {
        char cls[32] = {};
        for (int k = 0; h[0][k] && k < 31; ++k) cls[k] = static_cast<char>(h[0][k]);
        if (!IsA(obj, cls)) continue;
        const bool ok = CallWithPawn(obj, h[1], lp.pawn);
        g_hackedSeen.insert(obj);
        Log("hack: %s hacked by player %u -> applied here (%ls, %d)%s", ObjectPath(obj).c_str(), e.from, h[1], ok, IsHost() ? " on host" : "");
        return;
    }
    // 2026-12-25 coverage (2-Fisheries): a door keypad hacked by the host was "no hack function known" on the guest.
    // DoorKeypadControl (a DoorAttachment, no ShockMachine) has its own OnHackSucceeded (KeypadUsed + bIsHacked).
    // 2026-12-26 (7-Science, a guest hacked SecurityCrate_Safe2): a safe is no ShockMachine either; it has its own
    // OnHackSucceeded (the local hack ran it). Any hackable object with that function takes the hack the same way.
    if (IsA(obj, "ShockMachine") || FunctionParmsSize(obj, L"OnHackSucceeded") >= 0) {
        const bool ok = CallWithPawn(obj, L"OnHackSucceeded", lp.pawn);
        g_hackedSeen.insert(obj);
        Log("hack: %s (%s) hacked by player %u -> applied here (OnHackSucceeded, %d; hacked now %d)%s", ObjectPath(obj).c_str(),
            ClassName(obj).c_str(), e.from, ok, GetBoolProp(obj, "bIsHacked"), IsHost() ? " on host" : "");
        return;
    }
    Log("hack: player %u hacked %s (%s): no hack function known for it here", e.from, e.path.c_str(), ClassName(obj).c_str());
}

// ---- escort by the nearest player (2026-12-25 summoner; 2026-12-26 nearest, coordinator: no host-only escort) ----
// GathererVent.SpawnGatherer gives her a PlayerEscort, a ShockPlayer: on the host only the host's pawn is one (a remote
// player is a splicer body there), so she waited for the host whoever summoned her. Her commander action waits by
// the escort's distance: PEGShouldWait = |her - PlayerEscort| > DistanceForPEGToWait (unless bDontWaitForPlayer), and
// PEGShouldStopWaiting = under 0.8 x that. The host drives those two inputs from the player she follows:
// - the host: the level's own distance (the game reads the host pawn itself);
// - a remote player: within 0.8 x the distance -> DistanceForPEGToWait 1e6 (the host always reads near: she walks on);
//   farther than the distance -> 1 uu (always far: she waits); between -> unchanged.
// 2026-12-26: she used to follow only her summoner, and the host's own sister only the host: a guest leading a
// host-summoned escort (host autopilot following that guest, the guest waiting by her) deadlocked when the host fell
// behind. She now follows her summoner at first and then the nearest player (a switch needs 150 uu less, so two
// players at about the same distance do not flip her each update). Any live escorted sister on the host is watched
// (also one that came back from a travel or a load, with no summoner known).
struct EscortSummoner {
    void* sis = nullptr;
    void* cmd = nullptr;
    int from = -1;     // the player she follows now: -1 the host, else a remote player id
    float dist = 0.f;  // the level's DistanceForPEGToWait
    int mode = -1;     // 0 between / the host, 1 walk on (follower near), 2 wait (follower far)
    ULONGLONG at = 0, saidAt = 0;
};
EscortSummoner g_es;
ULONGLONG g_esScanAt = 0;
void SetObjFloat(void* o, const char* n, float v) {
    const int off = o ? FindPropertyOffset(o, n) : -1;
    if (off >= 0) memcpy(reinterpret_cast<uint8_t*>(o) + off, &v, sizeof(v));
}
std::string EscortWho(int from) { return from < 0 ? std::string("the host") : "player " + std::to_string(from); }
void RestoreEscortSummoner(const char* why) {
    if (!g_es.sis) return;
    if (g_es.cmd && ObjectInGObjects(g_es.cmd) && g_es.dist > 0.f) SetObjFloat(g_es.cmd, "DistanceForPEGToWait", g_es.dist);
    Log("world: escort: %s no longer driven (followed %s; %s): her own wait for the host is back (%.0f uu)",
        ObjectInGObjects(g_es.sis) ? ObjectName(g_es.sis).c_str() : "the sister", EscortWho(g_es.from).c_str(), why, g_es.dist);
    g_es = EscortSummoner{};
    g_esScanAt = GetTickCount64() + 3000;  // the host's next vent use spawns the next one; look again after that
}
void SetEscortSummoner(void* sis, uint8_t from) {
    RestoreEscortSummoner("a new sister");
    // Her commander action exists only once her AI runs (a frame or more after the spawn): found in the update.
    g_es = EscortSummoner{sis, nullptr, from, 0.f, -1, 0, 0};
    g_es.saidAt = GetTickCount64();  // the start, for the look-up time-out
    Log("world: escort: %s summoned by player %u: she follows that player first, then the nearest player", ObjectName(sis).c_str(), from);
}
bool ResolveEscortCommander() {
    void* cmd = nullptr;
    if (FunctionParmsSize(g_es.sis, L"GetGathererCommanderAction") == 4) CallFunction(g_es.sis, L"GetGathererCommanderAction", &cmd, sizeof(cmd));
    const float d = cmd ? ObjFloat(cmd, "DistanceForPEGToWait", -1.f) : -1.f;
    if (!cmd || d <= 1.f) {
        if (GetTickCount64() - g_es.saidAt > 15000) {
            Log("world: escort: %s: no commander action / wait distance after 15 s (%.0f): she waits for the host", ObjectName(g_es.sis).c_str(), d);
            g_es = EscortSummoner{};
            g_esScanAt = GetTickCount64() + 30000;
        }
        return false;
    }
    g_es.cmd = cmd;
    g_es.dist = d;
    Log("world: escort: %s follows %s now (commander %s, wait distance %.0f uu)", ObjectName(g_es.sis).c_str(),
        EscortWho(g_es.from).c_str(), ObjectName(cmd).c_str(), d);
    return true;
}
// Host, no sister known: a live escorted sister of this level (7-Gauntlet only), every 2 s.
void FindEscortedSister() {
    const ULONGLONG now = GetTickCount64();
    if (now < g_esScanAt) return;
    g_esScanAt = now + 2000;
    const std::string map = CurrentMapName();
    if (map != "7-Gauntlet") return;
    for (void* g : FindObjectsOfClass("SpawnedPlayerEscortedGatherer", "", 16)) {
        if (!g || GetBoolProp(g, "bDeleteMe") == 1 || ObjFloat(g, "Health", 0.f) <= 0.f) continue;
        if (ObjectPath(g).find(map + ".") != 0) continue;
        g_es = EscortSummoner{g, nullptr, -1, 0.f, -1, 0, now};
        Log("world: escort: %s is out (no summoner known here): she follows the nearest player", ObjectName(g).c_str());
        return;
    }
}
void UpdateEscortSummoner() {
    if (!g_es.sis) FindEscortedSister();
    if (!g_es.sis) return;
    const ULONGLONG now = GetTickCount64();
    if (now - g_es.at < 200) return;
    g_es.at = now;
    void* sis = g_es.sis;
    if (!ObjectInGObjects(sis) || GetBoolProp(sis, "bDeleteMe") == 1 || ObjFloat(sis, "Health", 0.f) <= 0.f)
        return RestoreEscortSummoner("she died");
    if (!g_es.cmd && !ResolveEscortCommander()) return;
    const FVector her = ObjLoc(sis);
    // Who she follows: the nearest player (the host pawn, or a remote player's body), the current one kept unless
    // another is 150 uu closer. A remote follower without a body here falls back to the nearest.
    LocalPlayer lp = ReadLocalPlayer();
    int best = -2;
    float bestD = 1e30f, curD = 1e30f;
    if (lp.pawn && ObjFloat(lp.pawn, "Health", 0.f) > 0.f) {
        const float d = Dist3(her, lp.location);
        if (d < bestD) bestD = d, best = -1;
        if (g_es.from == -1) curD = d;
    }
    for (const auto& pb : PuppetBodies()) {
        if (!pb.second) continue;
        const float d = Dist3(her, ObjLoc(pb.second));
        if (d < bestD) bestD = d, best = pb.first;
        if (g_es.from == pb.first) curD = d;
    }
    if (best == -2) return;  // nobody here (the host is dead and no body): leave her as she is
    // 2026-12-26 (7-Gauntlet, guest-led): she waited for guest 2 (300 uu, "far") while the leading guest stood 190 uu
    // from her: 110 uu closer, under the 150 uu margin, and the follower only moves when the leader does: nobody moved
    // for minutes. A follower she would wait for gives way to anyone near enough for her to walk on.
    const float waitD = g_es.dist > 1.5f && g_es.dist < 900000.f ? g_es.dist : 300.f;
    const bool curFar = curD > waitD && bestD < 0.8f * waitD;
    if (best != g_es.from && (curD >= 1e29f || bestD < curD - 150.f || curFar)) {
        Log("world: escort: %s now follows %s (%.0f uu) instead of %s (%s)", ObjectName(sis).c_str(), EscortWho(best).c_str(), bestD,
            EscortWho(g_es.from).c_str(), curD >= 1e29f ? "not here" : (std::to_string(static_cast<int>(curD)) + " uu").c_str());
        g_es.from = best;
        g_es.mode = -1;
        curD = bestD;
    }
    // The level script changes the wait distance on the way (ActionChangePEGWaitDistance): follow it unless we set 1.
    const float cur = ObjFloat(g_es.cmd, "DistanceForPEGToWait", g_es.dist);
    if (cur > 1.5f && cur < 900000.f && cur != g_es.dist) g_es.dist = cur;
    const float d = curD;
    // 2026-12-26 (7-Gauntlet, guest-led, twice): a remote follower is measured by its body here, and it stands by its
    // own replica of her; both lag the real ones. The guest stood "190 uu" from her on its copy while the host read
    // 344 uu: she waited, and the guest waited for her. A remote follower gets 250 uu more before she waits.
    const int mode = g_es.from < 0 ? 0 : d < g_es.dist + 100.f ? 1 : d > g_es.dist + 250.f ? 2 : 0;
    // Not bDontWaitForPlayer: PEGShouldStopWaiting also needs it off, so a waiting sister never set off again (18:42).
    // Written every update: the level script's ActionChangePEGWaitDistance (300 uu at EscortPart) overwrote it (18:48).
    const float want = mode == 1 ? 1000000.f : mode == 2 ? 1.f : g_es.dist;  // 1e6: the host always reads near; 1: always far
    if (cur != want) SetObjFloat(g_es.cmd, "DistanceForPEGToWait", want);
    if (mode == g_es.mode) return;
    if (mode != 0 || now - g_es.saidAt > 10000) {
        g_es.saidAt = now;
        Log("world: escort: %s %.0f uu from %s: %s", EscortWho(g_es.from).c_str(), d, ObjectName(sis).c_str(),
            g_es.from < 0 ? "the host: her own wait" : mode == 1 ? "near, she walks on" : mode == 2 ? "far, she waits for that player" : "in between, unchanged");
    }
    g_es.mode = mode;
}
// Client: the escorted sister's health bar. The host's sister is a replica here and the HUD bar is driven by her
// PlayerEscort (the host); each client's own pawn gets SetEscortedGathererHealth / SetEscortedGathererDied from the replica.
bool CopyFName(void* dst, const void* src) {
    __try {
        memcpy(dst, src, 8);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
void UpdateClientEscortHud(void* pawn) {
    static ULONGLONG at = 0, scanAt = 0;
    static void* shown = nullptr;
    static void* found = nullptr;
    static int lastPct = -1;
    const ULONGLONG now = GetTickCount64();
    if (!pawn || now - at < 500) return;
    at = now;
    if (CurrentMapName() != "7-Gauntlet") {  // the only escort of the game; a GObjects scan is not free
        shown = found = nullptr;
        return;
    }
    if (found && (!ObjectInGObjects(found) || GetBoolProp(found, "bDeleteMe") == 1)) found = nullptr;
    if ((!found || ObjFloat(found, "Health", 0.f) <= 0.f) && now - scanAt > 2000) {
        scanAt = now;
        void* best = nullptr;
        for (void* g : FindObjectsOfClass("SpawnedPlayerEscortedGatherer", "", 16)) {
            if (!g || GetBoolProp(g, "bDeleteMe") == 1 || GetBoolProp(g, "bHidden") == 1) continue;
            if (ObjectPath(g).find(CurrentMapName() + ".") != 0 || ObjFloat(g, "Health", 0.f) <= 0.f) continue;
            best = g;
        }
        if (best || !found) found = best;
    }
    void* sis = found;
    if (shown && (!sis || sis != shown || ObjFloat(shown, "Health", 0.f) <= 0.f)) {
        ScopedNoScriptHooks quiet;
        const bool ok = CallFunction(pawn, L"SetEscortedGathererDied");
        Log("world: escort HUD: %s died or left: sister bar ended here (%d)", ObjectInGObjects(shown) ? ObjectName(shown).c_str() : "the sister", ok);
        shown = nullptr;
        lastPct = -1;
        if (!sis || ObjFloat(sis, "Health", 0.f) <= 0.f) return;
    }
    // 04:31 (7-Gauntlet): a dead sister stayed "found" until the next scan found none, so the bar was shown at 0% and
    // ended again every second (a log line a second on each client). A dead one gets no bar.
    if (!sis || ObjFloat(sis, "Health", 0.f) <= 0.f) return;
    // 2026-12-26 (7-Gauntlet, after a re-summon): the quest names the host's new sister; on a client that name can be a
    // dead local copy (label DeadPlayerEscortedGatherer), so a human guest's quest arrow pointed at the corpse. The
    // arrow (the pawn's GPS destination) is moved to the live sister of this copy (her replica). The autopilot does the
    // same since 0e69288.
    // 2026-12-26 05:30 (Shift 35): setting the pawn's GPSDestinationActor to the replica crashed both guests a moment later
    // (exe+0x1f6f34, also at 04:46). The quest's own ArrowActor name is changed instead, to the replica's name; the game
    // finds the arrow's actor by that name itself, as it does for the first summon.
    {
        void* qm = GetObjectProp(pawn, "QuestManager");
        void* aq = qm ? GetObjectProp(qm, "ActiveQuest") : nullptr;
        const int off = aq ? FindPropertyOffset(aq, "ArrowActor") : -1;
        if (off >= 0) {
            const auto idx = static_cast<int32_t>(reinterpret_cast<uintptr_t>(ReadPtr(aq, off)));
            const auto num = static_cast<int32_t>(reinterpret_cast<uintptr_t>(ReadPtr(aq, off + 4)));
            std::string named = NameEntryText(FNameValue{idx, 0});
            if (num > 0) named += std::to_string(num - 1);
            if (!named.empty() && named != ObjectName(sis) && named.rfind("SpawnedPlayerEscortedGatherer", 0) == 0) {
                void* old = nullptr;
                for (void* o : FindObjectsOfClass("SpawnedPlayerEscortedGatherer", named.c_str(), 16))
                    if (ObjectName(o) == named) old = o;
                if (!old || ObjFloat(old, "Health", 0.f) <= 0.f || GetBoolProp(old, "bHidden") == 1 || GetBoolProp(old, "bDeleteMe") == 1) {
                    const bool ok = CopyFName(static_cast<uint8_t*>(aq) + off, static_cast<const uint8_t*>(sis) + 0x28);
                    static void* said = nullptr;
                    if (said != sis) said = sis, Log("world: escort HUD: quest arrow named %s (dead or hidden here): now names the live sister %s (%d)",
                                                     named.c_str(), ObjectName(sis).c_str(), ok);
                }
            }
        }
    }
    const float maxH = ObjFloat(sis, "MaxHealth", 0.f), h = ObjFloat(sis, "Health", 0.f);
    if (maxH <= 0.f) return;
    const int pct = static_cast<int>(100.f * h / maxH);
    if (sis == shown && pct == lastPct) return;
    float v = 100.f * h / maxH;
    {
        ScopedNoScriptHooks quiet;
        CallFunction(pawn, L"SetEscortedGathererHealth", &v, sizeof(v));
    }
    if (sis != shown) Log("world: escort HUD: sister bar for %s here (%d%%)", ObjectName(sis).c_str(), pct);
    shown = sis;
    lastPct = pct;
}

void RunRemoteUse(const Pending& e, void* localController) {
    if (!IsHost()) return;  // relayed to the other clients: only the host runs it
    void* obj = RepFindByHostPath(e.path);
    if (!obj) obj = FindObjectByPath(e.path);
    if (!obj) {
        Log("world: remote use: player %u used %s, but it is not in this world", e.from, e.path.c_str());
        return;
    }
    if (IsA(obj, "Atlas")) {
        StartRemoteDrain(obj, e.from);
        return;
    }
    if (IsA(obj, "GathererVent")) {
        // The host player's own use of the vent, with hooks on (story broadcasts GathererWasSpawned as for a host use).
        // GathererVent.OnUsed gives the sister to "the local player": none while the host is dead (co-op wait).
        LocalPlayer lp = ReadLocalPlayer();
        const int can = GetBoolProp(obj, "bPlayerCanSpawn");
        void* before = lp.pawn ? GetObjectProp(lp.pawn, "EscortedGatherer") : nullptr;
        if (!localController || !lp.pawn || can != 1) {
            Log("world: remote use: player %u used vent %s -> refused here (%s)", e.from, ObjectName(obj).c_str(),
                !lp.pawn ? "the host has no pawn" : can != 1 ? "bPlayerCanSpawn is off on the host" : "no controller");
            return;
        }
        const bool ok = CallFunction(localController, L"DispatchOnUsedEvents", &obj, sizeof(obj));
        void* sis = GetObjectProp(lp.pawn, "EscortedGatherer");
        if (sis && sis != before) SetEscortSummoner(sis, e.from);
        Log("world: remote use: player %u used vent %s -> run on the host (%d): escorted sister %s%s, bPlayerCanSpawn now %d",
            e.from, ObjectName(obj).c_str(), ok, sis ? ObjectName(sis).c_str() : "none", sis && sis == before ? " (unchanged)" : "",
            GetBoolProp(obj, "bPlayerCanSpawn"));
        return;
    }
    // Anything else the host decides: the host player's own use (the closest the host has to "that player used it").
    // Never a pickup: that would hand the client's loot to the host player.
    if (IsA(obj, "Pickup")) {
        Log("world: remote use: player %u used pickup %s -> not run on the host (loot is the picker's)", e.from, e.path.c_str());
        return;
    }
    bool ok = false;
    if (localController) {
        ScopedNoScriptHooks quiet;
        ok = CallFunction(localController, L"DispatchOnUsedEvents", &obj, sizeof(obj));
    }
    Log("world: remote use: player %u used %s (%s) -> run on the host (%d)", e.from, ObjectPath(obj).c_str(),
        ClassName(obj).c_str(), ok);
}

// Host: Fontaine's bInChair is not replicated; the clients judged it by his replica's distance to the drain marker, which
// read "in the chair" while he fought next to it (16:41:03: the guest went to drain him while he hit it). The host sends
// it on every change and every 3 s; clients set it on the replica (Atlas.CanBeUsedNow needs it for their own use too).
ULONGLONG g_chairKnownAt = 0;
void SendChairState() {
    static ULONGLONG scanAt = 0, sentAt = 0;
    static void* atlas = nullptr;
    static int last = -1;
    const ULONGLONG now = GetTickCount64();
    if (atlas && (!ObjectInGObjects(atlas) || GetBoolProp(atlas, "bDeleteMe") == 1)) atlas = nullptr;
    if (!atlas) {
        if (now - scanAt < 5000) return;
        scanAt = now;
        for (void* a : FindObjectsOfClass("Atlas", "", 8))
            if (GetBoolProp(a, "bDeleteMe") != 1 && ObjectPath(a).find(CurrentMapName() + ".") == 0) atlas = a;
        if (!atlas) return;
        last = -1;
    }
    const int v = GetBoolProp(atlas, "bInChair");
    if (v < 0 || (v == last && now - sentAt < 3000)) return;
    const std::string path = RepWirePath(atlas);
    if (path.empty()) return;
    if (v != last) Log("world: Fontaine %s %s his chair: told the clients", ObjectName(atlas).c_str(), v ? "is in" : "has left");
    last = v;
    sentAt = now;
    SendWorldEvent(WorldEventKind::HostState, "chair|" + path + "|" + (v ? "1" : "0"));
}
void ApplyHostState(const Pending& e) {
    if (IsHost() || e.path.compare(0, 6, "chair|") != 0) return;
    const size_t bar = e.path.rfind('|');
    if (bar <= 6) return;
    const std::string path = e.path.substr(6, bar - 6);
    const bool v = e.path.substr(bar + 1) == "1";
    void* a = RepFindByHostPath(path);
    if (!a) a = FindObjectByPath(path);
    if (!a) return;
    g_chairKnownAt = GetTickCount64();
    if (GetBoolProp(a, "bInChair") != (v ? 1 : 0)) {
        SetBoolProp(a, "bInChair", v);
        Log("world: host says %s %s his chair: replica set", ObjectName(a).c_str(), v ? "is in" : "has left");
    }
}

// Another player took part of a pickup: lower this copy's stack to what is left (never raise it).
void ApplyPickupLeft(const Pending& e) {
    std::string path;
    int left = 0;
    if (!ParsePickupLeft(e.path, path, left)) {
        Log("world: player %u sent a bad partial pickup '%s'; ignored", e.from, e.path.c_str());
        return;
    }
    if (LootIsPersonal()) return;  // everyone keeps their own copy
    void* obj = FindObjectByPath(path);
    if (!obj || !IsA(obj, "Pickup")) {
        Log("world: player %u took part of %s, but %s", e.from, path.c_str(), obj ? "it is not a pickup here" : "it is not in this world");
        return;
    }
    if (PickupUseGone(true, GetBoolProp(obj, "bDeleteMe") == 1, GetBoolProp(obj, "bPendingDelete") == 1,
                      GetObjectProp(obj, "LootSlot") != nullptr) ||
        LootUseRefused(true, GetBoolProp(obj, "bHidden") == 1, GetBoolProp(obj, "bCollideActors") != 0, false)) {
        Log("world: player %u took part of %s, which is gone here already", e.from, path.c_str());
        return;
    }
    void* stack = PickupStackForSync(obj);
    const int have = StackCount(stack);
    const int set = PickupLeftApply(have, left);
    if (set < 0) {
        Log("world: player %u took part of %s: %d left there, %d here; kept", e.from, path.c_str(), left, have);
        return;
    }
    SafeWriteU32(static_cast<uint8_t*>(stack) + kStackSizeOff, static_cast<uint32_t>(set));
    Log("world: player %u took part of %s -> %d -> %d left here", e.from, path.c_str(), have, set);
}

// Another player's pickup opened its box (the game paused there): put it away here now, restorable.
void ApplyPickupHeld(const Pending& e) {
    if (LootIsPersonal()) return;  // everyone keeps their own copy
    void* obj = FindObjectByPath(e.path);
    if (!obj || !IsA(obj, "Pickup")) {
        Log("world: player %u is taking %s, but %s", e.from, e.path.c_str(), obj ? "it is not a pickup here" : "it is not in this world");
        return;
    }
    if (PickupUseGone(true, GetBoolProp(obj, "bDeleteMe") == 1, GetBoolProp(obj, "bPendingDelete") == 1,
                      GetObjectProp(obj, "LootSlot") != nullptr) ||
        GetBoolProp(obj, "bHidden") == 1) {
        Log("world: player %u is taking %s, which is gone here already", e.from, e.path.c_str());
        return;
    }
    CapMap(g_heldAway, 4096);
    g_heldAway[e.path] = {e.from, GetBoolProp(obj, "bCollideActors") == 1, GetBoolProp(obj, "bBlockActors") == 1};
    const bool hid = SetBoolProp(obj, "bHidden", true);
    const bool col = ActorSetCollision(obj, false, false);
    Log("world: player %u is taking %s (its box is open there) -> put away here for now (hidden %d, collision off %d)", e.from,
        e.path.c_str(), hid, col);
}

// That pickup did not happen after all: give it back here (only one this copy put away for that same player).
void ApplyPickupBack(const Pending& e) {
    auto it = g_heldAway.find(e.path);
    if (it == g_heldAway.end() || it->second.from != e.from) {
        Log("world: player %u did not take %s, which is not put away here for that player; ignored", e.from, e.path.c_str());
        return;
    }
    const HeldAway h = it->second;
    g_heldAway.erase(it);
    void* obj = FindObjectByPath(e.path);
    if (!obj || !IsA(obj, "Pickup") || GetBoolProp(obj, "bDeleteMe") == 1 || GetBoolProp(obj, "bPendingDelete") == 1) return;
    const bool shown = SetBoolProp(obj, "bHidden", false);
    const bool col = ActorSetCollision(obj, h.collide, h.block);
    Log("world: player %u did not take %s -> back here (shown %d, collision %d/%d: %d)", e.from, e.path.c_str(), shown, h.collide,
        h.block, col);
}

void ApplyRemote(const Pending& e, void* localController) {
    if (e.kind == WorldEventKind::PickupHeld) {
        ApplyPickupHeld(e);
        return;
    }
    if (e.kind == WorldEventKind::PickupBack) {
        ApplyPickupBack(e);
        return;
    }
    if (e.kind == WorldEventKind::HostState) {
        ApplyHostState(e);
        return;
    }
    if (e.kind == WorldEventKind::Hacked || e.kind == WorldEventKind::HackFailed) {
        ApplyHack(e);
        return;
    }
    if (e.kind == WorldEventKind::RemoteUse) {
        RunRemoteUse(e, localController);
        return;
    }
    if (e.kind == WorldEventKind::PickupLeft) {
        ApplyPickupLeft(e);
        return;
    }
    void* obj = FindObjectByPath(e.path);
    if (!obj) {
        Log("world: player %u %s %s, but it is not in this world", e.from, KindName(e.kind), e.path.c_str());
        return;
    }
    if (!FindFunctionObject(obj, L"OnUsed")) {
        Log("world: %s has no OnUsed; ignoring %s from player %u", e.path.c_str(), KindName(e.kind), e.from);
        return;
    }
    if (e.kind == WorldEventKind::Used && IsA(obj, "Pickup")) {
        // Pickups go as "picked up" (the picker keeps the item), never as a replayed use.
        Log("world: player %u used pickup %s -> not replayed here (loot is the picker's)", e.from, e.path.c_str());
    } else if (e.kind == WorldEventKind::Used) {
        ScopedNoScriptHooks quiet;
        bool ok = CallFunction(localController, L"DispatchOnUsedEvents", &obj, sizeof(obj));
        Log("world: player %u used %s -> replayed (%d)", e.from, e.path.c_str(), ok);
    } else if (e.kind == WorldEventKind::PickedUp && LootIsPersonal() && !(IsHost() && IsA(obj, "LogPickup"))) {
        Log("world: player %u picked up %s -> kept here (personal loot)", e.from, e.path.c_str());
    } else if (e.kind == WorldEventKind::PickedUp && IsHost() && IsA(obj, "LogPickup") && GetBoolProp(obj, "bHidden") != 1) {
        // Shift 14 (6-Resi 21:57:50, user: "I found the quest diary but it keeps telling me to go back"): SearchSuChong
        // completes in SuchongLogScript on MessageSoundStopped, when the diary's audio ends. Only the laptop played it.
        // The host takes the same audio log for its own player (the game's use path), so the host's copy of the story
        // hears it end. Scripts the pickup already ran (forwarded) are not run twice (story echo window).
        StoryEchoBegin();
        bool ok = false;
        {
            ScopedNoScriptHooks quiet;
            ok = CallFunction(localController, L"DispatchOnUsedEvents", &obj, sizeof(obj));
        }
        StoryEchoEnd();
        Log("world: SYNC REPAIR: player %u picked up audio log %s -> the host player takes it too (%d)", e.from, e.path.c_str(), ok);
    } else if (e.kind == WorldEventKind::PickedUp) {
        g_heldAway.erase(e.path);
        char who[24];
        snprintf(who, sizeof(who), "player %u", e.from);
        PutAwayPickup(obj, who, e.path);
    }
}
}  // namespace

bool WorldReplaysUse(void* obj) { return obj && !IsA(obj, "Pickup") && ReplayableUse(obj); }

void QueueRemoteWorldEvent(WorldEventKind kind, const std::string& path, uint8_t fromPlayer) {
    std::lock_guard<std::mutex> lock(g_inMutex);
    g_incoming.push_back({kind, path, fromPlayer});
}

void UpdateWorld() {
    static uintptr_t level = 0;
    if (LevelSwapped(level)) {  // new objects: earlier pickups and their announcements are of the old level
        g_pickups.clear();
        g_pickedSent.clear();
        g_heldAway.clear();
    }
    LocalPlayer p = ReadLocalPlayer();
    UpdateRemoteDrain();  // also while the host is dead (co-op wait: the guest fights on alone)
    if (IsHost()) UpdateEscortSummoner();
    else UpdateClientEscortHud(p.pawn);
    if (IsHost()) SendChairState();
    if (!p.controller) return;
    if (!g_fnForceMove && ScriptHookInstalled()) {
        g_fnForceMove = FindFunctionObject(p.controller, L"StartForcePlayerMove");
        if (g_fnForceMove) HookScriptFunction(g_fnForceMove, &OnForceMove);
    }
    // Co-op wait: a dead host has no pawn but must still run another player's uses (the guest alone at Fontaine).
    if (!p.pawn) {
        if (!IsHost() || !ScriptHookInstalled()) return;
        std::deque<Pending> batch;
        {
            std::lock_guard<std::mutex> lock(g_inMutex);
            for (auto it = g_incoming.begin(); it != g_incoming.end();) {
                if (it->kind == WorldEventKind::RemoteUse) {
                    batch.push_back(*it);
                    it = g_incoming.erase(it);
                } else ++it;
            }
        }
        for (auto& e : batch) RunRemoteUse(e, nullptr);
        return;
    }
    UpdateClientDrain(p.pawn);
    if (!EnsureScriptHook()) return;
    if (!g_fnDispatchUse) {
        g_fnDispatchUse = FindFunctionObject(p.controller, L"DispatchOnUsedEvents");
        if (!g_fnDispatchUse) return;
        HookScriptFunction(g_fnDispatchUse, &OnDispatchUse);
        Log("world: watching DispatchOnUsedEvents %p", g_fnDispatchUse);
    }
    HookHackFunctions();
    std::deque<Pending> batch;
    {
        std::lock_guard<std::mutex> lock(g_inMutex);
        batch.swap(g_incoming);
    }
    for (auto& e : batch) ApplyRemote(e, p.controller);
    RemoteHackPopupGuard(p.pawn);
    ConfirmPickups();
}
bool WorldHackedSeen(void* obj) { return obj && g_hackedSeen.count(obj) != 0; }
bool WorldHostChairKnown() { return g_chairKnownAt && GetTickCount64() - g_chairKnownAt < 8000; }
}  // namespace coop
