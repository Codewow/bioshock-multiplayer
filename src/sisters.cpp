// Little Sisters in co-op ("first player decides", user decision 2026-12-21; rewards to the chooser only,
// user decision 2026-12-25, same as BioShock 2).
//
// What the game does: a crying sister (her Big Daddy dead) shows the Harvest/Rescue prompt to a player
// who looks at her (input context GathererChoice). The key runs HarvestGathererExec/SaveGathererExec,
// which ends in ShockPlayer.BeginExorcisingGatherer(sister, PacifyHer) (the sequence) and
// ShockPlayer.OnCompletedExorcisingGatherer(WasPacified) (ADAM, the level counters on the local
// ShockGameInfo that drive the ending, MessagePlayerSaved/PacifiedGatherer for the level scripts).
// On a client the sister is a replica of the host's (rep.cpp), and nothing told the other players.
//
// Here (messages 176-177):
//  - 176 lock {map, sister path}: sent when a player's sequence begins. Every other copy blocks its
//    own BeginExorcisingGatherer on that sister from then on (the choice was made by the first one).
//  - 177 done {map, sister path, pacified, ADAM delta}: sent 2 s after the decider's sequence ended.
//    The ADAM and the sequence's effects stay with the chooser (the others only log it).
//    The host keeps the group record for the ending: when a client decided, the host adds the
//    harvest/rescue to its own level counters and resolves its real sister (harvest: she dies, which
//    rep.cpp sends on to the replicas; rescue: BecomeSaved). Observers see the rescued girl.
// Tenenbaum's gifts follow the rescuer. Level scripts count them in script globals (global_GatherersSaved:
// every 3rd rescue raises global_TenenbaumRewardsEarned; the present at the Gatherer's Garden holds 200 ADAM +
// items, and taking them raises global_TenenbaumRewardsClaimed). story.cpp runs GathererSaved/GathererKilled and
// the Present_* scripts on the chooser's copy only (StoryLocalScripts), and containers.cpp keeps the present's
// container personal. A client takes the host's globals with the host's snapshot save on each travel, so its own
// gift globals are kept like its player state (SisterGiftCapture / SisterGiftApply from gamesync.cpp) and the
// map's Present_LevelStartedCheck is run again on its copy to show or hide its own present.
#include "sisters.h"
#include "ai.h"

#include <windows.h>
#include <cstring>

#include <map>
#include <set>
#include <string>
#include <vector>
#include <cstdio>
#include <cstdlib>

#include "combat.h"
#include "engine.h"
#include "log.h"
#include "net.h"
#include "puppets.h"
#include "grenades.h"
#include "rep.h"
#include "scripthook.h"
#include "server.h"
#include "worldsync.h"

namespace coop {
namespace {
constexpr uint8_t kMsgSisterLock = 176;
// 2026-12-26 (6-Resi, guest-led): a replica sister is never stunned on a client (her AI does not run there), so
// CanSaveOrPacify stayed false and a guest got no Harvest/Rescue prompt after the Big Daddy died. The host now sends
// whether each sister may be chosen; the client opens or closes the choice on her replica to match.
constexpr uint8_t kMsgSisterOpen = 184;
std::map<std::string, bool> g_openSent;  // host: last state sent per sister (this map)
std::map<std::string, bool> g_openWant;  // client: the host's state per sister (re-applied when her replica is respawned)
constexpr uint8_t kMsgSisterDone = 177;

std::string g_map;
std::set<void*> g_hooked;
std::map<std::string, uint8_t> g_lockedBy;  // sister wire path -> player who decides (this map)
std::set<std::string> g_done;               // decided sisters (this map)
// 2026-12-26 (3-Market, 3 clients): the host's choice sequence was cut off (it began, never completed), and the sister
// stayed locked to the host: nobody could choose for her again. A lock with no result after 25 s lapses.
uint64_t NowMs();
std::map<std::string, uint64_t> g_lockAt;
constexpr size_t kMaxSisterKeys = 256;  // per map; paths come from the wire
bool LockedByOther(const std::string& path, int* who = nullptr) {
    auto it = g_lockedBy.find(path);
    if (who) *who = it != g_lockedBy.end() ? it->second : -1;
    if (g_done.count(path)) return true;
    if (it == g_lockedBy.end() || it->second == LocalPlayerId()) return false;
    auto at = g_lockAt.find(path);
    if (at != g_lockAt.end() && NowMs() - at->second > 25000) {
        Log("sisters: player %u's choice for %s gave no result in 25 s: the lock lapses, anyone may choose", it->second, path.c_str());
        g_lockedBy.erase(it);
        g_lockAt.erase(at);
        return false;
    }
    return true;
}
struct Pending { std::string path; bool pacified = false; int adamBefore = 0; uint64_t dueMs = 0; bool active = false; };
Pending g_mine;
std::string g_beginPath;
uint64_t g_beginAtMs = 0;
int g_beginAdam = 0;
uint64_t g_giftLogAtMs = 0;

uint64_t NowMs() { return GetTickCount64(); }

int ReadAdam(void* pawn) {
    const int off = pawn ? FindPropertyOffset(pawn, "ADAM") : -1;
    int v = 0;
    if (off >= 0) memcpy(&v, static_cast<const uint8_t*>(pawn) + off, 4);
    return v;
}

void* ParamObj(void* self, const wchar_t* fn, const char* param, void* parms) {
    const int off = FunctionParamOffset(self, fn, param);
    if (off < 0 || !parms) return nullptr;
    void* o = nullptr;
    memcpy(&o, static_cast<uint8_t*>(parms) + off, 4);
    return o;
}
bool ParamBool(void* self, const wchar_t* fn, const char* param, void* parms) {
    const int off = FunctionParamOffset(self, fn, param);
    if (off < 0 || !parms) return false;
    return (static_cast<uint8_t*>(parms)[off] & 1) != 0;
}

// The hands' state and the flag that makes Hands.ExecuteStateTransition refuse every action (ExorciseGatherer too).
std::string HandsInfo(void* pawn, void** handsOut = nullptr, int* flagOut = nullptr) {
    void* hands = pawn ? GetObjectProp(pawn, "Hands") : nullptr;
    if (handsOut) *handsOut = hands;
    if (!hands) return "no hands";
    FNameValue n{};
    const bool ok = FunctionParmsSize(hands, L"GetStateName") == 8 && CallFunction(hands, L"GetStateName", &n, sizeof(n));
    const int flag = GetBoolProp(hands, "CurrentlyExecutingScriptedHandAnimationSequence");
    if (flagOut) *flagOut = flag;
    char b[160];
    snprintf(b, sizeof b, "hands %s state %s, scripted hand sequence flag %d", ObjectName(hands).c_str(), ok ? NameEntryText(n).c_str() : "?", flag);
    return b;
}

float HealthHere(const void* pawn) {
    const int off = pawn ? FindPropertyOffset(pawn, "Health") : -1;
    float v = -1.f;
    if (off >= 0) __try {
            v = *reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(pawn) + off);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            v = -1.f;
        }
    return v;
}
// Her ADAM: Gatherer.PlayerFinishedInteractingWithGatherer gives ADAMReceivedModifier x GetMaxHarvestAmount(None), and
// ShockAI.GetMaxHarvestAmount is MaxHarvestAmount, else the ADAM stack of her rolled LootContainer. 2026-12-26 (Shift 41,
// 7-Science and 6-Slums): a guest's rescue of a replica sister paid 0 ADAM ("+0 ADAM for him"), a local one 80: a
// replica's container holds no ADAM. The host sends her amount with "may be chosen" (kMsgSisterOpen, appended); the
// chooser fills MaxHarvestAmount from it at the begin if its own copy reads 0.
std::map<std::string, float> g_hostHarvest;  // client: host path -> the host's GetMaxHarvestAmount
float HarvestAmount(void* g) {
    const int ps = g ? FunctionParmsSize(g, L"GetMaxHarvestAmount") : -1;
    if (ps < 4 || ps > 16) return -1.f;
    int off = FunctionParamOffset(g, L"GetMaxHarvestAmount", "ReturnValue");
    if (off < 0) off = ps - 4;
    uint8_t parms[16] = {};
    ScopedNoScriptHooks quiet;
    if (!CallFunction(g, L"GetMaxHarvestAmount", parms, static_cast<size_t>(ps))) return -1.f;
    float v = 0.f;
    memcpy(&v, parms + off, 4);
    return v;
}
void* FindSister(const std::string& path) {
    if (void* r = RepFindByHostPath(path)) return r;
    return FindObjectByPath(path);
}

bool OnBegin(void* self, void* /*func*/, void* parms) {
    LocalPlayer lp = ReadLocalPlayer();
    if (self != lp.pawn) return false;
    void* sister = ParamObj(self, L"BeginExorcisingGatherer", "theGatherer", parms);
    if (!sister) return false;
    const std::string path = RepWirePath(sister);
    const bool pacify = ParamBool(self, L"BeginExorcisingGatherer", "PacifyHer", parms);
    int who = -1;
    if (IsNetActive() && LockedByOther(path, &who)) {
        Log("sisters: %s %s here BLOCKED: player %d already chose for her", pacify ? "harvest" : "rescue", path.c_str(), who);
        return true;
    }
    g_lockedBy[path] = LocalPlayerId();
    g_lockAt[path] = NowMs();
    {
        // 2026-12-26 (Shift 35, 6-Resi): no sister sequence there ever ended, on any copy, host too. The hands were left
        // in a scripted hand sequence that never got its stop (CurrentlyExecutingScriptedHandAnimationSequence 1 in the
        // 6-Resi saves): Hands.ExecuteStateTransition refuses every action then, ExorciseGatherer too. Clearing the flag
        // alone was not enough (06:23:45); Hands.StopScriptedHandAnimationSequence (the game's stop: flag off and
        // ResetCurrentHandMode) made the next rescue end (06:24:38 RESCUED). A sister choice never happens inside a real
        // scripted hand sequence, so a set flag here is stale: stopped the game's way.
        void* hands = nullptr;
        int flag = -1;
        const std::string info = HandsInfo(self, &hands, &flag);
        bool stopped = false;
        if (hands && flag == 1) stopped = CallFunction(hands, L"StopScriptedHandAnimationSequence");
        Log("sisters: begin for %s: %s%s", path.c_str(), info.c_str(), flag == 1 ? (stopped ? " -> stale sequence stopped" : " -> stop FAILED") : "");
    }
    // 2026-12-26 (6-Resi, guest): on a client the sister is a frozen replica (AI LOD 0): her half of the sequence never
    // ran, so Hands.OnFinishedInteractingWithGatherer never came and the guest stayed busy with no HUD. Thaw her.
    if (!IsHost()) RepReleaseForLocalSequence(sister, "Little Sister choice");
    {
        const float here = HarvestAmount(sister);
        auto h = g_hostHarvest.find(path);
        const float host = h != g_hostHarvest.end() ? h->second : -1.f;
        bool filled = false;
        if (!IsHost() && here <= 0.f && host > 0.f) {
            const int off = FindPropertyOffset(sister, "MaxHarvestAmount");
            if (off >= 0) {
                memcpy(static_cast<uint8_t*>(sister) + off, &host, 4);
                filled = true;
            }
        }
        Log("sisters: her ADAM amount here %.0f, host %.0f%s", here, host, filled ? " -> MaxHarvestAmount set from the host (replica had none)" : "");
    }
    g_beginPath = path;
    g_beginAtMs = NowMs();
    g_beginAdam = ReadAdam(lp.pawn);
    Log("sisters: I am choosing for %s (%s); ADAM now %d -> lock sent", path.c_str(), pacify ? "harvest" : "rescue", g_beginAdam);
    if (IsNetActive()) {
        ByteWriter w;
        w.str(g_map);
        w.str(path);
        SendMsg(kMsgSisterLock, w.b.data(), w.b.size(), kToAll);
    }
    return false;
}

bool OnCompleted(void* self, void* /*func*/, void* parms) {
    LocalPlayer lp = ReadLocalPlayer();
    if (self != lp.pawn || g_beginPath.empty()) return false;
    g_mine.path = g_beginPath;
    g_mine.pacified = ParamBool(self, L"OnCompletedExorcisingGatherer", "WasPacified", parms);
    g_mine.adamBefore = g_beginAdam;
    g_mine.dueMs = NowMs() + 2000;  // the ADAM arrives with the sequence; read it a little later
    g_mine.active = true;
    g_done.insert(g_beginPath);
    g_beginPath.clear();
    Log("sisters: my sequence for %s ended: %s", g_mine.path.c_str(), g_mine.pacified ? "HARVESTED" : "RESCUED");
    return false;
}

// 2026-12-26 (Shift 41, 6-Slums host rescue after the event Big Daddy's death: the sequence ended 3 s in, then 9 ms in,
// with no OnCompletedExorcisingGatherer). The rescue ends only through the hands animation's
// AnimNotify_FinishedInteractingWithGatherer; anything else that ends it goes through OnGathererInteractionCompleted:
// Hands.ExorcisingGatherer.EndState, or ShockPlayer.InterruptGathererInteraction, which ShockPlayer.OnDamaged calls on
// ANY damage over 0. The game makes every pawn invincible and turns the AIs off for the sequence, so in single
// player nothing hurts the chooser; in co-op, hits forwarded from the host's AIs, a remote player's shots and
// lingering fire or gas still reach OnDamaged. Real damage from an enemy of this copy interrupts a rescue as in the
// game. Only co-op artifacts are blocked during this player's own sequence (first 14 s): damage the mod applies (a
// hit forwarded or replayed from another copy, a mirrored burn tick, a staged test), a player's body (puppet), an
// enemy replica's own native hit (a client's copy of a host enemy), or a mirrored grenade. Each is logged with its
// kind; the 15 s interrupt below is the mod's own and goes through.
bool g_selfInterrupt = false;
struct LastDamage {
    uint64_t atMs = 0;
    float amount = 0.f;
    std::string damager;
    std::string artifact;  // empty: real damage of this copy
} g_lastDamage;
std::string ArtifactKind(void* self, void* d) {
    if (const char* k = ModDamageKind()) return k;
    if (ScriptHooksSuppressed()) return "damage the mod replays (script hooks suppressed)";
    if (d && PuppetOwnerOf(d) >= 0) return "a player's body (puppet)";
    void* inst = d ? GetObjectProp(d, "Instigator") : nullptr;  // a weapon / projectile: its owner
    if (inst && PuppetOwnerOf(inst) >= 0) return "a player's body's weapon (puppet)";
    if (d && (IsEnemyReplica(d) || (inst && IsEnemyReplica(inst)))) return "an enemy replica's own hit (the host's enemy decides)";
    if (GrenadeHitIsMirrors(self, d)) return "a mirrored grenade";
    return "";
}
bool OnPlayerDamaged(void* self, void* /*func*/, void* parms) {
    LocalPlayer lp = ReadLocalPlayer();
    if (self != lp.pawn || g_beginPath.empty()) return false;
    const int off = FunctionParamOffset(self, L"OnDamaged", "TotalDamageDealt");
    float amt = 0.f;
    if (off >= 0 && parms) memcpy(&amt, static_cast<uint8_t*>(parms) + off, 4);
    void* d = ParamObj(self, L"OnDamaged", "Damager", parms);
    g_lastDamage.atMs = NowMs();
    g_lastDamage.amount = amt;
    g_lastDamage.damager = d ? ObjectName(d) + " (" + ClassName(d) + ")" : "None";
    g_lastDamage.artifact = ArtifactKind(self, d);
    static int said = 0;
    if (said++ < 30)
        Log("sisters: damaged during my sequence for %s (%.0f ms in): %.1f by %s: %s", g_beginPath.c_str(), double(NowMs() - g_beginAtMs), amt,
            g_lastDamage.damager.c_str(), g_lastDamage.artifact.empty() ? "real damage here" : ("co-op: " + g_lastDamage.artifact).c_str());
    return false;
}
std::string LastDamageText() {
    if (!g_lastDamage.atMs || g_lastDamage.atMs < g_beginAtMs) return "no damage since the begin";
    char b[192];
    snprintf(b, sizeof b, "last damage %.1f by %s %.0f ms ago, %s", g_lastDamage.amount, g_lastDamage.damager.c_str(),
             double(NowMs() - g_lastDamage.atMs), g_lastDamage.artifact.empty() ? "real damage here" : ("co-op: " + g_lastDamage.artifact).c_str());
    return b;
}
bool OnInterrupt(void* self, void* /*func*/, void* /*parms*/) {
    LocalPlayer lp = ReadLocalPlayer();
    if (self != lp.pawn || g_beginPath.empty() || g_selfInterrupt) return false;
    const uint64_t in = NowMs() - g_beginAtMs;
    if (in > 14000) return false;
    // OnDamaged calls it right away: the damage just recorded is its cause (none: another caller, e.g. a script)
    const bool fromDamage = g_lastDamage.atMs >= g_beginAtMs && NowMs() - g_lastDamage.atMs <= 20;
    const bool block = fromDamage && !g_lastDamage.artifact.empty();
    static int said = 0;
    if (said++ < 30)
        Log("sisters: InterruptGathererInteraction %llu ms into my sequence for %s (%s; %s): %s", static_cast<unsigned long long>(in),
            g_beginPath.c_str(), fromDamage ? LastDamageText().c_str() : "not from damage", HandsInfo(self).c_str(),
            block ? "BLOCKED (co-op damage; the sequence runs on)" : "let through (as in the game)");
    return block;
}
bool OnInteractionCompleted(void* self, void* /*func*/, void* /*parms*/) {
    LocalPlayer lp = ReadLocalPlayer();
    if (self != lp.pawn || g_beginPath.empty()) return false;
    Log("sisters: OnGathererInteractionCompleted %llu ms into my sequence for %s (%s; %s; %s)",
        static_cast<unsigned long long>(NowMs() - g_beginAtMs), g_beginPath.c_str(),
        g_selfInterrupt ? "our 15 s interrupt" : "not from an interrupt we let through: the hands' state ended",
        LastDamageText().c_str(), HandsInfo(self).c_str());
    return false;
}

// The Harvest/Rescue prompt: Gatherer.CanSaveOrPacify. Blocked (returns false) on every copy but the
// decider's once someone has started to choose for her, so the others get no choice screen.
bool OnCanSave(void* self, void* /*func*/, void* /*parms*/) {
    if (!IsNetActive()) return false;
    const std::string path = RepWirePath(self);
    int who = -1;
    const bool block = LockedByOther(path, &who);
    static std::set<std::string> told;
    if (block && told.insert(g_map + path).second) Log("sisters: no Harvest/Rescue prompt for %s here (player %d chose)", path.c_str(), who);
    return block;
}
uint64_t g_lastGathererScan = 0;
bool g_canSaveHooked = false;
uint64_t g_loadCheckAt = 0;  // when to look for a scripted hand sequence left over from a save  // the UFunction lives in ShockAI (always loaded): once is enough
void HookGatherers() {
    for (void* g : FindObjectsOfClass("Gatherer", "", 16)) {
        void* fn = FindFunctionObject(g, L"CanSaveOrPacify");
        if (fn && g_hooked.insert(fn).second) {
            HookScriptFunction(fn, &OnCanSave);
            g_canSaveHooked = true;
            Log("sisters: hooked %s.CanSaveOrPacify", ClassName(g).c_str());
        }
    }
}

void HookPawn(void* pawn) {
    for (auto& f : {std::make_pair(L"BeginExorcisingGatherer", &OnBegin), std::make_pair(L"OnCompletedExorcisingGatherer", &OnCompleted),
                    std::make_pair(L"InterruptGathererInteraction", &OnInterrupt),
                    std::make_pair(L"OnGathererInteractionCompleted", &OnInteractionCompleted), std::make_pair(L"OnDamaged", &OnPlayerDamaged)}) {
        void* fn = FindFunctionObject(pawn, f.first);
        if (fn && g_hooked.insert(fn).second) {
            // the damage path also runs inside the mod's replays (hooks suppressed there): those must be seen
            const bool always = f.second == &OnInterrupt || f.second == &OnPlayerDamaged || f.second == &OnInteractionCompleted;
            if (always) HookScriptFunctionEx(fn, f.second, true);
            else HookScriptFunction(fn, f.second);
            Log("sisters: hooked ShockPlayer.%ls", f.first);
        }
    }
}

void OnLock(uint8_t from, const uint8_t* p, size_t n) {
    ByteReader r(p, n);
    const std::string map = r.str(), path = r.str();
    if (!r.ok || map != g_map) return;
    if (!g_lockedBy.count(path) && g_lockedBy.size() >= kMaxSisterKeys) return;  // a level has a handful of sisters
    if (!g_lockedBy.count(path) || !g_lockAt.count(path) || NowMs() - g_lockAt[path] > 25000) {
        g_lockedBy[path] = from;
        g_lockAt[path] = NowMs();
    }
    Log("sisters: player %u is choosing for %s: no choice for her here", from, path.c_str());
}

void OnDone(uint8_t from, const uint8_t* p, size_t n) {
    ByteReader r(p, n);
    const std::string map = r.str(), path = r.str();
    const bool pacified = r.u8() != 0;
    const int adam = r.i32();
    if (!r.ok) return;
    if (!g_done.count(path) && g_done.size() >= kMaxSisterKeys) return;
    LocalPlayer lp = ReadLocalPlayer();
    g_done.insert(path);
    g_lockedBy[path] = from;
    // User 2026-12-25: the ADAM and effects go to the chooser only (BS2 rule). Nothing is added here.
    Log("sisters: player %u %s %s (+%d ADAM for him): chooser only, my ADAM stays %d", from, pacified ? "HARVESTED" : "RESCUED",
        path.c_str(), adam, ReadAdam(lp.pawn));
    if (!IsHost() && map == g_map && !pacified) {
        // Observer copy (shift 7, user: "no animation plays for the guest"): the sequence is first person
        // only, and the replica stayed a crying, glowing-eyed sister until the host removed her. Turn the
        // replica into the rescued girl too (a harvest arrives as her death through rep.cpp).
        void* sister = FindSister(path);
        const bool saved = sister && CallFunction(sister, L"BecomeSaved");
        Log("sisters: observer: replica %s BecomeSaved -> %d", sister ? ObjectName(sister).c_str() : "(not found)", saved);
    }
    if (!IsHost() || map != g_map) return;
    // The host keeps the group's record (the ending) and resolves its real sister.
    void* game = nullptr;
    if (void* level = lp.pawn ? GetObjectProp(lp.pawn, "Level") : nullptr) game = GetObjectProp(level, "Game");
    const bool counted = game && CallFunction(game, pacified ? L"IncrementNumHarvestedGatherersThisLevel" : L"IncrementNumSavedGatherersThisLevel");
    void* sister = FindSister(path);
    bool resolved = false;
    if (sister) {
        if (pacified) resolved = CombatKillPawn(sister, nullptr);
        else resolved = CallFunction(sister, L"BecomeSaved");
    }
    Log("sisters: host record: %s by player %u counted %d; host sister %s %s -> %d", pacified ? "harvest" : "rescue", from, counted,
        sister ? ObjectName(sister).c_str() : "(not found)", pacified ? "killed" : "BecomeSaved", resolved);
}
}  // namespace

// ---- Tenenbaum's gift globals (per player) ----------------------------------------------------------------
// Script globals are Variable objects named after the variable (Script.newGlobalVariable: Allocate(script, , name),
// then Level.GetGlobalTravelContainer().AddTravelObject). Numbers are VariableFloat (Value float), flags VariableBool.
namespace {
const char* const kGiftGlobals[] = {"global_GatherersSaved",          "global_GatherersKilled", "global_TenenbaumRewardsEarned",
                                    "global_TenenbaumRewardsClaimed", "global_FirstPresent",    "global_PresentLock"};

// Copies up to `cap` pointers of a TArray<UObject*> at arr (SEH-guarded; no objects with destructors here).
int ReadPtrArray(uintptr_t arr, void** buf, int cap) {
    int num = 0;
    __try {
        const uintptr_t data = *reinterpret_cast<uintptr_t*>(arr);
        num = *reinterpret_cast<int32_t*>(arr + 4);
        if (!data || num < 0 || num > cap) num = 0;
        for (int i = 0; i < num; ++i) buf[i] = reinterpret_cast<void**>(data)[i];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        num = 0;
    }
    return num;
}

std::vector<void*> TravelVariables() {
    std::vector<void*> out;
    LocalPlayer lp = ReadLocalPlayer();
    void* level = lp.pawn ? GetObjectProp(lp.pawn, "Level") : nullptr;
    void* gtc = level ? GetObjectProp(level, "GlobalTravelContainer") : nullptr;
    const int off = gtc ? FindPropertyOffset(gtc, "TravelObjects") : -1;
    if (off < 0) return out;
    static void* buf[4096];
    const int num = ReadPtrArray(reinterpret_cast<uintptr_t>(gtc) + off, buf, 4096);
    for (int i = 0; i < num; ++i)
        if (buf[i] && IsA(buf[i], "Variable")) out.push_back(buf[i]);
    return out;
}

bool ReadVar(void* v, std::string& out) {
    const int off = FindPropertyOffset(v, "Value");
    if (off < 0) return false;
    char b[48];
    if (IsA(v, "VariableFloat")) {
        float f = 0.f;
        memcpy(&f, static_cast<const uint8_t*>(v) + off, 4);
        snprintf(b, sizeof(b), "f%g", f);
    } else if (IsA(v, "VariableBool")) {
        snprintf(b, sizeof(b), "b%d", GetBoolProp(v, "Value") == 1 ? 1 : 0);
    } else {
        return false;
    }
    out = b;
    return true;
}
bool WriteVar(void* v, const std::string& val) {
    const int off = FindPropertyOffset(v, "Value");
    if (off < 0 || val.size() < 2) return false;
    if (val[0] == 'f' && IsA(v, "VariableFloat")) {
        const float f = static_cast<float>(atof(val.c_str() + 1));
        memcpy(static_cast<uint8_t*>(v) + off, &f, 4);
        return true;
    }
    if (val[0] == 'b' && IsA(v, "VariableBool")) return SetBoolProp(v, "Value", val[1] == '1');
    return false;
}
}  // namespace

std::string SisterGiftCapture() {
    std::string o;
    for (void* v : TravelVariables()) {
        const std::string n = ObjectName(v);
        for (const char* g : kGiftGlobals) {
            std::string val;
            if (_stricmp(n.c_str(), g) == 0 && ReadVar(v, val)) o += std::string(g) + "=" + val + ";";
        }
    }
    return o;
}

void SisterGiftApply(const std::string& text, const char* when) {
    if (text.empty()) {
        Log("sisters: gifts: no own gift globals to put back %s", when);
        return;
    }
    std::vector<void*> have = TravelVariables();
    std::string report;
    size_t p = 0;
    while (p < text.size()) {
        const size_t e = text.find(';', p), q = text.find('=', p);
        if (e == std::string::npos || q == std::string::npos || q > e) break;
        const std::string name = text.substr(p, q - p), val = text.substr(q + 1, e - q - 1);
        p = e + 1;
        void* v = nullptr;
        for (void* o : have)
            if (_stricmp(ObjectName(o).c_str(), name.c_str()) == 0) v = o;
        std::string was = "-";
        if (v) ReadVar(v, was);
        const bool ok = v && WriteVar(v, val);
        report += " " + name + " " + was + "->" + val + (ok ? "" : v ? "(write failed)" : "(not here)");
    }
    // Show or hide this player's own present: the level's own start check (destroys the courier, clears and hides the
    // present, then creates it again if Earned > Claimed). executeFromExec runs it here without a message.
    void* check = nullptr;
    const std::string map = CurrentMapName();
    for (void* sc : FindObjectsOfClass("Script", "", 4096))
        if (GetNameProp(sc, "Label") == "Present_LevelStartedCheck" && ObjectPath(sc).rfind(map + ".", 0) == 0) check = sc;
    const bool ran = check && CallFunction(check, L"executeFromExec");
    Log("sisters: gifts: own gift globals put back %s:%s; Present_LevelStartedCheck %s -> %d", when, report.c_str(),
        check ? ObjectPath(check).c_str() : "(none on this map)", ran);
}

// "!sisters gifts | setgift <global> <number> | giftcheck": test aid. setgift is a logged CHEAT on this copy only.
bool SistersCommand(const char* line) {
    if (strncmp(line, "sisters", 7) != 0 || (line[7] != 0 && line[7] != ' ')) return false;
    const char* a = line + 7;
    while (*a == ' ') ++a;
    if (!*a || !strcmp(a, "gifts")) {
        const std::string g = SisterGiftCapture();
        std::string present = "none";
        for (void* t : FindObjectsOfClass("TenenbaumPresent", "", 16))
            if (ObjectPath(t).rfind(CurrentMapName() + ".", 0) == 0)
                present = ObjectName(t) + " hidden " + std::to_string(GetBoolProp(t, "bHidden"));
        Log("sisters: gifts here: %s | present %s", g.empty() ? "(none)" : g.c_str(), present.c_str());
    } else if (!strncmp(a, "setgift ", 8)) {
        char name[96] = {};
        float v = 0.f;
        if (sscanf_s(a + 8, "%95s %f", name, static_cast<unsigned>(sizeof(name)), &v) == 2) {
            char val[32];
            snprintf(val, sizeof(val), "f%g", v);
            bool ok = false;
            for (void* o : TravelVariables())
                if (_stricmp(ObjectName(o).c_str(), name) == 0) ok = WriteVar(o, val);
            Log("sisters: CHEAT setgift %s = %g on this copy -> %d", name, v, ok);
        }
    } else if (!strcmp(a, "giftcheck")) {
        SisterGiftApply(";", "by command");
    } else {
        Log("sisters: usage !sisters gifts | setgift <global> <number> | giftcheck");
    }
    return true;
}

float SisHealth(void* g) {
    const int off = g ? FindPropertyOffset(g, "Health") : -1;
    float v = 0.f;
    if (off >= 0) memcpy(&v, static_cast<const uint8_t*>(g) + off, 4);
    return v;
}

void OnOpen(uint8_t from, const uint8_t* p, size_t n) {
    ByteReader r(p, n);
    const std::string map = r.str(), path = r.str();
    const bool open = r.u8() != 0;
    if (!r.ok || map != g_map || IsHost() || from != 0) return;
    if (r.i + 4 <= r.n) {
        const int32_t amt = r.i32();
        if (amt > 0) g_hostHarvest[path] = static_cast<float>(amt);
    }
    const auto had = g_openWant.find(path);
    const bool same = had != g_openWant.end() && had->second == open;
    g_openWant[path] = open;
    void* sister = RepFindByHostPath(path);
    if (same) return;  // the host's 10 s repeat: ClientKeepOpen keeps her open
    if (!sister || SisHealth(sister) <= 0.f) {
        Log("sisters: host: %s %s; no live replica here", path.c_str(), open ? "may be chosen" : "closed");
        return;
    }
    uint8_t parm[4] = {static_cast<uint8_t>(open ? 1 : 0), 0, 0, 0};
    const bool ok = CallFunction(sister, L"SetSaveOrPacifyExternallyEnabled", parm, sizeof(parm));
    Log("sisters: host: %s %s: replica %s choice %s -> %d", path.c_str(), open ? "may be chosen" : "closed", ObjectName(sister).c_str(),
        open ? "opened" : "closed", ok);
}

// Client: the replica of an open sister can be removed and spawned again (6-Resi: at her Big Daddy's death); the new
// one starts closed. Every second, open ones are opened again where needed.
void ClientKeepOpen() {
    static uint64_t at = 0;
    if (IsHost() || g_openWant.empty() || NowMs() - at < 1000) return;
    at = NowMs();
    for (auto& w : g_openWant) {
        if (!w.second || g_done.count(w.first)) continue;
        void* sister = RepFindByHostPath(w.first);
        if (!sister || SisHealth(sister) <= 0.f) continue;
        const int off = FindPropertyOffset(sister, "SaveOrPacifyExternallyEnabled");
        if (off < 0) continue;
        // a bool property: bit 0 of its word (UE2 bitfield, first bool of its group in Gatherer)
        uint32_t word = 0;
        memcpy(&word, static_cast<const uint8_t*>(sister) + off, 4);
        static std::map<void*, int> tries;
        if (tries[sister] >= 3) continue;
        uint8_t parm[4] = {1, 0, 0, 0};
        const bool ok = CallFunction(sister, L"SetSaveOrPacifyExternallyEnabled", parm, sizeof(parm));
        uint32_t after = 0;
        memcpy(&after, static_cast<const uint8_t*>(sister) + off, 4);
        if (after != word || !tries[sister]) Log("sisters: replica %s of %s opened again (word %08x -> %08x) -> %d", ObjectName(sister).c_str(),
                                                 w.first.c_str(), word, after, ok);
        if (after == word) ++tries[sister];
    }
}

// Host: every second, the sisters whose choice is open (Big Daddy dead, she is crying) go to the clients.
void HostSendOpen() {
    static uint64_t at = 0;
    if (!IsHost() || !IsNetActive() || NowMs() - at < 1000) return;
    at = NowMs();
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn) return;
    for (void* g : FindObjectsOfClass("Gatherer", "", 32)) {
        if (ObjectPath(g).rfind(g_map + ".", 0) != 0 || !IsA(g, "Pawn")) continue;
        const std::string path = RepWirePath(g);
        bool open = false;
        if (SisHealth(g) > 0.f && !g_done.count(path)) {
            const int ps = FunctionParmsSize(g, L"CanSaveOrPacify");
            if (ps >= 4 && ps <= 16) {
                int off = FunctionParamOffset(g, L"CanSaveOrPacify", "ReturnValue");
                if (off < 0) off = ps - 4;
                uint8_t parms[16] = {};
                ScopedNoScriptHooks quiet;  // the host's own answer, not the lock filter
                open = CallFunction(g, L"CanSaveOrPacify", parms, static_cast<size_t>(ps)) && (parms[off] & 1) != 0;
            }
        }
        auto it = g_openSent.find(path);
        // 2026-12-26 (Shift 36, 6-Resi): the host sent "may be chosen now" for the MercInitialGatherer at 09:07:34,
        // before the guests had loaded the level; it was never sent again, so no guest got her prompt (prompt NOT up
        // on every guest run there). An open choice is sent again every 10 s.
        static std::map<std::string, uint64_t> s_sentAt;
        if (it != g_openSent.end() && it->second == open && !(open && NowMs() - s_sentAt[g_map + path] > 10000)) continue;
        s_sentAt[g_map + path] = NowMs();
        const bool repeat = it != g_openSent.end() && it->second == open;
        if (it == g_openSent.end() && !open) {
            g_openSent[path] = false;
            continue;
        }
        g_openSent[path] = open;
        ByteWriter w;
        w.str(g_map);
        w.str(path);
        w.u8(open ? 1 : 0);
        w.i32(static_cast<int32_t>(HarvestAmount(g)));  // her ADAM amount (appended: older receivers stop before it)
        SendMsg(kMsgSisterOpen, w.b.data(), w.b.size(), kToAll);
        if (!repeat) Log("sisters: %s %s -> sent", path.c_str(), open ? "may be chosen now" : "may no longer be chosen");
    }
}

bool MySisterSequenceRunning() { return !g_beginPath.empty() && NowMs() - g_beginAtMs < 15000; }

bool SisterDecided(void* sister) {
    return sister && g_done.count(RepWirePath(sister)) != 0;
}

void StartSisters() {
    RegisterMsgHandler(kMsgSisterLock, &OnLock);
    RegisterMsgHandler(kMsgSisterDone, &OnDone);
    RegisterMsgHandler(kMsgSisterOpen, &OnOpen);
    Log("sisters: started (messages 176-177; first player decides, ADAM and gifts to the chooser only)");
}

void UpdateSisters() {
    const std::string map = CurrentMapName();
    static uintptr_t s_lvlSwap9 = 0;  // same-map reloads too (see LevelSwapped)
    if (LevelSwapped(s_lvlSwap9) | (map != g_map)) {
        g_map = map;
        g_lockedBy.clear();
        g_lockAt.clear();
        g_openSent.clear();
        g_openWant.clear();
        g_done.clear();
        g_beginPath.clear();
        g_loadCheckAt = NowMs() + 5000;
    }
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn || !EnsureScriptHook()) return;
    HookPawn(lp.pawn);
    if (!g_canSaveHooked && NowMs() - g_lastGathererScan > 10000) {
        g_lastGathererScan = NowMs();
        HookGatherers();
    }
    if (g_giftLogAtMs && NowMs() >= g_giftLogAtMs) {
        g_giftLogAtMs = 0;
        const std::string g = SisterGiftCapture();
        Log("sisters: gifts after my choice: %s", g.empty() ? "(no gift globals yet)" : g.c_str());
    }
    // 2026-12-26 (6-Resi, guest): a sequence that began and never ended left the player busy, with no HUD and input
    // pushed to NullInput, for good. After 15 s it is interrupted the way the game does (InterruptGathererInteraction).
    if (!g_beginPath.empty() && NowMs() - g_beginAtMs > 15000) {
        const std::string info = HandsInfo(lp.pawn);
        g_selfInterrupt = true;
        const bool ok = CallFunction(lp.pawn, L"InterruptGathererInteraction");
        // The hands may still be held by a stale scripted sequence: stopped, so the next try can end.
        if (void* hands = GetObjectProp(lp.pawn, "Hands")) CallFunction(hands, L"StopScriptedHandAnimationSequence");
        // 2026-12-26 (Shift 41): InterruptGathererInteraction calls OnGathererInteractionCompleted only if
        // CurrentExorcismTarget is still set after ResetCurrentHandMode. Without it, BeginExorcisingGatherer's
        // MakeAllPawnsInvincible(true) stays (every pawn, the player too), with the HUD hidden, the AIs off and NullInput
        // pushed. Still invincible after the interrupt: the completion did not run, so it is run here.
        const bool stuck = GetBoolProp(lp.pawn, "bIsInvincible") == 1;
        const bool done = stuck && CallFunction(lp.pawn, L"OnGathererInteractionCompleted");
        g_selfInterrupt = false;
        Log("sisters: my sequence for %s did not end in 15 s (%s): interrupted (HUD, input and AIs back) -> %d%s", g_beginPath.c_str(), info.c_str(), ok,
            stuck ? (done ? "; its completion had not run (all pawns still invincible): OnGathererInteractionCompleted -> 1" : "; still invincible, completion FAILED") : "");
        if (!IsHost())
            if (void* sister = RepFindByHostPath(g_beginPath)) RepRetakeAfterLocalSequence(sister, "Little Sister choice interrupted");
        g_lockedBy.erase(g_beginPath);
        g_lockAt.erase(g_beginPath);
        g_beginPath.clear();
    }
    // 2026-12-26 (Shift 41, 6-Resi): guests could not die (health 190 -> 190 on every hit for minutes, god mode off;
    // Shift 38 too). ShockPawn.bIsInvincible: BeginExorcisingGatherer runs MakeAllPawnsInvincible(true), and only
    // OnGathererInteractionCompleted sets it back. The 6-Resi saves were made inside a sister sequence (they also hold
    // DontUpdateFocus 1 and the scripted hand sequence flag, see below), and the 15 s interrupt could skip the
    // completion, so the player stayed invincible. The game sets it only for a sister sequence, a station or vending
    // machine in use (ShockMachine.Interacting, restored at EndState) and level scripts (ActionSetPawnInvincibility);
    // the mod's server mode sets it on its own pawn. Invincible for 5 s with none of these: cleared on our own pawn.
    {
        static uint64_t s_invSince = 0, s_invCheckAt = 0;
        static int s_cleared = 0;
        if (NowMs() - s_invCheckAt > 500) {
            s_invCheckAt = NowMs();
            // Live (Shift 41, 6-Resi guests): CurrentExorcismTarget SpawnedGatherer0 came with the save too. With no
            // sequence of ours running (g_beginPath: every begin on this copy passes OnBegin), a target is a leftover.
            void* exTarget = GetObjectProp(lp.pawn, "CurrentExorcismTarget");
            bool stale = GetBoolProp(lp.pawn, "bIsInvincible") == 1 && g_beginPath.empty() && !ServerModeActive() &&
                         GetBoolProp(lp.pawn, "IsBusyDoingSomething") != 1;
            if (stale)
                for (auto& [d, m] : FindNearestActors("ShockMachine", lp.location, 4)) {
                    if (d > 400.f) break;
                    if (GetObjectProp(m, "CurrentPlayer") == lp.pawn) stale = false;  // at a machine: it restores the value
                }
            if (!stale) {
                s_invSince = 0;
            } else if (!s_invSince) {
                s_invSince = NowMs();
            } else if (NowMs() - s_invSince > 5000) {
                s_invSince = 0;
                // What OnGathererInteractionCompleted would undo, but its POPINPUTCONTEXT NullInput (nothing was pushed
                // in this session): every pawn's invincibility (MakeAllPawnsInvincible(false), the enemies loaded with
                // the save too), the target and the focus lock.
                std::string what;
                if (exTarget) {
                    what = " leftover target " + ObjectName(exTarget) + " cleared;";
                    SetObjectProp(lp.pawn, "CurrentExorcismTarget", nullptr);
                    if (lp.controller && GetBoolProp(lp.controller, "DontUpdateFocus") == 1) SetBoolProp(lp.controller, "DontUpdateFocus", false);
                }
                void* level = GetObjectProp(lp.pawn, "Level");
                void* game = level ? GetObjectProp(level, "Game") : nullptr;
                int32_t off = 0;
                if (game && FunctionParmsSize(game, L"MakeAllPawnsInvincible") == 4) {
                    const bool all = CallFunction(game, L"MakeAllPawnsInvincible", &off, sizeof(off));
                    what += all ? " MakeAllPawnsInvincible(false) 1;" : " MakeAllPawnsInvincible(false) FAILED;";
                }
                const bool ok = FunctionParmsSize(lp.pawn, L"SetInvincible") == 4 && CallFunction(lp.pawn, L"SetInvincible", &off, sizeof(off));
                int others = 0;
                std::string names;
                for (auto& [d, a] : FindNearestActors("ShockPawn", lp.location, 128))
                    if (a != lp.pawn && GetBoolProp(a, "bIsInvincible") == 1) {
                        if (++others <= 6) names += (names.empty() ? "" : ", ") + ObjectName(a);
                    }
                if (++s_cleared <= 20)
                    Log("sisters: %s: our pawn was left invincible (bIsInvincible 1 for 5 s, no sister sequence, machine or "
                        "server mode):%s SetInvincible(false) -> %d, now %d (health %.0f); other invincible pawns still: %d%s%s%s",
                        g_map.c_str(), what.c_str(), ok, GetBoolProp(lp.pawn, "bIsInvincible"), HealthHere(lp.pawn), others,
                        others ? " (" : "", names.c_str(), others ? ")" : "");
            }
        }
    }
    // 2026-12-26 (Shift 36, 6-Resi): the stale scripted hand sequence also held the host's weapon switch
    // (PendingHoldable ChemicalThrower0 for minutes, Telekinesis never in hand). No level script's hand sequence
    // survives a load, so 5 s after a level starts a set flag is stale: stopped the game's way.
    // A level's own opening sequence (1-Welcome) can be running at 5 s: the flag must still be set 40 s later.
    if (g_loadCheckAt && NowMs() >= g_loadCheckAt) {
        static int s_seen = 0;
        void* hands = nullptr;
        int flag = -1;
        const std::string info = HandsInfo(lp.pawn, &hands, &flag);
        if (!hands || flag != 1) {
            g_loadCheckAt = 0, s_seen = 0;
        } else if (!s_seen) {
            s_seen = 1, g_loadCheckAt = NowMs() + 40000;
        } else {
            g_loadCheckAt = 0, s_seen = 0;
            const bool ok = CallFunction(hands, L"StopScriptedHandAnimationSequence");
            Log("sisters: %s: %s for 45 s since the level started: stale scripted hand sequence stopped -> %d", g_map.c_str(),
                info.c_str(), ok);
        }
    }
    {
        // 2026-12-26 (Shift 36, 6-Resi): with the stale scripted hand sequence of the 6-Resi saves, guests got no
        // Harvest/Rescue prompt at all (prompt NOT up, every guest run there; host and other levels fine). Next to a
        // Little Sister (300 uu), outside a choice, a set flag is stopped the game's way, as at the start of a choice.
        static uint64_t s_handsAt = 0;
        static std::string s_saidMap;
        if (g_beginPath.empty() && NowMs() - s_handsAt > 1000) {
            s_handsAt = NowMs();
            const auto sis = FindNearestActors("Gatherer", lp.location, 1);
            if (!sis.empty() && sis[0].first < 300.f) {
                void* hands = nullptr;
                int flag = -1;
                const std::string info = HandsInfo(lp.pawn, &hands, &flag);
                // The same saves also hold ShockPlayerController.DontUpdateFocus 1 (set by BeginExorcisingGatherer):
                // no use focus ever came, so no prompt (host and guest 2 read 1, the guest after its harvest 0).
                if (lp.controller && GetBoolProp(lp.controller, "DontUpdateFocus") == 1) {
                    const bool ok = SetBoolProp(lp.controller, "DontUpdateFocus", false);
                    static std::string s_focusMap;
                    if (s_focusMap != g_map) {
                        s_focusMap = g_map;
                        Log("sisters: next to %s (%.0f uu): DontUpdateFocus was left on (no use focus, no prompt): off -> %d",
                            ObjectName(sis[0].second).c_str(), sis[0].first, ok);
                    }
                }
                if (hands && flag == 1) {
                    const bool ok = CallFunction(hands, L"StopScriptedHandAnimationSequence");
                    if (s_saidMap != g_map) {
                        s_saidMap = g_map;
                        Log("sisters: next to %s (%.0f uu): %s -> stale sequence stopped %d (so her prompt can come)",
                            ObjectName(sis[0].second).c_str(), sis[0].first, info.c_str(), ok);
                    }
                }
            }
        }
    }
    HostSendOpen();
    ClientKeepOpen();
    if (g_mine.active && NowMs() >= g_mine.dueMs) {
        g_mine.active = false;
        const int delta = ReadAdam(lp.pawn) - g_mine.adamBefore;
        Log("sisters: %s %s gave me %d ADAM -> done sent", g_mine.pacified ? "harvest of" : "rescue of", g_mine.path.c_str(), delta);
        g_giftLogAtMs = NowMs() + 12000;  // GathererSaved waits 2 s + the radio log before it raises RewardsEarned
        if (IsNetActive()) {
            ByteWriter w;
            w.str(g_map);
            w.str(g_mine.path);
            w.u8(g_mine.pacified ? 1 : 0);
            w.i32(delta > 0 ? delta : 0);
            SendMsg(kMsgSisterDone, w.b.data(), w.b.size(), kToAll);
        }
    }
}
}  // namespace coop
