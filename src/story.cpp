// Host-authoritative story progression: level scripts (Scripting.Script) run on the host; every
// copy replays what the host runs.
//
// How BioShock level scripting works (re/packages/disasm, map exports dumped from ContentBaked\pc\Maps):
//   - A level Script actor registers with Level.MessageDispatcher under its TriggeredBy labels
//     (Script.BeginPlay -> registerMessage(scriptMessageClass, TriggeredBy)).
//   - Something dispatches a Message (a UObject: MessageTriggerVolumeEnter, MessageTriggerEnter,
//     MessageRAReacted, MessagePlayerUsedObject, MessageReceivedInventory, MessagePawnDied,
//     MessageLevelStarted, MessageTimerExpired, ...) through UMessageDispatcher::Dispatch
//     (0x467750, thiscall(AActor* Dispatcher, UMessage* Msg)); receivers are found by the
//     dispatcher's Label and the message class, and get Script.onMessage(msg).
//   - Script.onMessage checks enabled / scriptMessageClass / messageFilter and calls
//     Script.execute(msg): the ONE place where a script starts because of an event. execute copies
//     the message and goes to state ExecuteScript, whose latent doActions() runs every Action
//     (UObjects: Scripting.Action subclasses) in order.
//   - Child scripts (ActionExecuteScript etc.) start through executeScriptFromScriptAction /
//     executeCriticalActionsImmediately, never through execute.
//   - Triggers: TriggerVolume.PawnEnteredVolume / PawnLeavingVolume (TriggerOnlyOnce, Disabled,
//     TriggerOnlyByLabel=Player...), TriggerRadius.Touch -> DispatchEnter/DispatchExit
//     (MaxEnterCount/MaxExitCount, -1 = unlimited), InPlayerViewTrigger.TriggerMessage (when the local
//     player has looked at it for ViewTime; then enabled=false). Their messages carry only labels.
//   - Actions that affect "the player" use Level.GetLocalPlayerController() (ActionCinematicEnter,
//     ActionEnableBathysphereModeForPlayer, ActionGiveItemsToPlayer, ActionShowBathysphereUI,
//     ActionChangeLevel...) or findByLabel('Player'): replaying a script on a copy plays it for that
//     copy's own player.
//
// Design:
//   - Classification of every Script.execute (hooked through the shared ProcessRemoteFunction hook,
//     also inside other modules' ScopedNoScriptHooks replays):
//       Local  = runs on every copy by itself, never synced: script class in StoryLocalScriptClasses
//                (TrainingScript tutorials), script label/name in StoryLocalScripts, message class in
//                StoryLocalMessages (default: load/level-start and per-player HUD/ability/damage
//                messages; a client only ever enters a map by loading the host's save), dispatched by a REPEATABLE trigger (TriggerVolume without
//                TriggerOnlyOnce, TriggerRadius with Max*Count -1: water, DOF, ambient...), or by a
//                script that is itself running Local.
//       Synced = everything else (one-shot triggers, uses, pickups, AI deaths, timers, level start...).
//   - Host: Synced executes run, and are broadcast (162) with the script path and the message
//     (class + every property as text); player references become "@pawn"/"@pc".
//   - Client: Synced executes are BLOCKED. If the event came from the local player, it is forwarded:
//       * one-shot trigger entered/left/seen by the local pawn -> 160 {kind, trigger}: the host
//         re-runs the trigger with ITS OWN pawn (TriggerOnlyByLabel=Player, class filters and
//         messageFilter expect a real player; the puppet is a Splicer), so the host trigger's
//         once-state is used too (no double fire when the host walks in later);
//       * a message dispatched by the local pawn/controller (MessageReceivedInventory...), or by an
//         object the local player just used that world.cpp does not replay (pickups, containers,
//         machines) -> 161 {script, message}: the host calls Script.onMessage (its own gates apply).
//     Everything else is dropped: the host's world produces it and broadcasts it.
//   - Client replay of 162: Script.execute(rebuilt message) with the hook passing it. Its actions run
//     locally (each player gets the cutscene / teleport / bathysphere mode). Actions in
//     StoryClientSkipActions (ActionChangeLevel: the host travels and gamesync brings everyone;
//     saves) are skipped on clients through a vtable slot-6 patch of the Action classes.
//   - Puppets (remote player bodies) never fire TriggerVolume/TriggerRadius on any copy.
//   - Story items (StoryShareItems, default Plasmid,Wrench): when a synced script reacts to
//     MessageReceivedInventory for such an item picked up by another player, the item is given to
//     the local player too (shared loot removed the pickup here).
//   - Kill switch [Coop] StorySync (host decides, 163); a client only blocks scripts once the host
//     said StorySync=1.
// Messages 160-175: 160 trigger fwd, 161 script fwd, 162 script replay, 163 policy, 164 host note.
#include "story.h"

#include <windows.h>
#include <MinHook.h>
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "config.h"
#include "engine.h"
#include "log.h"
#include "net.h"
#include "puppets.h"
#include "rep.h"
#include "scripthook.h"
#include "world.h"
#include "worldsync.h"
#include "guestkit.h"
#include "loadout.h"
#include "wire_policy.h"

namespace coop {
extern std::string g_hostQuest, g_hostQuestMap;
extern std::string g_questPending;
namespace {
// ---- constants -------------------------------------------------------------------------------------
enum : uint8_t {
    kMsgStoryTrigger = 160,  // client -> host: {kind, map, trigger path}
    kMsgStoryForward = 161,  // client -> host: {map, script path, message}
    kMsgStoryExec = 162,     // host -> clients: {seq, origin, map, script path, message}
    kMsgStoryPolicy = 163,   // host -> client: {enabled}
    kMsgStoryNote = 164,     // host -> client: {text} (why a forward was not run; log only)
    kMsgStoryQuest = 165,    // host -> clients: "map\nactive quest" (quest display sync)
};
enum : uint8_t { kTrVolEnter = 1, kTrVolLeave = 2, kTrRadEnter = 3, kTrRadExit = 4, kTrView = 5 };

constexpr uintptr_t kObjOuter = 0x1C;
constexpr uintptr_t kObjClass = 0x30;
constexpr uintptr_t kStructSuper = 0x40;
constexpr uintptr_t kFieldNext = 0x44;
constexpr uintptr_t kStructChildren = 0x5C;
constexpr uintptr_t kPropOffset = 0x74;

constexpr uintptr_t kRvaDispatch = 0x467750;     // UMessageDispatcher::Dispatch (re/m4 section 3)
constexpr uintptr_t kRvaSCO = 0x6EFDF0;          // StaticConstructObject (as called by Message.Allocate 0x466A70)
constexpr uintptr_t kRvaObjectStub = 0x7261C0;   // UObject::ProcessRemoteFunction (xor eax,eax; ret 0xC)
constexpr uintptr_t kRvaUObjectVtbl = 0x11A3EE8; // UObject vtable (RTTI); never patched
const uint8_t kDispatchPrologue[] = {0x55, 0x8B, 0xEC, 0x64, 0xA1, 0x00, 0x00, 0x00, 0x00, 0x6A, 0xFF, 0x68};
const uint8_t kScoPrologue[] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8, 0x51, 0x53, 0x56, 0x57};

// ---- settings ---------------------------------------------------------------------------------------
struct Settings {
    bool enabled = true;
    std::vector<std::string> localScriptClasses, localScripts, localMessages, clientSkipActions, shareItems, shareSkipScripts, snapActions,
        coopBlock;
    bool sceneSnap = true, forceMoveAny = true;
    int dedupMs = 2000;
    bool verbose = false;
} g_set;

std::vector<std::string> SplitList(const wchar_t* text) {
    std::vector<std::string> out;
    char buf[2048];
    WideCharToMultiByte(CP_UTF8, 0, text, -1, buf, sizeof(buf), nullptr, nullptr);
    std::string cur;
    for (const char* p = buf;; ++p) {
        if (*p == ',' || *p == 0) {
            while (!cur.empty() && cur.back() == ' ') cur.pop_back();
            size_t b = cur.find_first_not_of(' ');
            if (b != std::string::npos) out.push_back(cur.substr(b));
            cur.clear();
            if (!*p) break;
        } else {
            cur += *p;
        }
    }
    return out;
}

std::string JoinList(const std::vector<std::string>& v) {
    std::string s;
    for (auto& x : v) s += (s.empty() ? "" : ",") + x;
    return s;
}

constexpr const wchar_t* kDefaultLocalScripts =
    L"GathererSaved@MessagePlayerSavedGatherer,GathererKilled@MessagePlayerPacifiedGatherer,Present_*";

void LoadSettings() {
    const std::wstring ini = ConfigPath();
    wchar_t buf[2048];
    auto list = [&](const wchar_t* key, const wchar_t* def) {
        GetPrivateProfileStringW(L"Coop", key, def, buf, 2048, ini.c_str());
        return SplitList(buf);
    };
    g_set.enabled = GetPrivateProfileIntW(L"Coop", L"StorySync", 1, ini.c_str()) != 0;
    g_set.localScriptClasses = list(L"StoryLocalScriptClasses", L"TrainingScript");
    // Tenenbaum's gifts follow the rescuer (user 2026-12-25): the sister-choice and gift scripts run on the chooser's copy.
    g_set.localScripts = list(L"StoryLocalScripts", kDefaultLocalScripts);
    g_set.localMessages = list(L"StoryLocalMessages",
                               L"MessageSavegameRestored,MessageLevelStarted,MessagePlayerChangedMapUIRegion,MessagePlayerResurrected,"
                               L"MessagePlayerUsedAbility,MessagePlayerFiredWeapon,MessagePawnTookDamage,"
                               L"MessageZoneEntered,MessageZoneExited,MessagePressureChanged,MessageDeathPrevented");
    g_set.clientSkipActions = list(L"StoryClientSkipActions", L"ActionChangeLevel,ActionSaveGame,ActionAutoSave");
    // "*": every item whose pickup starts a synced story script (wrench, pistol, plasmids, keys...).
    g_set.shareItems = list(L"StoryShareItems", L"*,-Whiskey,-Beer,-Wine,-Booze,-Food,-Chips,-Cigarette,-Ammo,-Hypo,-Money,-EveHypo,-Medkit,-Health,-Ammunition,-Gin,-scotch,-IonicGelCan,-Gathererreward");
    // 2026-12-27 (user: world loot goes to the picker only, vending is personal, story grants go to everyone): scripts that
    // react to a pickup without being its story are no story grant. Logs: Event_PlasmidFound_ShorterAlarm (2-Fisheries hint
    // for a hidden tonic) gave every player the tonic; 4-Recreation's CohenIntercomOn reacts to every item (diaries, U-Invent
    // formulas, a Tenenbaum gift tonic, Gatherer's Garden buys); BloodAlcoholLevel to every drink; SupplyAmmo* to ammo.
    g_set.shareSkipScripts = list(L"StoryShareSkipScripts", L"Event_PlasmidFound_*,Event_TonicFound_*,CohenIntercomOn,BloodAlcoholLevel,SupplyAmmo*");
    // Actions that move "the player" relative to where it stands (the plasmid overdose walk to the
    // railing and its root-motion fall): on a client replay, the local player first goes to where
    // the host is, so the scene plays from the same spot (else the guest walks/falls out of the world).
    g_set.snapActions = list(L"StoryClientSnapActions", L"ActionForcePlayerMove");
    g_set.forceMoveAny = GetPrivateProfileIntW(L"Coop", L"StoryForceMoveAnyDistance", 1, ini.c_str()) != 0;
    g_set.sceneSnap = GetPrivateProfileIntW(L"Coop", L"StorySceneSnap", 1, ini.c_str()) != 0;
    g_set.dedupMs = GetPrivateProfileIntW(L"Coop", L"StoryDedupMs", 2000, ini.c_str());
    g_set.coopBlock = list(L"StoryCoopBlockScripts", L"SealEntrance,CloseGateScript");
    g_set.verbose = GetPrivateProfileIntW(L"Coop", L"StoryLog", 0, ini.c_str()) != 0;
    Log("story: settings StorySync=%d LocalScriptClasses=%s LocalScripts=%s LocalMessages=%s ClientSkipActions=%s "
        "ShareItems=%s ShareSkipScripts=%s DedupMs=%d Log=%d",
        g_set.enabled, JoinList(g_set.localScriptClasses).c_str(), JoinList(g_set.localScripts).c_str(),
        JoinList(g_set.localMessages).c_str(), JoinList(g_set.clientSkipActions).c_str(),
        JoinList(g_set.shareItems).c_str(), JoinList(g_set.shareSkipScripts).c_str(), g_set.dedupMs, g_set.verbose);
}

// ---- state -----------------------------------------------------------------------------------------
DWORD g_gameThread = 0;
uint64_t g_frame = 0;
int g_hostPolicy = -1;               // client: -1 not heard, 0/1
std::set<uint8_t> g_policySentTo;    // host
LocalPlayer g_lp;                    // refreshed every frame
std::string g_map;
bool g_setupDone = false;
uint64_t g_setupDueMs = 0;
bool g_dispatchHooked = false, g_dispatchFailed = false;

struct DispFrame { void* actor; void* msg; };
DispFrame g_dstack[16];
int g_ddepth = 0;

// Use record (DispatchOnUsedEvents, real local uses only).
void* g_useObj = nullptr;
uint64_t g_useFrame = ~0ull;

int g_replaying = 0;       // client: inside a replay of a host broadcast
int g_forwardDepth = 0;    // host: running a client's forward
uint8_t g_origin = 0;      // host: player whose action caused the current run
std::map<void*, uint8_t> g_scriptOrigin;  // script -> the player whose action caused its last run (host) / replay (client)
int g_granting = 0;        // giving a shared story item (its own inventory message is not a story event)
uint32_t g_seq = 0;

std::map<void*, uint64_t> g_localRunning;  // script -> start ms (Local runs; their chain is Local too)
std::map<std::string, uint64_t> g_hostLastExec;  // host: script path|msg class -> ms
// host: script path|msg class -> ms of a run forwarded by a player (2026-12-25, guest-led 1-Medical: the guest's
// MedicalGate switch and its Incinerate on IceBlockage each ran twice on the host: the forward, then 36 ms later the
// host's own ReactiveActor reacting to the replayed use / damage; MeltedIce spawned GurneyMan twice).
std::map<std::string, uint64_t> g_hostFwdExec;
std::map<std::string, uint64_t> g_fwdSent;       // client: forward key -> ms
std::map<std::string, uint64_t> g_trigSeen;      // host: player|kind|path -> ms
std::map<void*, uint64_t> g_grantedAt;           // item class -> ms
std::vector<std::pair<void*, int>> g_grantQueue;  // (item class, amount)

struct Counters {
    unsigned hostExec = 0, broadcast = 0, replayed = 0, replayFailed = 0, clientBlocked = 0, forwarded = 0,
             trigForwarded = 0, fwdRun = 0, fwdRefused = 0, local = 0, puppetBlocked = 0, actionsSkipped = 0,
             granted = 0;
} g_cnt;
unsigned g_dropLogged = 0;
std::deque<std::string> g_recent;

std::unordered_map<void*, int8_t> g_actClassSkip;  // Action UClass -> skip on client replays
std::unordered_map<void*, int8_t> g_actClassSnap;  // Action UClass -> move to the host first
std::unordered_map<void*, int8_t> g_actClassEnd;   // Action UClass -> is ActionEndGame
bool g_endGame = false;                            // ActionEndGame ran on this map (ending movie + credits)
std::set<void*> g_actExecFuncs;                    // execute / latentExecute UFunctions of Action classes
std::set<uintptr_t> g_patchedVtables, g_seenVtables;
int g_parentScriptOff = -2;
bool g_actionSkipOn = false;

std::map<std::string, void*> g_classCache;

uint64_t NowMs() { return GetTickCount64(); }

void Note(const char* fmt, ...) {
    char buf[900];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    Log("story: %s", buf);
    g_recent.push_back(buf);
    while (g_recent.size() > 30) g_recent.pop_front();
}

bool IsClient() { return !IsHost() && IsNetActive(); }
bool Active() {
    if (!IsNetActive() || !g_set.enabled || !g_dispatchHooked) return false;
    return IsHost() ? true : g_hostPolicy == 1;
}

std::string Narrow(const wchar_t* w, int maxChars) {
    char buf[1024];
    int n = WideCharToMultiByte(CP_UTF8, 0, w, maxChars, buf, sizeof(buf) - 1, nullptr, nullptr);
    if (n < 0) n = 0;
    buf[n] = 0;
    return buf;
}
std::wstring Widen(const std::string& s) {
    wchar_t buf[1024];
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, buf, 1024);
    return n > 0 ? std::wstring(buf) : std::wstring();
}

// ---- SEH helpers (POD only) ------------------------------------------------------------------------
bool SafeCopy(void* dst, const void* src, size_t n) {
    if (reinterpret_cast<uintptr_t>(src) < 0x10000) return false;
    __try {
        memcpy(dst, src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool SafeWrite(void* dst, const void* src, size_t n) {
    if (reinterpret_cast<uintptr_t>(dst) < 0x10000) return false;
    __try {
        memcpy(dst, src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
int ReadInt(const void* obj, const char* prop, int def) {
    const int off = obj ? FindPropertyOffset(obj, prop) : -1;
    int32_t v = def;
    if (off < 0 || !SafeCopy(&v, reinterpret_cast<const uint8_t*>(obj) + off, 4)) return def;
    return v;
}
// FString {Data, Num, Max} at obj+off -> UTF-8 (at most 400 chars).
std::string ReadFString(const void* addr) {
    struct { wchar_t* data; int32_t num, max; } s{};
    if (!SafeCopy(&s, addr, sizeof(s)) || !s.data || s.num <= 1 || s.num > 4096) return std::string();
    wchar_t buf[401];
    int n = s.num - 1 > 400 ? 400 : s.num - 1;
    if (!SafeCopy(buf, s.data, n * sizeof(wchar_t))) return std::string();
    buf[n] = 0;
    return Narrow(buf, -1);
}

void DeleteMessageObj(void* msg) {
    if (!msg) return;
    __try {
        void** vt = *reinterpret_cast<void***>(msg);
        reinterpret_cast<void(__thiscall*)(void*, int)>(vt[0])(msg, 1);  // what Dispatch/deleteMessage do
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// FOutputDevice for StaticConstructObject errors (the engine's vtable layout, see engine.cpp).
struct QuietOutputDevice {
    virtual ~QuietOutputDevice() = default;
    virtual void Serialize(const wchar_t* text, int /*eventName*/) {
        if (text) Log("story: engine> %s", Narrow(text, -1).c_str());
    }
    virtual void Flush() {}
    virtual void TearDown() {}
    virtual int Unknown4(void*, void*) { return 0; }
};
QuietOutputDevice g_quietOut;

using SCO_t = void*(__cdecl*)(void* cls, void* outer, int32_t nameIndex, int32_t nameNumber, uint32_t flags,
                               uint32_t unk, void* tmpl, void* err, uint32_t unk2, uint32_t unk3);
void* CallSCO(SCO_t fn, void* cls, void* outer) {
    __try {
        return fn(cls, outer, 0, 0, 0x8000000, 0, nullptr, &g_quietOut, 0, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// ---- dispatcher hook --------------------------------------------------------------------------------
using Dispatch_t = int(__thiscall*)(void* self, void* actor, void* msg);
Dispatch_t g_origDispatch = nullptr;

int __fastcall DispatchHook(void* self, void* /*edx*/, void* actor, void* msg) {
    if (GetCurrentThreadId() != g_gameThread) return g_origDispatch(self, actor, msg);
    const int d = g_ddepth;
    if (d < 16) g_dstack[d] = DispFrame{actor, msg};
    g_ddepth = d + 1;
    const int r = g_origDispatch(self, actor, msg);
    g_ddepth = d;
    return r;
}

void InstallDispatchHook() {
    if (g_dispatchHooked || g_dispatchFailed) return;
    g_dispatchFailed = true;
    uint8_t* target = reinterpret_cast<uint8_t*>(ExeBase() + kRvaDispatch);
    uint8_t got[sizeof(kDispatchPrologue)] = {};
    if (!SafeCopy(got, target, sizeof(got)) || memcmp(got, kDispatchPrologue, sizeof(got)) != 0) {
        Log("story: UMessageDispatcher::Dispatch prologue mismatch at %p; story sync OFF", target);
        return;
    }
    MH_STATUS st = MH_Initialize();
    if ((st == MH_OK || st == MH_ERROR_ALREADY_INITIALIZED) &&
        MH_CreateHook(target, reinterpret_cast<void*>(&DispatchHook), reinterpret_cast<void**>(&g_origDispatch)) == MH_OK &&
        MH_EnableHook(target) == MH_OK) {
        g_dispatchHooked = true;
        g_dispatchFailed = false;
        Log("story: hooked UMessageDispatcher::Dispatch %p", target);
    } else {
        g_origDispatch = nullptr;
        Log("story: could not hook UMessageDispatcher::Dispatch; story sync OFF");
    }
}

void* DispatcherOf(void* msg) {
    for (int i = (g_ddepth < 16 ? g_ddepth : 16) - 1; i >= 0; --i)
        if (g_dstack[i].msg == msg) return g_dstack[i].actor;
    return nullptr;
}

// ---- classes / names --------------------------------------------------------------------------------
void* ClassOf(const void* obj) { return ReadPtr(obj, kObjClass); }

void* CachedClass(const std::string& name) {
    auto it = g_classCache.find(name);
    if (it != g_classCache.end() && it->second && ObjectName(it->second) == name) return it->second;
    void* c = FindLoadedClass(name.c_str());
    if (!c) CapMap(g_classCache, 4096);  // class names come from the wire
    g_classCache[name] = c;
    return c;
}

bool ClassInList(const void* cls, const std::vector<std::string>& list) {
    // A list entry matches a class in the hierarchy, or a part of the class's own name: the wrench is
    // WrenchPickupItem (no class called "Wrench" in its hierarchy).
    std::string own = ObjectName(cls);
    for (auto& c : own) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    for (auto& n : list) {
        if (ClassDerives(cls, n.c_str())) return true;
        std::string l = n;
        for (auto& c : l) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (!l.empty() && own.find(l) != std::string::npos) return true;
    }
    return false;
}

std::string LabelOf(const void* a) {
    std::string l = GetNameProp(a, "Label");
    return l.empty() ? "-" : l;
}

// ---- message <-> wire ---------------------------------------------------------------------------------
struct WireProp {
    std::string name;
    char type;  // n name, i int, f float, b byte, B bool, o object, c class, s string
    std::string val;
};
struct WireMsg {
    std::string cls;
    std::vector<WireProp> props;
};

bool ReadMessage(void* msg, WireMsg& out) {
    void* cls = ClassOf(msg);
    if (!cls) return false;
    out.cls = ObjectName(cls);
    out.props.clear();
    for (void* s = cls; s; s = ReadPtr(s, kStructSuper)) {
        const std::string sn = ObjectName(s);
        if (sn == "Message" || sn == "Object") break;
        int guard = 0;
        for (void* f = ReadPtr(s, kStructChildren); f && guard < 200; f = ReadPtr(f, kFieldNext), ++guard) {
            const std::string pc = ClassName(f);
            if (pc.size() < 8 || pc.compare(pc.size() - 8, 8, "Property") != 0) continue;
            uint32_t offU = 0;
            if (!SafeReadU32(reinterpret_cast<uint8_t*>(f) + kPropOffset, offU) || offU < 0x28 || offU > 0x1000) continue;
            const uint8_t* a = reinterpret_cast<uint8_t*>(msg) + offU;
            WireProp p;
            p.name = ObjectName(f);
            char tmp[64];
            if (pc == "NameProperty") {
                FNameValue n;
                if (!SafeCopy(&n, a, 8)) continue;
                p.type = 'n';
                p.val = NameEntryText(n) + "#" + std::to_string(n.number);
            } else if (pc == "IntProperty") {
                int32_t v = 0;
                if (!SafeCopy(&v, a, 4)) continue;
                p.type = 'i';
                p.val = std::to_string(v);
            } else if (pc == "FloatProperty") {
                float v = 0;
                if (!SafeCopy(&v, a, 4)) continue;
                snprintf(tmp, sizeof(tmp), "%.6g", v);
                p.type = 'f';
                p.val = tmp;
            } else if (pc == "ByteProperty") {
                uint8_t v = 0;
                if (!SafeCopy(&v, a, 1)) continue;
                p.type = 'b';
                p.val = std::to_string(v);
            } else if (pc == "BoolProperty") {
                const int v = GetBoolProp(msg, p.name.c_str());
                if (v < 0) continue;
                p.type = 'B';
                p.val = v ? "1" : "0";
            } else if (pc == "ClassProperty") {
                void* v = ReadPtr(a, 0);
                p.type = 'c';
                p.val = v ? ObjectName(v) : "None";
            } else if (pc == "ObjectProperty") {
                void* v = ReadPtr(a, 0);
                p.type = 'o';
                if (!v) p.val = "None";
                else if (v == g_lp.pawn) p.val = "@pawn";
                else if (v == g_lp.controller) p.val = "@pc";
                else p.val = ObjectPath(v);
            } else if (pc == "StrProperty") {
                p.type = 's';
                p.val = ReadFString(a);
            } else {
                continue;  // arrays, structs, delegates: not used by messages
            }
            out.props.push_back(p);
        }
    }
    return true;
}

std::string Describe(const WireMsg& m) {
    std::string s = m.cls + " {";
    for (size_t i = 0; i < m.props.size(); ++i) {
        std::string v = m.props[i].val;
        if (m.props[i].type == 'n' && v.size() > 2 && v.compare(v.size() - 2, 2, "#0") == 0) v.resize(v.size() - 2);
        s += (i ? ", " : "") + m.props[i].name + "=" + v;
    }
    return s + "}";
}

void WriteMsg(ByteWriter& w, const WireMsg& m) {
    w.str(m.cls);
    const size_t n = m.props.size() > 24 ? 24 : m.props.size();
    w.u8(static_cast<uint8_t>(n));
    for (size_t i = 0; i < n; ++i) {
        w.str(m.props[i].name);
        w.u8(static_cast<uint8_t>(m.props[i].type));
        w.str(m.props[i].val.size() > 200 ? m.props[i].val.substr(0, 200) : m.props[i].val);
    }
}
bool ReadMsg(ByteReader& r, WireMsg& m) {
    m.cls = r.str();
    const int n = r.u8();
    m.props.clear();
    for (int i = 0; i < n && r.ok; ++i) {
        WireProp p;
        p.name = r.str();
        p.type = static_cast<char>(r.u8());
        p.val = r.str();
        m.props.push_back(p);
    }
    return r.ok && !m.cls.empty();
}

bool SetPropText(void* obj, const std::string& name, const std::string& value) {
    if (FunctionParmsSize(obj, L"SetPropertyText") != 24) return false;
    std::wstring n = Widen(name), v = Widen(value);
    struct FStr { const wchar_t* d; int32_t num, max; };
    struct { FStr name, value; } parms{{n.c_str(), static_cast<int32_t>(n.size() + 1), static_cast<int32_t>(n.size() + 1)},
                                       {v.c_str(), static_cast<int32_t>(v.size() + 1), static_cast<int32_t>(v.size() + 1)}};
    return CallFunction(obj, L"SetPropertyText", &parms, sizeof(parms));
}

// ---- wire property checks (security, 2026-12-27) ------------------------------------------------------------------
// A forwarded (guest -> host) or replayed (host -> guest) message is rebuilt from wire text. Before, the wire type
// letter was trusted: an 'i' could write an int into an ObjectProperty (a pointer the script then follows) and 'n'
// wrote 8 bytes into any field. Now each wire property must name a real property of the message class (the same
// walk ReadMessage does, so only fields ReadMessage can send), of the class its letter stands for, and an object or
// class value must be of the property's PropertyClass / MetaClass.
struct MsgProp {
    void* prop = nullptr;
    std::string cls;  // "IntProperty", ...
    uint32_t off = 0;
};
bool FindMsgProp(void* msgCls, const std::string& name, MsgProp& out) {
    int depth = 0;
    for (void* s = msgCls; s && depth < 32; s = ReadPtr(s, kStructSuper), ++depth) {
        const std::string sn = ObjectName(s);
        if (sn == "Message" || sn == "Object") break;
        int guard = 0;
        for (void* f = ReadPtr(s, kStructChildren); f && guard < 200; f = ReadPtr(f, kFieldNext), ++guard) {
            if (ObjectName(f) != name) continue;
            const std::string pc = ClassName(f);
            if (pc.size() < 8 || pc.compare(pc.size() - 8, 8, "Property") != 0) continue;
            uint32_t offU = 0;
            if (!SafeReadU32(reinterpret_cast<uint8_t*>(f) + kPropOffset, offU) || offU < 0x28 || offU > 0x1000) return false;
            out.prop = f;
            out.cls = pc;
            out.off = offU;
            return true;
        }
    }
    return false;
}
const char* PropClassForWireType(char t) {
    switch (t) {
        case 'n': return "NameProperty";
        case 'i': return "IntProperty";
        case 'f': return "FloatProperty";
        case 'b': return "ByteProperty";
        case 'B': return "BoolProperty";
        case 'c': return "ClassProperty";
        case 'o': return "ObjectProperty";
        case 's': return "StrProperty";
        default: return nullptr;
    }
}
// UObjectProperty::PropertyClass and UClassProperty::MetaClass offsets, found once from Pawn.Owner (Actor),
// Pawn.Controller (Controller) and Pawn.ControllerClass (class<Controller>). 0 = not yet, -1 = not found.
int g_propClassOff = 0, g_metaClassOff = 0;
int ScanForClass(void* prop, void* cls, int from, int to) {
    if (!prop || !cls) return -1;
    for (int o = from; o <= to; o += 4)
        if (ReadPtr(prop, o) == cls) return o;
    return -1;
}
void CalibratePropClassOffsets() {
    if (g_propClassOff && g_metaClassOff) return;
    void* pawn = g_lp.pawn;
    if (!pawn) return;  // retried with the next message
    void* actor = CachedClass("Actor");
    void* controller = CachedClass("Controller");
    const int a = ScanForClass(FindPropertyObject(pawn, "Owner"), actor, 0x78, 0xC0);
    const int b = ScanForClass(FindPropertyObject(pawn, "Controller"), controller, 0x78, 0xC0);
    g_propClassOff = (a > 0 && a == b) ? a : -1;
    if (g_propClassOff > 0) {
        // Pawn.ControllerClass is class<AIController> (UE2); Controller as a fallback.
        void* cp = FindPropertyObject(pawn, "ControllerClass");
        int c = ScanForClass(cp, CachedClass("AIController"), g_propClassOff + 4, 0xC4);
        if (c < 0) c = ScanForClass(cp, controller, g_propClassOff + 4, 0xC4);
        g_metaClassOff = c > 0 ? c : -1;
    } else {
        g_metaClassOff = -1;
    }
    Log("story: wire checks: PropertyClass offset %#x, MetaClass offset %#x%s", g_propClassOff, g_metaClassOff,
        g_propClassOff < 0 ? " (not found: object properties of rebuilt messages stay None)" : "");
}
// The property's PropertyClass (ObjectProperty) or MetaClass (ClassProperty) name, or "" if unknown.
std::string PropRefClassName(const MsgProp& mp) {
    CalibratePropClassOffsets();
    const int off = mp.cls == "ClassProperty" ? g_metaClassOff : g_propClassOff;
    if (off <= 0) return {};
    void* c = ReadPtr(mp.prop, off);
    return c ? ObjectName(c) : std::string();
}
// Message classes are plain names (letters, digits, '_'), as are property names.
bool PlainIdent(const std::string& s) {
    if (s.empty() || s.size() > 64) return false;
    for (char c : s)
        if (!(isalnum(static_cast<unsigned char>(c)) || c == '_')) return false;
    return true;
}

// Builds a live message of the wire class with the wire properties. "@pawn"/"@pc" become the local
// player. outer: the script's outer (as Message.Allocate(script) does). Caller deletes it.
void* BuildMessage(const WireMsg& m, void* outer, std::string& problems) {
    static SCO_t sco = nullptr;
    static int scoState = 0;  // 0 untested, 1 ok, -1 bad
    if (scoState == 0) {
        uint8_t got[sizeof(kScoPrologue)] = {};
        uint8_t* fn = reinterpret_cast<uint8_t*>(ExeBase() + kRvaSCO);
        scoState = SafeCopy(got, fn, sizeof(got)) && memcmp(got, kScoPrologue, sizeof(got)) == 0 ? 1 : -1;
        if (scoState == 1) sco = reinterpret_cast<SCO_t>(fn);
        else Log("story: StaticConstructObject prologue mismatch at %p; cannot rebuild messages", fn);
    }
    if (scoState != 1) {
        problems = "no StaticConstructObject";
        return nullptr;
    }
    if (!PlainIdent(m.cls) || m.props.size() > 24) {
        problems = "bad message class name or too many properties";
        return nullptr;
    }
    void* cls = CachedClass(m.cls);
    if (!cls || !ClassDerives(cls, "Message") || ClassIsAbstract(cls) == 1) {
        problems = "message class " + m.cls + " not loaded/usable";
        return nullptr;
    }
    void* msg = CallSCO(sco, cls, outer);
    if (!msg || ClassOf(msg) != cls) {
        problems = "construct failed";
        return nullptr;
    }
    for (const WireProp& p : m.props) {
        MsgProp mp;
        const char* want = PropClassForWireType(p.type);
        if (!PlainIdent(p.name) || !want || !FindMsgProp(cls, p.name, mp)) {
            problems += " ?" + p.name;
            continue;
        }
        if (mp.cls != want) {
            problems += " !" + p.name + "(type)";
            continue;
        }
        uint8_t* a = reinterpret_cast<uint8_t*>(msg) + mp.off;
        bool ok = true;
        switch (p.type) {
            case 'n': {
                const size_t h = p.val.rfind('#');
                const std::string text = h == std::string::npos ? p.val : p.val.substr(0, h);
                const int num = h == std::string::npos ? 0 : atoi(p.val.c_str() + h + 1);
                FNameValue n{};
                if (!text.empty() && text != "None") {
                    std::wstring wt = Widen(text);
                    if (!LookupName(wt.c_str(), n) || NameEntryText(n) != text) {
                        ok = SetPropText(msg, p.name, num ? text + "_" + std::to_string(num - 1) : text);
                        break;
                    }
                    n.number = num;
                }
                ok = SafeWrite(a, &n, 8);
                break;
            }
            case 'i': {
                int32_t v = atoi(p.val.c_str());
                ok = SafeWrite(a, &v, 4);
                break;
            }
            case 'f': {
                float v = static_cast<float>(atof(p.val.c_str()));
                ok = SafeWrite(a, &v, 4);
                break;
            }
            case 'b': {
                uint8_t v = static_cast<uint8_t>(atoi(p.val.c_str()));
                ok = SafeWrite(a, &v, 1);
                break;
            }
            case 'B': ok = SetBoolProp(msg, p.name.c_str(), p.val == "1"); break;
            case 'c': {
                void* v = nullptr;
                if (p.val != "None") {
                    const std::string meta = PropRefClassName(mp);
                    v = PlainIdent(p.val) ? CachedClass(p.val) : nullptr;
                    if (v && (meta.empty() || !ClassDerives(v, meta.c_str()))) v = nullptr;  // not a class<meta>
                }
                ok = v || p.val == "None";
                SafeWrite(a, &v, 4);
                break;
            }
            case 'o': {
                void* v = nullptr;
                if (p.val == "@pawn") v = g_lp.pawn;
                else if (p.val == "@pc") v = g_lp.controller;
                else if (p.val != "None") v = ResolvePath(p.val);
                if (v) {
                    const std::string refCls = PropRefClassName(mp);
                    if (refCls.empty() || !ClassDerives(ClassOf(v), refCls.c_str())) v = nullptr;  // wrong class: None
                }
                ok = v || p.val == "None";
                SafeWrite(a, &v, 4);
                break;
            }
            case 's': ok = SetPropText(msg, p.name, p.val); break;
            default: ok = false;
        }
        if (!ok) problems += " !" + p.name;
    }
    return msg;
}

// ---- classification ----------------------------------------------------------------------------------
enum class Kind { Local, Synced };

bool TriggerRepeatable(void* disp, void* msgCls) {
    if (IsA(disp, "TriggerVolume")) return GetBoolProp(disp, "TriggerOnlyOnce") != 1;
    if (IsA(disp, "TriggerRadius")) {
        const bool exit = ObjectName(msgCls).find("Exit") != std::string::npos;
        return ReadInt(disp, exit ? "MaxExitCount" : "MaxEnterCount", -1) < 0;
    }
    return false;
}

// StoryLocalScripts entry matching a script, or nullptr. Entry: "Label", "Prefix*" or "Label@MessageClass" (only when
// that message class starts it). 2026-12-25 (user: Little Sister rewards go to the chooser only): Tenenbaum's gift
// scripts run on the chooser's copy alone (GathererSaved@MessagePlayerSavedGatherer, Present_*). The 1-Medical intro
// (Gatherer_Saved) and 7-Gauntlet's escort GathererSaved (MessagePlayerCollectedGatherer) stay synced.
const char* LocalScriptEntry(const std::string& label, const std::string& name, const std::string& msgCls) {
    for (auto& n : g_set.localScripts) {
        std::string pat = n, needMsg;
        const size_t at = pat.find('@');
        if (at != std::string::npos) needMsg = pat.substr(at + 1), pat.resize(at);
        if (pat.empty()) continue;
        bool hit;
        if (pat.back() == '*') {
            const size_t k = pat.size() - 1;
            hit = (label.size() >= k && _strnicmp(label.c_str(), pat.c_str(), k) == 0) ||
                  (name.size() >= k && _strnicmp(name.c_str(), pat.c_str(), k) == 0);
        } else {
            hit = _stricmp(pat.c_str(), label.c_str()) == 0 || _stricmp(pat.c_str(), name.c_str()) == 0;
        }
        if (hit && !needMsg.empty()) hit = _stricmp(msgCls.c_str(), needMsg.c_str()) == 0;
        if (hit) return n.c_str();
    }
    return nullptr;
}

// A Local run, or a script named in StoryLocalScripts by label (a child started by ActionExecuteScript never passes
// execute, so Present_Creation under GathererSaved was not in g_localRunning and its courier's ActionSetAIState was skipped).
bool LocalRun(void* script) {
    // Entries with "@MessageClass" never match an empty message class: only plain labels / prefixes count here.
    return g_localRunning.count(script) || LocalScriptEntry(LabelOf(script), ObjectName(script), std::string()) != nullptr;
}

Kind Classify(void* script, void* msg, void* disp, std::string& why) {
    void* scls = ClassOf(script);
    if (ClassInList(scls, g_set.localScriptClasses)) {
        why = "local script class " + ObjectName(scls);
        return Kind::Local;
    }
    void* mcls = ClassOf(msg);
    if (const char* n = LocalScriptEntry(LabelOf(script), ObjectName(script), mcls ? ObjectName(mcls) : std::string())) {
        why = std::string("local script ") + n;
        return Kind::Local;
    }
    if (ClassInList(mcls, g_set.localMessages)) {
        why = "local message " + ObjectName(mcls);
        return Kind::Local;
    }
    if (disp) {
        if ((IsA(disp, "TriggerVolume") || IsA(disp, "TriggerRadius")) && TriggerRepeatable(disp, mcls)) {
            why = "repeatable trigger " + ObjectName(disp) + " (" + LabelOf(disp) + ")";
            return Kind::Local;
        }
        if (IsA(disp, "Script") && g_localRunning.count(disp)) {
            why = "chained from local script " + LabelOf(disp);
            return Kind::Local;
        }
    }
    return Kind::Synced;
}

// ---- story items -----------------------------------------------------------------------------------
bool ShareSkipScript(void* script) {
    if (!script) return false;
    const std::string label = LabelOf(script), name = ObjectName(script);
    for (auto& pat : g_set.shareSkipScripts) {
        if (pat.empty()) continue;
        if (pat.back() == '*') {
            const size_t k = pat.size() - 1;
            if ((label.size() >= k && _strnicmp(label.c_str(), pat.c_str(), k) == 0) ||
                (name.size() >= k && _strnicmp(name.c_str(), pat.c_str(), k) == 0))
                return true;
        } else if (_stricmp(pat.c_str(), label.c_str()) == 0 || _stricmp(pat.c_str(), name.c_str()) == 0) {
            return true;
        }
    }
    return false;
}
void MaybeQueueGrant(void* msg, uint8_t origin, const char* where, void* script) {
    if (g_set.shareItems.empty() || origin == LocalPlayerId() || LootIsPersonal() || !msg) return;
    // 2026-12-27 (live, 1-Medical): the Telekinesis pickup (TKPlasmid) starts no script on MessageReceivedInventory; its
    // story script GotTelekinesis (the TunnelCollapse debris) reacts to MessagePlayerEquippedPlasmid, so the others never
    // got it. An equip of a story-kit plasmid (guestkit.h: Electro Bolt, Incinerate, Telekinesis) that a story script
    // reacts to gives that plasmid to every player too.
    if (IsA(msg, "MessagePlayerEquippedPlasmid")) {
        if (ShareSkipScript(script)) return;
        std::string pl = GetNameProp(msg, "Plasmid");
        if (pl.empty() || pl == "None")
            if (void* o = GetObjectProp(msg, "Plasmid")) pl = ObjectName(o);
        const std::string base = pl.substr(0, pl.find_first_of("_#"));
        if (base.empty() || !IsStoryKitPlasmid(base)) return;
        std::string family = base;
        for (const char* up : {"Three", "Two"})
            if (family.size() > strlen(up) && family.compare(family.size() - strlen(up), strlen(up), up) == 0) family.resize(family.size() - strlen(up));
        void* cls = FindLoadedClass(family.c_str());
        if (!cls) {
            Note("%s: player %u equipped story plasmid %s: class %s not loaded here", where, origin, pl.c_str(), family.c_str());
            return;
        }
        const uint64_t now = NowMs();
        auto it = g_grantedAt.find(cls);
        if (it != g_grantedAt.end() && now - it->second < 30000) return;  // equips repeat (slot changes): one grant
        g_grantedAt[cls] = now;
        g_grantQueue.push_back({cls, 1});
        Note("%s: player %u equipped story plasmid %s (%s) -> giving it to the local player too", where, origin, family.c_str(),
             script ? LabelOf(script).c_str() : "?");
        return;
    }
    if (!IsA(msg, "MessageReceivedInventory")) return;
    void* item = GetObjectProp(msg, "ActualClass");
    if (!item) return;
    if (ShareSkipScript(script)) {
        static std::set<std::string> said;
        const std::string key = LabelOf(script) + "|" + ObjectName(item);
        if (said.insert(key).second)
            Note("%s: player %u got %s; %s (%s) is no story grant: it stays that player's", where, origin, ObjectName(item).c_str(),
                 ObjectName(script).c_str(), LabelOf(script).c_str());
        return;
    }
    std::vector<std::string> want, skip;
    for (auto& e : g_set.shareItems) (e.size() > 1 && e[0] == '-' ? skip : want).push_back(e[0] == '-' ? e.substr(1) : e);
    const bool any = std::find(want.begin(), want.end(), "*") != want.end();
    if (ClassInList(item, skip) || (!any && !ClassInList(item, want))) return;
    const uint64_t now = NowMs();
    auto it = g_grantedAt.find(item);
    // Several scripts can react to one pickup (one replay each, within a few ms): one grant. 2026-12-24 (5-Hephaestus):
    // the window was 30 s and dropped the 2nd of two R-34s picked up 1.8 s apart, so the guest could not finish the
    // EMP bomb (its quest stayed on InstallR34Wires). Separate pickups are a frame or more apart.
    if (it != g_grantedAt.end() && now - it->second < 500) return;
    g_grantedAt[item] = now;
    int amount = ReadInt(msg, "Amount", 1);
    if (amount < 1 || amount > 50) amount = 1;
    g_grantQueue.push_back({item, amount});
    Note("%s: player %u got story item %s -> giving it to the local player too", where, origin, ObjectName(item).c_str());
}

void GrantItem(void* itemCls, int amount) {
    if (!g_lp.pawn) {
        Note("grant %s: no local pawn", ObjectName(itemCls).c_str());
        return;
    }
    // ShockPlayer.GiveItemClass(int Amount, class<Item> ItemClass): the game's own "give" path.
    if (FunctionParmsSize(g_lp.pawn, L"GiveItemClass") == 8) {
        uint8_t gp[8] = {};
        int32_t n = amount;
        memcpy(gp, &n, 4);
        memcpy(gp + 4, &itemCls, 4);
        ++g_granting;
        const bool ok = CallFunction(g_lp.pawn, L"GiveItemClass", gp, sizeof(gp));
        --g_granting;
        ++g_cnt.granted;
        Note("gave story item %s x%d to the local player via GiveItemClass (%s)", ObjectName(itemCls).c_str(), amount,
             ok ? "ok" : "failed");
        if (ok) return;
    }
    void* proto = nullptr;
    for (void* o : ScanObjectsOfClass("ItemStack", 64))
        if (ClassName(o) == "ItemStack") {
            proto = o;
            break;
        }
    if (!proto || FunctionParmsSize(proto, L"Allocate") != 0x20) {
        Note("grant %s: no ItemStack to allocate from", ObjectName(itemCls).c_str());
        return;
    }
    uint8_t parms[0x20] = {};
    *reinterpret_cast<void**>(parms) = g_lp.pawn;
    if (!CallFunction(proto, L"Allocate", parms, sizeof(parms))) {
        Note("grant %s: ItemStack.Allocate failed", ObjectName(itemCls).c_str());
        return;
    }
    void* st = *reinterpret_cast<void**>(parms + 0x1C);
    if (!st || !IsA(st, "ItemStack")) {
        Note("grant %s: Allocate returned %s", ObjectName(itemCls).c_str(), st ? ClassName(st).c_str() : "null");
        return;
    }
    uint8_t* s = reinterpret_cast<uint8_t*>(st);
    SafeWrite(s + 0x50, &itemCls, 4);   // ItemStack.ItemClass (re/m4 confirmed)
    int32_t n = amount;
    SafeWrite(s + 0x54, &n, 4);         // ItemStack.StackSize
    if (FindFunctionObject(st, L"AddRef")) CallFunction(st, L"AddRef");
    uint8_t ap[16] = {};
    *reinterpret_cast<void**>(ap) = st;
    const int ps = FunctionParmsSize(g_lp.pawn, L"AddStackToInventory");
    bool ok = false;
    if (ps > 0 && ps <= 16) {
        ++g_granting;
        ok = CallFunction(g_lp.pawn, L"AddStackToInventory", ap, sizeof(ap)) && *reinterpret_cast<uint32_t*>(ap + 4);
        --g_granting;
    }
    if (FindFunctionObject(st, L"Release")) CallFunction(st, L"Release");
    ++g_cnt.granted;
    Note("gave story item %s x%d to the local player (%s)", ObjectName(itemCls).c_str(), amount, ok ? "ok" : "refused");
}

// ---- host side ------------------------------------------------------------------------------------------
uint64_t g_escortArmMs = 0;     // a level (re)load: watch for an escort that lost its running goal
uint64_t g_ventExitExecMs = 0;  // last host run of a MessageGathererExitedVent script (not our repairs)
bool g_escortRepairing = false;
std::string g_lastEscortPart;   // label of the last escort part (EscortPart*) the host ran, kept over travels
void QueueSpawnChecks(void* script);
std::map<std::string, WireMsg> g_lastWire;  // script path -> the message of its last synced run (!story rerun)

void HostBroadcast(void* script, void* msg) {
    WireMsg wm;
    if (!ReadMessage(msg, wm)) return;
    g_lastWire[ObjectPath(script)] = wm;
    if (g_scriptOrigin.size() > 4000) g_scriptOrigin.clear();
    g_scriptOrigin[script] = g_origin;
    if (wm.cls == "MessageGathererExitedVent" && !g_escortRepairing) g_ventExitExecMs = NowMs();
    if (wm.cls == "MessageGathererExitedVent") {
        const std::string l = LabelOf(script);
        if (l.rfind("EscortPart", 0) == 0 && l.find("BackUp") == std::string::npos) g_lastEscortPart = l;
    }
    QueueSpawnChecks(script);
    ByteWriter w;
    const uint32_t seq = ++g_seq;
    w.i32(static_cast<int32_t>(seq));
    w.u8(g_origin);
    w.str(g_map);
    w.str(ObjectPath(script));
    WriteMsg(w, wm);
    if (w.b.size() > 1000) {
        Note("host exec #%u %s too large to send (%u bytes)", seq, ObjectPath(script).c_str(), static_cast<unsigned>(w.b.size()));
        return;
    }
    SendMsg(kMsgStoryExec, w.b.data(), w.b.size(), kToAll);
    ++g_cnt.broadcast;
    Note("host exec #%u %s (%s) msg %s origin %u -> broadcast", seq, ObjectPath(script).c_str(), LabelOf(script).c_str(),
         Describe(wm).c_str(), g_origin);
}

void SendNote(uint8_t to, const std::string& text) {
    ByteWriter w;
    w.str(text);
    SendMsg(kMsgStoryNote, w.b.data(), w.b.size(), to);
}

// ---- Script.execute hook --------------------------------------------------------------------------------
// ---- shift 14: per-level audit and "seal behind the player" deferral -----------------------------------
// User (6-Resi 21:44:57): CloseGateScript (TriggerRadius CloseGateTrigger -> ActionCloseDoor/ActionLockDoor on
// GathererDoorDouble1) locked the gate behind the leader with the bots on the other side (5-Ryan SealEntrance again).
// At each level setup every Script of the level is listed with its dispatchers and actions (coop_logs\audit_<map>_
// <host|client>.txt) and one summary line is logged. A script that closes or locks a door is a "seal". On the host,
// a seal started while a player is on the other side of its door (or, with no door found, over 800 uu from where it
// was triggered) is deferred and run once every player is past it (SYNC REPAIR lines).
constexpr uintptr_t kActLoc = 0x1D8;
FVector LocOf(const void* a) {
    FVector v{};
    if (a) SafeCopy(&v, reinterpret_cast<const uint8_t*>(a) + kActLoc, sizeof(v));
    return v;
}
float Dist3(const FVector& a, const FVector& b) {
    const float x = a.X - b.X, y = a.Y - b.Y, z = a.Z - b.Z;
    return sqrtf(x * x + y * y + z * z);
}
std::vector<void*> ObjArr(const void* o, const char* n) {
    std::vector<void*> v;
    const int off = o ? FindPropertyOffset(o, n) : -1;
    struct { uintptr_t data; int32_t num, max; } a{};
    if (off < 0 || !SafeCopy(&a, reinterpret_cast<const uint8_t*>(o) + off, sizeof(a)) || a.num < 0 || a.num > 4096 || (a.num && a.data < 0x10000))
        return v;
    for (int i = 0; i < a.num; ++i) {
        void* e = nullptr;
        if (SafeCopy(&e, reinterpret_cast<const void*>(a.data + i * 4), 4) && e) v.push_back(e);
    }
    return v;
}
std::string LowerS(std::string s) {
    for (auto& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}
bool HasCI(const std::string& s, const char* w) { return LowerS(s).find(LowerS(w)) != std::string::npos; }
std::vector<std::string> SplitLabelsS(const std::string& by) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : by + ",") {
        if (c == ',' || c == ';' || c == ' ') {
            if (!cur.empty()) out.push_back(LowerS(cur));
            cur.clear();
        } else {
            cur += c;
        }
    }
    return out;
}
struct SealInfo {
    std::vector<void*> doors;  // the door actors its close/lock actions name (may be empty)
};
std::map<void*, SealInfo> g_seals;  // script -> doors (this level)
struct Deferred {
    void* script = nullptr;
    WireMsg wm;
    FVector at{};  // where it was triggered (dispatcher, else the triggering player)
    FVector by{};  // where the triggering player stood
    bool hasBy = false;
    std::set<uint8_t> past;  // players seen past it once stay past (they walk on away from the door)
    void* volume = nullptr;  // a TriggerVolume dispatcher: a player is past once its own copy has entered it
    uint64_t since = 0, said = 0;
    uint8_t origin = 0;
    std::map<uint8_t, uint64_t> nearSince;  // players standing near the host (AllPast)
};
std::vector<Deferred> g_deferred;
int g_releasing = 0;
int g_echo = 0;  // shift 14: host repeating a client's pickup

// Door actors an action names: an object property that is a door, or a name property equal to a door's Label.
std::vector<void*> DoorsOfAction(void* act, const std::map<std::string, std::vector<void*>>& doorsByLabel) {
    std::vector<void*> out;
    WireMsg props;
    if (!ReadMessage(act, props)) return out;
    for (auto& p : props.props) {
        if (p.type == 'o' && p.val != "None") {
            void* o = ResolvePath(p.val);
            if (o && IsA(o, "ShockDoor")) out.push_back(o);
        } else if (p.type == 'n') {
            std::string v = LowerS(p.val.substr(0, p.val.find('#')));
            auto it = doorsByLabel.find(v);
            if (it != doorsByLabel.end()) out.insert(out.end(), it->second.begin(), it->second.end());
        }
    }
    return out;
}

void AuditLevel() {
    g_seals.clear();
    g_deferred.clear();
    const std::string prefix = g_map + ".";
    std::map<std::string, std::vector<void*>> byLabel, doorsByLabel;
    std::vector<void*> scripts;
    for (void* a : ScanObjectsOfClass("Actor", 400000)) {
        const std::string path = ObjectPath(a);
        if (path.compare(0, prefix.size(), prefix) != 0) continue;
        if (IsA(a, "Script")) {
            scripts.push_back(a);
            continue;
        }
        const std::string l = GetNameProp(a, "Label");
        if (l.empty() || l == "None") continue;
        byLabel[LowerS(l)].push_back(a);
        // 2026-12-23 (0-Lighthouse): Int_FrontDoor0 is no ShockDoor; EnterLHScript slams it shut behind the player
        // (ActionControlScriptedSequence), which locked the guest out. Interactive doors count too.
        if (IsA(a, "ShockDoor") || (HasCI(ClassName(a), "Door") && !IsA(a, "Volume") && !IsA(a, "Script")))
            doorsByLabel[LowerS(l)].push_back(a);
    }
    std::wstring dir = ConfigPath();
    dir = dir.substr(0, dir.find_last_of(L"\\/") + 1) + L"coop_logs\\";
    const std::wstring file = dir + L"audit_" + std::wstring(g_map.begin(), g_map.end()) + (IsHost() ? L"_host.txt" : L"_client.txt");
    FILE* f = nullptr;
    _wfopen_s(&f, file.c_str(), L"w");
    int nTrig = 0, nSynced = 0, nBlocked = 0, nLocal = 0, nSeal = 0, nForce = 0, nCine = 0, nLevel = 0, nGive = 0, nSpawn = 0;
    std::string flagged;
    for (void* s : scripts) {
        const std::string label = LabelOf(s);
        const int toff = FindPropertyOffset(s, "TriggeredBy");
        const std::string by = toff > 0 ? ReadFString(reinterpret_cast<uint8_t*>(s) + toff) : "";
        void* mc = GetObjectProp(s, "scriptMessageClass");
        // dispatchers
        std::string disp;
        bool playerTrig = false, repeat = true, anyDisp = false;
        for (auto& l : SplitLabelsS(by)) {
            auto it = byLabel.find(l);
            if (it == byLabel.end()) continue;
            for (void* d : it->second) {
                anyDisp = true;
                const bool vol = IsA(d, "TriggerVolume"), rad = IsA(d, "TriggerRadius"), view = IsA(d, "InPlayerViewTrigger");
                std::string kind = ClassName(d);
                if (vol || rad) {
                    const bool rep = TriggerRepeatable(d, mc ? mc : ClassOf(d));
                    kind += rep ? "(repeat)" : "(once)";
                    if (!rep) repeat = false;
                    playerTrig = true;
                } else {
                    repeat = false;
                    if (view) playerTrig = true;
                }
                if (disp.size() < 200) disp += (disp.empty() ? "" : " ") + ObjectName(d) + ":" + kind;
            }
        }
        if (!anyDisp) repeat = false;
        // actions
        std::string acts;
        bool seal = false, force = false, cine = false, level = false, give = false, spawn = false, child = false;
        SealInfo si;
        for (void* act : ObjArr(s, "Actions")) {
            const std::string c = ClassName(act);
            if (acts.size() < 300) acts += (acts.empty() ? "" : ",") + c;
            if (c == "ActionCloseDoor" || c == "ActionLockDoor" || (HasCI(c, "Door") && (HasCI(c, "Close") || HasCI(c, "Lock") || HasCI(c, "Seal")) && !HasCI(c, "Unlock"))) {
                seal = true;
                for (void* d : DoorsOfAction(act, doorsByLabel)) si.doors.push_back(d);
            } else if (c == "ActionControlScriptedSequence") {
                // A scripted sequence run on a door (0-Lighthouse EnterLHScript: the front door slams behind the player).
                const auto ds = DoorsOfAction(act, doorsByLabel);
                if (!ds.empty()) {
                    seal = true;
                    si.doors.insert(si.doors.end(), ds.begin(), ds.end());
                }
            }
            if (HasCI(c, "ForcePlayerMove")) force = true;
            if (HasCI(c, "Cinematic")) cine = true;
            if (HasCI(c, "ChangeLevel")) level = true;
            if (HasCI(c, "GiveItem")) give = true;
            if (HasCI(c, "Spawn")) spawn = true;
            if (HasCI(c, "ExecuteScript")) child = true;
        }
        // co-op handling (the static view of Classify)
        bool blocked = false;
        for (const auto& b : g_set.coopBlock)
            if (!b.empty() && _stricmp(b.c_str(), label.c_str()) == 0) blocked = true;
        const bool localCls = ClassInList(ClassOf(s), g_set.localScriptClasses);
        const bool localLbl = LocalScriptEntry(label, ObjectName(s), mc ? ObjectName(mc) : std::string()) != nullptr;
        const bool localMsg = mc && ClassInList(mc, g_set.localMessages);
        const bool local = localCls || localLbl || localMsg || (anyDisp && repeat);
        const char* how = blocked ? "BLOCKED in co-op" : local ? "local (every copy by itself)"
                          : playerTrig ? "synced: player trigger forwarded to the host, replayed on clients (once)"
                                       : "synced: host runs it, replayed on clients";
        if (anyDisp || playerTrig) ++nTrig;
        if (blocked) ++nBlocked;
        else if (local) ++nLocal;
        else ++nSynced;
        if (seal) {
            ++nSeal;
            g_seals[s] = si;
        }
        nForce += force;
        nCine += cine;
        nLevel += level;
        nGive += give;
        nSpawn += spawn;
        std::string flags;
        if (seal) flags += " SEAL(" + std::to_string(si.doors.size()) + " door" + (si.doors.empty() ? "s?" : ": " + ObjectName(si.doors[0])) + ")";
        if (force) flags += " FORCEMOVE";
        if (cine) flags += " CINEMATIC";
        if (level) flags += " CHANGELEVEL";
        if (give) flags += " GIVE";
        if (spawn) flags += " SPAWN";
        if (child) flags += " CHILD";
        if ((seal || force) && !blocked && flagged.size() < 400) flagged += (flagged.empty() ? "" : ", ") + label + (seal ? "[seal]" : "[force]");
        if (f)
            fprintf(f, "%s label=%s msg=%s by='%s' enabled=%d | disp: %s | actions: %s | %s%s\n", ObjectName(s).c_str(), label.c_str(),
                    mc ? ObjectName(mc).c_str() : "-", by.c_str(), GetBoolProp(s, "enabled"), disp.empty() ? "-" : disp.c_str(),
                    acts.empty() ? "-" : acts.c_str(), how, flags.c_str());
    }
    if (f) fclose(f);
    Log("story: %s audit: %u scripts, %d triggers, %d synced, %d local, %d blocked; %d seal (deferred until every player is past), "
        "%d force-move, %d cinematic, %d change-level, %d give, %d spawn%s%s",
        g_map.c_str(), static_cast<unsigned>(scripts.size()), nTrig, nSynced, nLocal, nBlocked, nSeal, nForce, nCine, nLevel, nGive, nSpawn,
        flagged.empty() ? "" : "; watch: ", flagged.c_str());
}

// Host: is every player past the seal (on the side where it was triggered)?
bool PlayerPast(const Deferred& d, const std::vector<void*>& doors, const FVector& loc, uint8_t id, std::string& who);
bool AllPast(Deferred& d, std::string& who) {
    struct P {
        uint8_t id;
        FVector loc;
    };
    std::vector<P> ps;
    if (g_lp.pawn) ps.push_back({LocalPlayerId(), g_lp.location});
    for (const PlayerState& r : RemotePlayers())
        if (r.map == g_map && r.ageMs < 5000 && !(r.flags & kPlayerDead)) ps.push_back({r.id, r.location});
    const auto& doors = g_seals[d.script].doors;
    bool all = true;
    if (d.past.empty()) d.past.insert(d.origin);  // the player who set it off
    for (const P& p : ps) {
        if (d.past.count(p.id)) continue;
        // 2026-12-23 (0-Lighthouse EnterLHScript, 3 runs): door geometry let the guest on the top step count as past
        // (the host stood in the doorway). With a trigger volume, a player is past when it has entered that volume.
        if (d.volume) {
            // 2026-12-23 (1-Welcome TunnelExit / DoorBuckle, 4-5 min): a follow-leash teleport carried the guest past
            // the volume without entering it; it stood 150 uu from the host. A player within 400 uu of the player who
            // set the seal off (it is past) for 20 s running is with it, so past too.
            // 2026-12-26 (0-Lighthouse, guest-led): the guest set EnterLHScript off and the host (following it) was leashed
            // past the volume; the rule only knew the host as the one past, so the door-slam seal waited for good. Within
            // 400 uu of ANY player already past counts.
            float nearPast = 1e30f;
            for (const P& q : ps)
                if (q.id != p.id && d.past.count(q.id)) nearPast = (std::min)(nearPast, Dist3(p.loc, q.loc));
            if (nearPast < 400.f) {
                uint64_t& since = d.nearSince[p.id];
                if (!since) since = NowMs();
                if (NowMs() - since > 20000) {
                    Note("SYNC REPAIR: co-op: seal %s: player %u has stood within 400 uu of a player past it for 20 s (never entered %s): past",
                         LabelOf(d.script).c_str(), static_cast<unsigned>(p.id), LabelOf(d.volume).c_str());
                    d.past.insert(p.id);
                    continue;
                }
            } else {
                d.nearSince.erase(p.id);
            }
            if (who.empty() || all) who = "player " + std::to_string(p.id) + " has not entered " + LabelOf(d.volume) + " yet";
            all = false;
            continue;
        }
        std::string w;
        if (!PlayerPast(d, doors, p.loc, p.id, w)) {
            if (all) who = w;
            all = false;
        } else {
            d.past.insert(p.id);
        }
    }
    return all;
}
bool PlayerPast(const Deferred& d, const std::vector<void*>& doors, const FVector& loc, uint8_t id, std::string& who) {
    struct P {
        uint8_t id;
        FVector loc;
    };
    for (const P& p : {P{id, loc}}) {
        if (doors.empty()) {
            if (Dist3(p.loc, d.at) > 800.f) {
                who = "player " + std::to_string(p.id) + " is " + std::to_string(static_cast<int>(Dist3(p.loc, d.at))) + " uu from the trigger";
                return false;
            }
            continue;
        }
        // 2026-12-23 (0-Lighthouse EnterLHScript): the guest was on the steps 950 uu behind the host, and the door was
        // not on the line from the volume's centre to it, so the front door slammed shut in front of it. A player
        // over 700 uu from where the triggering player stood is not past a door seal yet.
        if (d.hasBy && Dist3(p.loc, d.by) > 700.f) {
            who = "player " + std::to_string(p.id) + " is " + std::to_string(static_cast<int>(Dist3(p.loc, d.by))) +
                  " uu from the player who set it off";
            return false;
        }
        for (void* door : doors) {
            const FVector g = LocOf(door);
            // the door between the trigger point and the player (2D, within 350 uu of the segment). From where the
            // triggering player stood when known: a tall volume's centre can be off to the side of the doorway.
            const FVector a0 = d.hasBy ? d.by : d.at;
            const float abx = p.loc.X - a0.X, aby = p.loc.Y - a0.Y, len2 = abx * abx + aby * aby;
            if (len2 < 1.f) continue;
            const float t = ((g.X - a0.X) * abx + (g.Y - a0.Y) * aby) / len2;
            const float cx = a0.X + abx * t - g.X, cy = a0.Y + aby * t - g.Y;
            if (t > 0.02f && t < 0.98f && sqrtf(cx * cx + cy * cy) < 350.f) {
                who = "player " + std::to_string(p.id) + " is on the other side of " + ObjectName(door);
                return false;
            }
            if (Dist3(p.loc, g) > 3000.f) {
                who = "player " + std::to_string(p.id) + " is " + std::to_string(static_cast<int>(Dist3(p.loc, g))) + " uu from " + ObjectName(door);
                return false;
            }
        }
    }
    return true;
}

void TickDeferred() {
    if (g_deferred.empty() || !IsHost()) return;
    static uint64_t at = 0;
    const uint64_t now = NowMs();
    if (now - at < 500) return;
    at = now;
    for (size_t i = 0; i < g_deferred.size();) {
        Deferred& d = g_deferred[i];
        std::string who;
        if (!AllPast(d, who)) {
            if (now - d.said > 60000) {
                d.said = now;
                Note("SYNC REPAIR: co-op: seal %s (%s) still waiting %llu s: %s", ObjectPath(d.script).c_str(), LabelOf(d.script).c_str(),
                     (now - d.since) / 1000, who.c_str());
            }
            ++i;
            continue;
        }
        std::string problems;
        void* msg = BuildMessage(d.wm, ReadPtr(d.script, kObjOuter), problems);
        bool ok = false;
        if (msg) {
            ++g_releasing;
            const uint8_t prevOrigin = g_origin;
            g_origin = d.origin;
            void* m = msg;
            ok = CallFunction(d.script, L"execute", &m, sizeof(m));
            g_origin = prevOrigin;
            --g_releasing;
            DeleteMessageObj(msg);
        }
        Note("SYNC REPAIR: co-op: every player is past %s (%s) after %llu s: run now -> %d%s", ObjectPath(d.script).c_str(), LabelOf(d.script).c_str(),
             (now - d.since) / 1000, ok, problems.empty() ? "" : (" [" + problems + "]").c_str());
        g_deferred.erase(g_deferred.begin() + i);
    }
}

// Host, from OnScriptExecute: defer a seal while a player is on the other side. True = deferred (block this run).
bool MaybeDeferSeal(void* script, void* msg, void* disp) {
    if (!IsHost() || !IsNetActive() || g_releasing || !g_seals.count(script)) return false;
    for (auto& d : g_deferred)
        if (d.script == script) return true;  // already waiting
    Deferred d;
    d.script = script;
    if (!ReadMessage(msg, d.wm)) return false;
    d.at = disp && (IsA(disp, "TriggerVolume") || IsA(disp, "TriggerRadius") || IsA(disp, "InPlayerViewTrigger")) ? LocOf(disp) : g_lp.location;
    d.by = g_lp.location;
    d.hasBy = g_lp.pawn != nullptr;
    if (disp && IsA(disp, "TriggerVolume")) d.volume = disp;
    if (g_forwardDepth > 0) {  // a client's trigger: it fired where that player stands
        d.hasBy = false;
        for (const PlayerState& r : RemotePlayers())
            if (r.id == g_origin) {
                d.at = disp ? LocOf(disp) : r.location;
                d.by = r.location;
                d.hasBy = true;
            }
    }
    std::string who;
    d.origin = g_origin;
    if (AllPast(d, who)) return false;
    d.since = d.said = NowMs();
    g_deferred.push_back(d);
    Note("SYNC REPAIR: co-op: seal %s (%s) deferred: %s (it would lock them out)", ObjectPath(script).c_str(), LabelOf(script).c_str(), who.c_str());
    return true;
}

bool IsPuppetPawn(void* a);
bool SafeReadU64(const void* p, uint64_t& out) {
    uint32_t lo = 0, hi = 0;
    if (!SafeReadU32(p, lo) || !SafeReadU32(static_cast<const uint8_t*>(p) + 4, hi)) return false;
    out = (static_cast<uint64_t>(hi) << 32) | lo;
    return true;
}
bool OnScriptExecute(void* self, void* /*func*/, void* parms) {
    if (!Active() || !parms) return false;
    void* msg = *static_cast<void**>(parms);
    if (!msg) return false;
    if (g_granting) return true;  // the shared item's own inventory message: not a story event
    if (g_replaying) return false;  // client replay of the host's run
    void* disp = DispatcherOf(msg);
    // A remote player's body (puppet) is not part of the story: its death when the body is swapped
    // for another weapon kind dispatched MessagePawnDied and ran TrainingTallyEnemiesKilled & co.
    bool puppetMsg = disp && (IsPuppetPawn(disp) || (IsA(disp, "Controller") && IsPuppetPawn(GetObjectProp(disp, "Pawn"))));
    if (!puppetMsg) {
        const int lo = FindPropertyOffset(msg, "PawnLabel");  // MessagePawnDied & co carry only the label
        uint64_t want = 0;
        if (lo > 0 && SafeReadU64(reinterpret_cast<uint8_t*>(msg) + lo, want) && want) {
            for (void* pa : PuppetActors()) {
                const int pl = FindPropertyOffset(pa, "Label");
                uint64_t have = 0;
                if (pl > 0 && SafeReadU64(reinterpret_cast<uint8_t*>(pa) + pl, have) && have == want) puppetMsg = true;
            }
        }
    }
    if (puppetMsg) {
        ++g_cnt.puppetBlocked;
        Note("ignored %s (%s) msg %s from a player body (puppet)", ObjectPath(self).c_str(), LabelOf(self).c_str(),
             ObjectName(ClassOf(msg)).c_str());
        return true;
    }
    // Shift 13 (5-Ryan 21:10:51): SealEntrance closed the bulkhead entrance when the first player walked in; the
    // others were still in the load room, locked out for good. In co-op, scripts in StoryCoopBlockScripts (labels;
    // default SealEntrance) do not run on any copy: the way in stays open for the players behind.
    if (IsNetActive()) {
        const std::string lbl = LabelOf(self);
        for (const auto& b : g_set.coopBlock)
            if (!b.empty() && _stricmp(b.c_str(), lbl.c_str()) == 0) {
                Note("SYNC REPAIR: co-op: %s (%s) not run (it would lock the players behind out)", ObjectPath(self).c_str(), lbl.c_str());
                return true;
            }
    }
    std::string why;
    const Kind k = Classify(self, msg, disp, why);
    if (k == Kind::Synced && MaybeDeferSeal(self, msg, disp)) return true;  // shift 14: a seal waits for every player
    const uint64_t now = NowMs();
    if (k == Kind::Local) {
        if (IsHost() && g_forwardDepth > 0) {
            if (g_set.verbose) Note("host: skip local %s (%s) during player %u's forward (%s)", ObjectPath(self).c_str(), LabelOf(self).c_str(), g_origin, why.c_str());
            return true;  // that player's own copy ran it
        }
        g_localRunning[self] = now;
        ++g_cnt.local;
        if (g_set.verbose) Note("local %s (%s): %s", ObjectPath(self).c_str(), LabelOf(self).c_str(), why.c_str());
        return false;
    }
    if (IsHost()) {
        // Shift 14: while the host repeats a client's pickup for its own player (StoryEchoBegin), a script that already
        // ran for that pickup in the last 5 s is not run again (6-Resi: SuChongLogPickup spawned a second ambush).
        if (g_echo > 0) {
            auto ie = g_hostLastExec.find(ObjectPath(self) + "|" + ClassName(msg));
            if (ie != g_hostLastExec.end() && now - ie->second < 5000) {
                Note("echo: %s (%s) already ran %llu ms ago for this pickup: not run again", ObjectPath(self).c_str(), LabelOf(self).c_str(),
                     now - ie->second);
                return true;
            }
        }
        const std::string hcn = ClassName(msg);
        if (g_forwardDepth == 0 && (hcn == "MessageRAReacted" || hcn == "MessagePlayerFinishedHacking" || hcn == "MessageDoorKeypadUsed")) {
            auto fe = g_hostFwdExec.find(ObjectPath(self) + "|" + hcn);
            if (fe != g_hostFwdExec.end() && now - fe->second < static_cast<uint64_t>(g_set.dedupMs)) {
                Note("SYNC REPAIR: %s (%s) %s: a player's forward ran it %llu ms ago; the host's own reaction to the "
                     "replayed use/damage/hack is not run again", ObjectPath(self).c_str(), LabelOf(self).c_str(), hcn.c_str(), now - fe->second);
                return true;
            }
        }
        ++g_cnt.hostExec;
        CapMap(g_hostLastExec, 8192);
        g_hostLastExec[ObjectPath(self) + "|" + ClassName(msg)] = now;
        HostBroadcast(self, msg);
        MaybeQueueGrant(msg, g_origin, "host", self);
        return false;
    }
    // Client: the host decides. Forward what the local player caused; drop the rest.
    ++g_cnt.clientBlocked;
    const bool byPlayer = disp && (disp == g_lp.pawn || disp == g_lp.controller);
    const bool byUse = disp && disp == g_useObj && g_useFrame == g_frame && !WorldReplaysUse(disp);
    // Shift 13 (5-Ryan, user: "I'm trying to bash the vent but it's not budging"): a prop the local player damaged
    // (dyn_GrateWYK -> MessageRAReacted -> Script54 dyn_GrateWYKDamaged: unfreeze + Havok force) reacted here, on the
    // client, where the script is blocked; the host never saw the hit. A MessageRAReacted from a ReactiveActor within
    // 600 uu of the local player is forwarded (the host's own gates apply, and it broadcasts the run).
    bool byDamage = false;
    if (!byPlayer && !byUse && disp && g_lp.pawn && IsA(disp, "ReactiveActor") && ClassName(msg) == "MessageRAReacted") {
        float a[3], b[3];
        if (ReadActorLocation(disp, a) && ReadActorLocation(g_lp.pawn, b)) {
            const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
            byDamage = dx * dx + dy * dy + dz * dz < 600.f * 600.f;
        }
    }
    // 2026-12-25 (guest-led 1-Medical, user: a gate must be completable by any player): a code typed on a keypad by a
    // guest (MessageDoorKeypadUsed, dispatched by the DoorKeypadControl, not the player) was blocked here, so the door
    // stayed locked on every copy. A keypad within 400 uu of the local player counts as that player's own input.
    // Same for a hack: 1-Medical BotDoorsScript (MessagePlayerFinishedHacking from the DormantBot the guest hacked) was
    // blocked here; the hack itself synced, the bot-room door never opened.
    const std::string mcn = ClassName(msg);
    const bool keypadMsg = mcn == "MessageDoorKeypadUsed" && disp && IsA(disp, "DoorKeypadControl");
    const bool hackMsg = mcn == "MessagePlayerFinishedHacking" || mcn == "MessagePlayerStartedHacking";
    if (!byPlayer && !byUse && !byDamage && disp && g_lp.pawn && (keypadMsg || hackMsg)) {
        float a[3], b[3];
        if (ReadActorLocation(disp, a) && ReadActorLocation(g_lp.pawn, b)) {
            const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
            const float r = keypadMsg ? 400.f : 600.f;
            byDamage = dx * dx + dy * dy + dz * dz < r * r;
        }
    }
    if (byPlayer || byUse || byDamage) {
        const std::string path = ObjectPath(self);
        const std::string key = path + "|" + ClassName(msg);
        auto it = g_fwdSent.find(key);
        if (it != g_fwdSent.end() && now - it->second < 1000) return true;
        g_fwdSent[key] = now;
        WireMsg wm;
        if (!ReadMessage(msg, wm)) return true;
        ByteWriter w;
        w.str(g_map);
        w.str(path);
        WriteMsg(w, wm);
        SendMsg(kMsgStoryForward, w.b.data(), w.b.size(), kToHost);
        ++g_cnt.forwarded;
        Note("client fwd %s (%s) msg %s [%s %s] -> host", path.c_str(), LabelOf(self).c_str(), Describe(wm).c_str(),
             byPlayer ? "dispatched by local player" : byDamage ? (keypadMsg ? "code typed by the local player on" : hackMsg ? "hack by the local player of" : "local reaction (damage) of") : "local use of", byPlayer ? "" : ObjectPath(disp).c_str());
        return true;
    }
    if (g_set.verbose || g_dropLogged < 40) {
        ++g_dropLogged;
        float a[3] = {}, b[3] = {};
        const bool la = disp && ReadActorLocation(disp, a), lb = g_lp.pawn && ReadActorLocation(g_lp.pawn, b);
        const float dd = la && lb ? sqrtf((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2])) : -1.f;
        Note("client blocked %s (%s) msg %s from %s (%.0f uu from me): host runs it", ObjectPath(self).c_str(), LabelOf(self).c_str(),
             ClassName(msg).c_str(), disp ? ObjectPath(disp).c_str() : "?", dd);
    }
    return true;
}

// ---- scripted AI spawns (diagnostics) ------------------------------------------------------------------
// ActionSpawnAI in a synced run: a few seconds later, check that a pawn with the requested label exists (a refused spawn leaves the story waiting for a pawn that
// never comes, e.g. Steinman in 1-Medical).
float FloatPropOr(const void* obj, const char* name);
struct SpawnCheck {
    std::string label, cls, at;
    int force = -1;
    uint64_t dueMs = 0, queuedMs = 0;
    void* action = nullptr;
    void* scriptObj = nullptr;
    int index = 0;  // the action's index in Script.Actions
    bool waited = false;
    std::string script;
};
// Diagnostics for "spawned then removed": every pawn class seen gets a hook on its Destroyed event;
// a labelled pawn destroyed within 20 s of its scripted spawn is logged with the native call stack
// (exe offsets), which names the engine code that removed it.
std::map<std::string, uint64_t> g_recentSpawnLabels;  // label -> when its script ran
std::set<void*> g_destroyHooked;
uint64_t g_destroyHookScanMs = 0;
bool OnPawnDestroyed(void* self, void* /*func*/, void* /*parms*/) {
    const std::string label = GetNameProp(self, "Label");
    auto it = g_recentSpawnLabels.find(label);
    if (it == g_recentSpawnLabels.end() || NowMs() - it->second > 20000) return false;
    void* frames[32] = {};
    const USHORT n = CaptureStackBackTrace(0, 32, frames, nullptr);
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    std::string st;
    for (USHORT i = 0; i < n; ++i) {
        const uintptr_t f = reinterpret_cast<uintptr_t>(frames[i]);
        char b[24];
        if (f >= base && f < base + 0x2000000) snprintf(b, sizeof(b), " +%x", static_cast<unsigned>(f - base));
        else snprintf(b, sizeof(b), " ?%x", static_cast<unsigned>(f));
        st += b;
    }
    Note("spawn diag: scripted pawn '%s' %s (%s) Destroyed %.1f s after its script ran; health %.0f; stack%s", label.c_str(),
         ObjectName(self).c_str(), ClassName(self).c_str(), (NowMs() - it->second) / 1000.0, FloatPropOr(self, "Health"), st.c_str());
    return false;
}
void HookPawnDestroyed() {
    const uint64_t now = NowMs();
    if (now - g_destroyHookScanMs < 10000) return;
    g_destroyHookScanMs = now;
    for (void* pw : ScanObjectsOfClass("Pawn", 4000)) {
        void* f = FindFunctionObject(pw, L"Destroyed");
        if (f && g_destroyHooked.insert(f).second) HookScriptFunction(f, &OnPawnDestroyed);
    }
}
std::vector<SpawnCheck> g_spawnChecks;
// Called for every synced run (host exec, client replay): queue a check of each ActionSpawnAI.
// (SpawningManager.SpawnScriptedAI is native and never passes the script hook.)
float FloatPropOr(const void* obj, const char* name) {
    const int o = FindPropertyOffset(obj, name);
    float f = 0.f;
    return o >= 0 && SafeCopy(&f, static_cast<const uint8_t*>(obj) + o, 4) ? f : 0.f;
}
void QueueSpawnChecks(void* script) {
    const int off = FindPropertyOffset(script, "Actions");
    if (off < 0) return;
    void** data = nullptr;
    int num = 0;
    if (!SafeCopy(&data, reinterpret_cast<uint8_t*>(script) + off, 4) || !SafeCopy(&num, reinterpret_cast<uint8_t*>(script) + off + 4, 4) ||
        !data || num <= 0 || num > 400)
        return;
    for (int i = 0; i < num; ++i) {
        void* act = nullptr;
        if (!SafeCopy(&act, data + i, 4) || !act || !IsA(act, "ActionSpawnAI")) continue;
        SpawnCheck c;
        c.label = GetNameProp(act, "SpawnedAILabel");
        c.at = GetNameProp(act, "SpawnLocationLabel");
        void* cls = GetObjectProp(act, "AITypeToSpawn");
        c.cls = cls ? ObjectName(cls) : "?";
        c.force = GetBoolProp(act, "bForceSpawn");
        c.queuedMs = NowMs();
        c.dueMs = c.queuedMs + 3000;
        c.action = act;
        c.scriptObj = script;
        c.index = i;
        c.script = LabelOf(script);
        if (c.label.empty() || c.label == "None") continue;
        g_recentSpawnLabels[c.label] = c.queuedMs;
        g_spawnChecks.push_back(c);
    }
}
// Host: an ActionSpawnAI without bForceSpawn that produced nothing (Steinman in 1-Medical: the
// story then waits for a pawn that never comes and the quest cannot finish) is spawned again
// through SpawningManager.SpawnScriptedAI with bForceSpawn. With host-run enemies the clients
// adopt it (their own replayed spawn is the twin).
void ForceSpawn(const SpawnCheck& c) {
    void* act = c.action;
    void* level = g_lp.pawn ? GetObjectProp(g_lp.pawn, "Level") : nullptr;
    void* mgr = level ? GetObjectProp(level, "SpawningManager") : nullptr;
    const int size = mgr ? FunctionParmsSize(mgr, L"SpawnScriptedAI") : -1;
    if (!act || !mgr || size <= 0 || size > 256) {
        Note("spawn retry '%s': no SpawningManager/function (%p, %d)", c.label.c_str(), mgr, size);
        return;
    }
    alignas(8) uint8_t parms[256] = {};
    auto put = [&](const char* parm, const char* prop, size_t n) {
        const int po = FunctionParamOffset(mgr, L"SpawnScriptedAI", parm);
        const int ao = FindPropertyOffset(act, prop);
        if (po < 0 || ao < 0 || po + static_cast<int>(n) > size) return false;
        return SafeCopy(parms + po, reinterpret_cast<uint8_t*>(act) + ao, n);
    };
    put("AIClass", "AITypeToSpawn", 4);
    put("SpawnLocationLabel", "SpawnLocationLabel", 8);
    put("AILabel", "SpawnedAILabel", 8);
    put("LootContainer", "SpawnedAILootContainer", 4);
    put("PatrolName", "SpawnedAIPatrol", 8);
    put("MinRadiusToSpawnAroundSpawnLoc", "MinRadiusToSpawnAroundSpawnLoc", 4);
    put("MaxRadiusToSpawnAroundSpawnLoc", "MaxRadiusToSpawnAroundSpawnLoc", 4);
    put("ProtectorGuardRange", "ProtectorGuardRange", 8);
    auto putBool = [&](const char* parm, int v) {
        const int po = FunctionParamOffset(mgr, L"SpawnScriptedAI", parm);
        if (po >= 0 && po + 4 <= size) *reinterpret_cast<uint32_t*>(parms + po) = v ? 1u : 0u;
    };
    putBool("bShouldStartAsMimic", GetBoolProp(act, "StartOutAsMimic") == 1);
    putBool("bCorpseCanBeRemoved", GetBoolProp(act, "bCorpseCanBeRemoved") == 1);
    putBool("bForceSpawn", 1);
    {  // OverriddenArchetypeName = OverriddenAIArchetypeNames[0]
        const int ao = FindPropertyOffset(act, "OverriddenAIArchetypeNames");
        const int po = FunctionParamOffset(mgr, L"SpawnScriptedAI", "OverriddenArchetypeName");
        uint8_t* arr = nullptr;
        int num = 0;
        if (ao >= 0 && po >= 0 && SafeCopy(&arr, reinterpret_cast<uint8_t*>(act) + ao, 4) &&
            SafeCopy(&num, reinterpret_cast<uint8_t*>(act) + ao + 4, 4) && arr && num > 0)
            SafeCopy(parms + po, arr, 8);
    }
    const bool ok = CallFunction(mgr, L"SpawnScriptedAI", parms, static_cast<size_t>(size));
    const int ro = FunctionParamOffset(mgr, L"SpawnScriptedAI", "ReturnValue");
    void* spawned = ro >= 0 ? *reinterpret_cast<void**>(parms + ro) : nullptr;
    Note("spawn retry '%s' (%s at '%s') with bForceSpawn: call %d -> %s", c.label.c_str(), c.cls.c_str(), c.at.c_str(), ok,
         spawned ? ObjectPath(spawned).c_str() : "nothing");
}
void CheckSpawns() {
    if (g_lp.pawn) HookPawnDestroyed();
    if (g_spawnChecks.empty()) return;
    const uint64_t now = NowMs();
    for (auto it = g_spawnChecks.begin(); it != g_spawnChecks.end();) {
        if (now < it->dueMs) {
            ++it;
            continue;
        }
        // The check used to run 3 s after the script STARTED, at a fixed delay. A script that waits
        // before its ActionSpawnAI (ActionWait, a quest log, a blocking sub-script) had not spawned
        // yet: "REFUSED OR REMOVED", and the host's forced re-spawn then made a second pawn without
        // the rest of the script (the 450 hp Steinman). Wait until the script has passed the action
        // (Script.CurrentlyExecutingActionIndex), up to 5 minutes, then 3 s more.
        if (it->scriptObj && now - it->queuedMs < 300000) {
            const int running = GetBoolProp(it->scriptObj, "bIsExecuting");
            int cur = -1;
            const int co = FindPropertyOffset(it->scriptObj, "CurrentlyExecutingActionIndex");
            if (co >= 0) SafeCopy(&cur, reinterpret_cast<uint8_t*>(it->scriptObj) + co, 4);
            if (running == 1 && cur >= 0 && cur <= it->index) {
                it->dueMs = now + 1000;
                it->waited = true;
                ++it;
                continue;
            }
            if (it->waited) {  // just passed it: give the spawn 3 s to show up
                it->waited = false;
                it->dueMs = now + 3000;
                ++it;
                continue;
            }
        }
        int found = 0;
        std::string names;
        for (void* pw : ScanObjectsOfClass("Pawn", 4000)) {
            if (GetNameProp(pw, "Label") != it->label || IsPuppetPawn(pw)) continue;
            ++found;
            names += " " + ObjectName(pw);
        }
        std::string where;
        if (!found) {  // why? distances of the players to the spawn marker, enemies the manager counts
            void* marker = nullptr;
            for (void* a : ScanObjectsOfClass("Actor", 400000))
                if (GetNameProp(a, "Label") == it->at) { marker = a; break; }
            auto dist = [&](const FVector& v) {
                const FVector m = marker ? *reinterpret_cast<FVector*>(reinterpret_cast<uint8_t*>(marker) + 0x1D8) : FVector{};
                return sqrtf((v.X - m.X) * (v.X - m.X) + (v.Y - m.Y) * (v.Y - m.Y) + (v.Z - m.Z) * (v.Z - m.Z));
            };
            char b[96];
            snprintf(b, sizeof(b), " [marker %s; local player %.0f uu", marker ? "found" : "NOT FOUND", dist(g_lp.location));
            where = b;
            for (auto& r : RemotePlayers()) {
                snprintf(b, sizeof(b), ", player %u %.0f uu", r.id, dist(r.location));
                where += b;
            }
            int aggr = 0;
            for (void* pw : ScanObjectsOfClass("Pawn", 4000))
                if (IsA(pw, "Aggressor") && FloatPropOr(pw, "Health") > 0.f) ++aggr;
            snprintf(b, sizeof(b), ", %d live aggressors]", aggr);
            where += b;
        }
        Note("spawn check: %s ActionSpawnAI #%d '%s' (%s at '%s', force %d) %.1f s after the script ran: %d pawn(s)%s%s%s", it->script.c_str(),
             it->index, it->label.c_str(), it->cls.c_str(), it->at.c_str(), it->force, (now - it->queuedMs) / 1000.0, found, names.c_str(),
             found ? "" : " - REFUSED OR REMOVED", where.c_str());
        if (!found && IsHost() && it->force == 0) ForceSpawn(*it);
        it = g_spawnChecks.erase(it);
    }
}

// ---- trigger hooks ------------------------------------------------------------------------------------
bool IsPuppetPawn(void* a) { return a && PuppetOwnerOf(a) >= 0; }

void ForwardTrigger(uint8_t kind, void* trigger, const char* what) {
    const std::string path = ObjectPath(trigger);
    const std::string key = std::to_string(kind) + "|" + path;
    const uint64_t now = NowMs();
    auto it = g_fwdSent.find(key);
    if (it != g_fwdSent.end() && now - it->second < 1500) return;
    g_fwdSent[key] = now;
    ByteWriter w;
    w.u8(kind);
    w.str(g_map);
    w.str(path);
    SendMsg(kMsgStoryTrigger, w.b.data(), w.b.size(), kToHost);
    ++g_cnt.trigForwarded;
    Note("client fwd trigger %s %s (%s) -> host", what, path.c_str(), LabelOf(trigger).c_str());
}

bool VolumeCommon(void* self, void* parms, bool enter) {
    if (!Active() || !parms) return false;
    void* other = *static_cast<void**>(parms);
    if (IsPuppetPawn(other)) {
        ++g_cnt.puppetBlocked;
        if (g_set.verbose) Note("puppet %s did not fire %s", ObjectName(other).c_str(), ObjectPath(self).c_str());
        return true;
    }
    if (!IsClient() || other != g_lp.pawn || g_forwardDepth || g_replaying) return false;
    if (GetBoolProp(self, "Disabled") == 1 || GetBoolProp(self, "TriggerOnlyOnce") != 1) return false;
    if (GetBoolProp(self, enter ? "AlreadyTriggeredEntered" : "AlreadyTriggeredLeaving") == 1) return false;
    ForwardTrigger(enter ? kTrVolEnter : kTrVolLeave, self, enter ? "volume-enter" : "volume-leave");
    return false;  // runs here too (its own once-state); the scripts it starts are blocked
}
bool OnVolumeEnter(void* self, void*, void* parms) { return VolumeCommon(self, parms, true); }
bool OnVolumeLeave(void* self, void*, void* parms) { return VolumeCommon(self, parms, false); }

bool RadiusCommon(void* self, void* parms, bool enter) {
    if (!Active() || !parms) return false;
    void* inst = *static_cast<void**>(parms);
    if (IsPuppetPawn(inst)) {
        ++g_cnt.puppetBlocked;
        return true;
    }
    if (!IsClient() || inst != g_lp.pawn || g_forwardDepth || g_replaying) return false;
    if (GetBoolProp(self, "Disabled") == 1) return false;
    const int maxc = ReadInt(self, enter ? "MaxEnterCount" : "MaxExitCount", -1);
    const int cnt = ReadInt(self, enter ? "EnterCount" : "ExitCount", 0);
    if (maxc < 0 || cnt >= maxc) return false;  // repeatable (local) or used up
    ForwardTrigger(enter ? kTrRadEnter : kTrRadExit, self, enter ? "radius-enter" : "radius-exit");
    return false;
}
bool OnRadiusEnter(void* self, void*, void* parms) { return RadiusCommon(self, parms, true); }
bool OnRadiusExit(void* self, void*, void* parms) { return RadiusCommon(self, parms, false); }

bool OnViewTrigger(void* self, void*, void*) {
    if (!Active() || !IsClient() || g_forwardDepth || g_replaying) return false;
    ForwardTrigger(kTrView, self, "in-view");
    return false;
}

bool OnUseRecord(void*, void*, void* parms) {
    g_useObj = parms ? *static_cast<void**>(parms) : nullptr;
    g_useFrame = g_frame;
    return false;
}

// ---- Action skip (client replays) --------------------------------------------------------------------
// 2026-12-23 (1-Welcome PlasmidOD): a client too far from the host for a force move's snap is not in that
// cinematic. The rest of it would still move this copy's player: ActionChangeCollision ('Player', world
// collision off) and ActionChangePawnPhysics (physics off, root motion on) played the overdose stagger from
// where the guest stood, and it walked through the floor into the water below. Those player-body actions are
// skipped on this copy for the next 3 minutes.
ULONGLONG g_awayFromCineUntil = 0;
// Moves the local player beside player `to` (the host by default; the player who caused the run otherwise).
void SnapToHost(const char* why, bool anyDistance = false, uint8_t to = 0) {
    if (!g_lp.pawn) return;
    // Shift 11 (laptop 20:24:29: dead, physics 0, moved 508 uu to the host by the crank wheel's
    // ActionForcePlayerMove; after the Vita-Chamber the body was "a ball"): never move a dead or dying pawn.
    if ((FindPropertyOffset(g_lp.pawn, "Health") >= 0 && FloatPropOr(g_lp.pawn, "Health") <= 0.f) || g_lp.physics == 0) {
        Note("%s: local player is dead or dying (physics %u): not moved to the host", why, static_cast<unsigned>(g_lp.physics));
        return;
    }
    for (auto& r : RemotePlayers()) {
        if (r.id != to || r.map != g_map) continue;
        const float dx = r.location.X - g_lp.location.X, dy = r.location.Y - g_lp.location.Y, dz = r.location.Z - g_lp.location.Z;
        const float d = sqrtf(dx * dx + dy * dy + dz * dz);
        if (d < 150.f) return;
        // Shift 12: no unchecked long teleports. Over 400 uu the player stays put; a force move that then
        // starts far from its marker is ended by WatchForceMove.
        // 2026-12-23 (0-Lighthouse BathyTrack): a bathysphere ride is the only way on; a guest left behind (1,229 uu
        // off, outside the slammed door) stayed in the lighthouse while the host rode down. A script that puts the
        // player in bathysphere mode takes every player along, from any distance.
        // 2026-12-23 (user: every player gets the full PlasmidOD overdose: camera, the fall over the gallery railing,
        // waking below): a force move (the start of a forced-camera scene) takes every player along too, from any
        // distance, so the scene plays on each copy's own camera. [Coop] StoryForceMoveAnyDistance=1.
        if (g_set.forceMoveAny && strstr(why, "ActionForcePlayerMove")) anyDistance = true;
        if (d > 400.f && !anyDistance) {
            Note("%s: local player is %.0f uu from the host: not moved (over 400 uu); its player-body actions skipped here for 3 min",
                 why, d);
            g_awayFromCineUntil = GetTickCount64() + 180000;
            return;
        }
        if (d > 400.f) Note("SYNC REPAIR: %s: local player is %.0f uu from the host: moved along (scene for every player)", why, d);
        g_awayFromCineUntil = 0;  // moved to the host: in this one
        bool ok = MoveActorTo(g_lp.pawn, r.location, false);
        if (!ok) {  // the host's body stands there: beside it
            const float yaw = static_cast<float>(r.rotation.Yaw & 0xFFFF) * 6.2831853f / 65536.f;
            for (float off : {70.f, 110.f, -70.f})
                if ((ok = MoveActorTo(g_lp.pawn, FVector{r.location.X - cosf(yaw) * off, r.location.Y - sinf(yaw) * off, r.location.Z}, false)))
                    break;
        }
        SetActorRotation(g_lp.pawn, r.rotation);
        SetViewRotation(r.rotation);
        g_lp = ReadLocalPlayer();
        Note("%s: local player was %.0f uu from the host; moved to the host's spot first (%d)", why, d, ok);
        return;
    }
}

// Shift 16 (6-Slums LiftBathy, 00:01): LiftButtonFreeze (DisablePlayerMovement + ChangeCollision on 'Player'
// for 17 s) is replayed on every copy and hits that copy's local player wherever it stands: a player outside
// the car is frozen with changed collision and can end in the shaft or on the car roof. Player-affecting
// actions of a script triggered by a lift button only run on a copy whose local player is in that lift's car.
void* LiftCarOfScript(void* script) {
    static std::map<void*, void*> cache;
    static std::string cacheMap;
    if (cacheMap != g_map) cache.clear(), cacheMap = g_map;
    auto it = cache.find(script);
    if (it != cache.end()) return it->second;
    void* car = nullptr;
    const int toff = FindPropertyOffset(script, "TriggeredBy");
    const std::string by = toff > 0 ? ReadFString(reinterpret_cast<uint8_t*>(script) + toff) : "";
    const auto labels = SplitLabelsS(by);
    for (void* b : FindObjectsOfClass("ElevatorButton", "", kLiftButtonScan)) {
        if (std::find(labels.begin(), labels.end(), LowerS(LabelOf(b))) == labels.end()) continue;
        FVector bl{};
        if (!ReadActorLocation(b, &bl.X)) continue;
        float best = 600.f;
        for (void* m : FindObjectsOfClass("ScriptableMover", "", 512)) {
            FVector ml{};
            if (!ReadActorLocation(m, &ml.X)) continue;
            const float d = sqrtf((ml.X - bl.X) * (ml.X - bl.X) + (ml.Y - bl.Y) * (ml.Y - bl.Y));
            if (d < best && fabsf(ml.Z - bl.Z) < 600.f) best = d, car = m;
        }
        if (car) break;
    }
    cache[script] = car;
    if (car) Log("story: %s (%s) is a lift script: car %s (%s)", ObjectName(script).c_str(), LabelOf(script).c_str(), ObjectName(car).c_str(), LabelOf(car).c_str());
    return car;
}

bool PlayerAffectingAction(void* cls) {
    const std::string n = ObjectName(cls);
    return n.find("PlayerMovement") != std::string::npos || n.find("ChangeCollision") != std::string::npos ||
           n.find("ForcePlayer") != std::string::npos || n.find("MovePlayer") != std::string::npos;
}

// 1 = skip on this copy (local player not in the car).
int LiftActionGate(void* self, void* cls, void* parent) {
    static std::map<void*, int8_t> isPlayerAct;
    auto pit = isPlayerAct.find(cls);
    const int8_t pa = pit != isPlayerAct.end() ? pit->second : (isPlayerAct[cls] = PlayerAffectingAction(cls) ? 1 : 0);
    if (!pa || !parent || !g_lp.pawn) return 0;
    void* car = LiftCarOfScript(parent);
    if (!car) return 0;
    // One decision per script run (the freeze and its undo 17 s later go together).
    static std::map<void*, std::pair<ULONGLONG, int>> decided;
    const ULONGLONG now = GetTickCount64();
    auto d = decided.find(parent);
    if (d != decided.end() && now - d->second.first < 30000) return d->second.second;
    FVector cl{}, pl{};
    int skip = 0;
    if (ReadActorLocation(car, &cl.X) && ReadActorLocation(g_lp.pawn, &pl.X)) {
        const float d2 = sqrtf((pl.X - cl.X) * (pl.X - cl.X) + (pl.Y - cl.Y) * (pl.Y - cl.Y)), dz = pl.Z - cl.Z;
        const bool inside = d2 < 260.f && dz > -60.f && dz < 220.f;
        skip = inside ? 0 : 1;
        Note("%s%s in %s (%s): local player %s the lift car %s (%.0f uu across, %+.0f uu up)", skip ? "SYNC REPAIR: skipped " : "lift: ran ",
             ObjectName(cls).c_str(), ObjectName(parent).c_str(), LabelOf(parent).c_str(), inside ? "is in" : "is NOT in",
             LabelOf(car).c_str(), d2, dz);
    }
    (void)self;
    decided[parent] = {now, skip};
    return skip;
}

// 2026-12-24 (4-Recreation SurviveOutburst: the guest hung 3 times, the game thread 60+ s in one frame constructing
// objects under the Outburst spawn loop, Script232). With enemy replication on, the host owns every AI: a guest's own
// copy of a script spawn is suppressed or adopted as a twin, so the guest's wave counters drift from what its
// spawns did. On a client with replication active, ActionSpawnAI of a ShockAI class is host-only and completes at
// once; the host's pawn arrives as a replica (spawned here by rep.cpp). Local scripts keep their vanilla spawns.
bool ClientSkipSpawnAI(void* self, void* cls) {
    static std::map<void*, int8_t> isSpawn;
    auto it = isSpawn.find(cls);
    const int8_t sp = it != isSpawn.end() ? it->second : (isSpawn[cls] = ClassDerives(cls, "ActionSpawnAI") ? 1 : 0);
    if (!sp || !EnemyReplicationActive()) return false;
    if (g_parentScriptOff == -2) g_parentScriptOff = FindPropertyOffset(self, "parentScript");
    void* parent = g_parentScriptOff > 0 ? ReadPtr(self, g_parentScriptOff) : nullptr;
    if (parent && LocalRun(parent)) return false;
    static int typeOff = -2;
    if (typeOff == -2) typeOff = FindPropertyOffset(self, "AITypeToSpawn");
    void* ai = typeOff > 0 ? ReadPtr(self, typeOff) : nullptr;
    if (!ai || !ClassDerives(ai, "ShockAI")) return false;
    ++g_cnt.actionsSkipped;
    static std::set<void*> noted;
    static std::string notedMap;
    if (notedMap != g_map) noted.clear(), notedMap = g_map;
    if (noted.insert(parent ? parent : self).second)
        Log("story: client skipped ActionSpawnAI (%s) in %s (%s): enemies are host-only while replication is on (logged once per script)",
            ObjectName(ai).c_str(), parent ? ObjectName(parent).c_str() : "?", parent ? LabelOf(parent).c_str() : "-");
    return true;
}

// 2026-12-25 (coordinator, after the 3-Market guest crash at exe+0x2c1c01 in SeeDonkeyKong's AI tweaks): with enemy
// replication on, the host runs every AI. On a client, a replayed action is host-only when (a) its class is an AI
// control action: package ShockAI (goals, orders), or "AI" as a word in the class name (TweakAIVision, SetAIPatrol...), or Patrol,
// Attitude, Aggro or Aggressor in it (not bare Goal/Order: quest goals must run; a ScriptedSequence only by its
// target, below); or (b) any of its label properties names a host-run
// AI pawn here (an animation or a move on a replica). Skipped, logged once per action class. Local scripts run vanilla.
bool ClientSkipAiAction(void* self, void* cls) {
    if (!EnemyReplicationActive()) return false;
    if (g_parentScriptOff == -2) g_parentScriptOff = FindPropertyOffset(self, "parentScript");
    void* parent = g_parentScriptOff > 0 ? ReadPtr(self, g_parentScriptOff) : nullptr;
    if (parent && LocalRun(parent)) return false;
    static std::map<void*, int8_t> isAi;
    auto it = isAi.find(cls);
    int8_t ai;
    if (it != isAi.end()) ai = it->second;
    else {
        const std::string path = ObjectPath(cls), n = ObjectName(cls);
        bool word = false;
        for (size_t i = n.find("AI"); i != std::string::npos; i = n.find("AI", i + 1))
            if ((i + 2 >= n.size() || isupper(static_cast<unsigned char>(n[i + 2]))) && (i == 0 || !isupper(static_cast<unsigned char>(n[i - 1]))))
                word = true;
        const std::string l = [&] { std::string t = n; for (auto& c : t) c = static_cast<char>(tolower(static_cast<unsigned char>(c))); return t; }();
        ai = (path.rfind("ShockAI.", 0) == 0 || word || l.find("patrol") != std::string::npos || l.find("attitude") != std::string::npos ||
              l.find("aggro") != std::string::npos ||
              l.find("aggressor") != std::string::npos)
                 ? 1 : 0;
        // Kept on the client: queries an ActionIf reads (ActionIs*/ActionGet*), the alarm and hacking (local HUD and
        // security state, synced elsewhere), spawns (ActionSpawnAI has its own rule; sisters and bots are adopted or
        // replicated), the Gatherer/Protector chain (per-player sisters) and radius damage to the players.
        for (const char* keep : {"actionis", "actionget", "alarm", "hack", "spawn", "gatherer", "protector", "dealshockingdamage"})
            if (l.find(keep) != std::string::npos) ai = 0;
        isAi[cls] = ai;
    }
    std::string why;
    if (ai) why = "AI control action";
    else {
        // Label properties of this action that name a host-run AI pawn here.
        for (const char* prop : {"TargetLabel", "AILabel", "AggressorLabel", "ActorLabel", "PawnLabel", "CharacterLabel", "TargetActorLabel"}) {
            if (FindPropertyOffset(self, prop) < 0) continue;
            const std::string lab = GetNameProp(self, prop);
            if (lab.empty() || lab == "None" || lab == "Player") continue;
            static std::map<std::string, std::pair<ULONGLONG, bool>> cache;  // label -> (when, names an AI pawn)
            auto c = cache.find(lab);
            const ULONGLONG now = GetTickCount64();
            if (c == cache.end() || now - c->second.first > 5000) {
                bool found = false;
                for (void* pw : ScanObjectsOfClass("Pawn", 4000))
                    if (!IsPuppetPawn(pw) && GetNameProp(pw, "Label") == lab && ClassDerives(ClassOf(pw), "ShockAI")) { found = true; break; }
                c = cache.insert_or_assign(lab, std::make_pair(now, found)).first;
            }
            if (c->second.second) {
                why = std::string(prop) + " '" + lab + "' is a host-run AI";
                break;
            }
        }
        if (why.empty()) return false;
    }
    ++g_cnt.actionsSkipped;
    static std::set<void*> noted;
    if (noted.insert(cls).second)
        Log("story: client skipped %s in %s (%s): %s (the host runs the AI; logged once per action class)", ObjectName(cls).c_str(),
            parent ? ObjectName(parent).c_str() : "?", parent ? LabelOf(parent).c_str() : "-", why.c_str());
    return true;
}

// 2026-12-26 (7-Gauntlet, guest-led, 3 clients): a client skips the AI waits of a replayed script (ActionWaitForGoal:
// the host runs the AI), so its replay of EscortPart ran on to the end while the host's sister was still walking, and
// GiveGathererGun moved the guests' quest past the escort 2 min before the host's. Quest sync then set it back and it
// flipped. The host decides the quest: on a client, in a script it did not cause, a quest action that would take the
// quest where the host is not (start a quest that is not the host's, or complete the host's current one) is skipped.
// The quest comes from the host (QuestSync), at once when the host gets there (g_questPending).
std::string QuestOfAction(void* self) {
    // ActionQuestBase.QuestName is a NameProperty (logged as "= 'EscortGathererToEnd'"); an object property also counts.
    for (const auto& l : DescribeProperties(self, "Quest")) {
        const bool nameProp = l.find("NameProperty") != std::string::npos;
        if (!nameProp && l.find("ObjectProperty") == std::string::npos) continue;
        const size_t eq = l.find(" = ");
        if (eq == std::string::npos) continue;
        std::string v = l.substr(eq + 3);
        if (nameProp) {
            const size_t a = v.find('\''), b = a == std::string::npos ? a : v.find('\'', a + 1);
            if (a == std::string::npos || b == std::string::npos) continue;
            v = v.substr(a + 1, b - a - 1);
            if (!v.empty() && v != "None") return v;
            continue;
        }
        const size_t sp = v.find(' ');
        if (sp != std::string::npos) v = v.substr(0, sp);
        if (!v.empty() && v != "None" && v != "null" && v != "0") return v;
    }
    return {};
}
bool ClientSkipQuestAhead(void* self, void* cls) {
    static std::map<void*, int8_t> kindOf;  // 1 start (Initiate/Replace), 2 complete, 0 other
    auto it = kindOf.find(cls);
    int8_t kind;
    if (it != kindOf.end()) kind = it->second;
    else {
        const std::string n = ObjectName(cls);
        kind = (n == "ActionInitiateQuest" || n == "ActionReplaceQuest") ? 1 : n == "ActionCompleteQuest" ? 2 : 0;
        kindOf[cls] = kind;
        if (kind) {
            std::string d;
            for (const auto& l : DescribeProperties(self, "Quest")) d += l + "; ";
            Log("story: quest action class %s: %s", n.c_str(), d.c_str());
        }
    }
    if (!kind || g_hostQuest.empty() || g_hostQuestMap != g_map) return false;
    if (g_parentScriptOff == -2) g_parentScriptOff = FindPropertyOffset(self, "parentScript");
    void* parent = g_parentScriptOff > 0 ? ReadPtr(self, g_parentScriptOff) : nullptr;
    if (!parent || LocalRun(parent)) return false;
    const std::string q = QuestOfAction(self);
    if (q.empty()) return false;
    const bool skip = kind == 1 ? q != g_hostQuest : q == g_hostQuest;
    if (!skip) return false;
    if (kind == 1) g_questPending = q;
    ++g_cnt.actionsSkipped;
    Log("story: client skipped %s(%s) in %s (%s): the host's quest is %s; the host decides (quest sync)", ObjectName(cls).c_str(),
        q.c_str(), ObjectName(parent).c_str(), LabelOf(parent).c_str(), g_hostQuest.c_str());
    return true;
}

int __fastcall ActionPRF(void* self, void* /*edx*/, void* func, void* /*parms*/, void* /*stack*/) {
    if (!g_actionSkipOn || GetCurrentThreadId() != g_gameThread || !g_actExecFuncs.count(func)) return 0;
    void* cls = ClassOf(self);
    if (g_parentScriptOff == -2) g_parentScriptOff = FindPropertyOffset(self, "parentScript");
    if (LiftActionGate(self, cls, g_parentScriptOff > 0 ? ReadPtr(self, g_parentScriptOff) : nullptr)) return 1;
    {
        // Shift 20: the ending. Popup closer and name tags stand down until the next map.
        auto en = g_actClassEnd.find(cls);
        const int8_t isEnd = en != g_actClassEnd.end() ? en->second : (g_actClassEnd[cls] = ObjectName(cls) == "ActionEndGame" ? 1 : 0);
        if (isEnd && !g_endGame) {
            g_endGame = true;
            Log("story: ActionEndGame ran: end-game active (popup closer off, name tags hidden) until the next map");
        }
    }
    // 2026-12-26 (0-Lighthouse, guest-led): a force move in a run a guest caused (its bathysphere lever) is that guest's
    // scene: the host goes along to that guest (the clients' side is below).
    if (IsHost() && g_set.forceMoveAny) {
        auto sn = g_actClassSnap.find(cls);
        const int8_t snap = sn != g_actClassSnap.end() ? sn->second : (g_actClassSnap[cls] = ClassInList(cls, g_set.snapActions) ? 1 : 0);
        if (snap && ObjectName(cls) == "ActionForcePlayerMove") {
            if (g_parentScriptOff == -2) g_parentScriptOff = FindPropertyOffset(self, "parentScript");
            void* ps = g_parentScriptOff > 0 ? ReadPtr(self, g_parentScriptOff) : nullptr;
            const auto so = ps ? g_scriptOrigin.find(ps) : g_scriptOrigin.end();
            if (so != g_scriptOrigin.end() && so->second != 0) SnapToHost("ActionForcePlayerMove (a guest's run)", true, so->second);
        }
    }
    if (!IsClient()) return 0;
    if (ClientSkipSpawnAI(self, cls)) return 1;
    if (ClientSkipAiAction(self, cls)) return 1;
    if (ClientSkipQuestAhead(self, cls)) return 1;
    {
        auto sn = g_actClassSnap.find(cls);
        const int8_t snap = sn != g_actClassSnap.end() ? sn->second : (g_actClassSnap[cls] = ClassInList(cls, g_set.snapActions) ? 1 : 0);
        if (snap) {
            // A force move in a script that starts a bathysphere ride: the player is taken along from any distance.
            if (g_parentScriptOff == -2) g_parentScriptOff = FindPropertyOffset(self, "parentScript");
            void* ps = g_parentScriptOff > 0 ? ReadPtr(self, g_parentScriptOff) : nullptr;
            static std::map<void*, bool> bathy;
            static std::string bathyMap;
            if (bathyMap != g_map) bathy.clear(), bathyMap = g_map;
            bool ride = false;
            if (ps) {
                auto bt = bathy.find(ps);
                if (bt == bathy.end()) {
                    bool b = false;
                    for (void* act : ObjArr(ps, "Actions")) b |= ClassName(act) == "ActionEnableBathysphereModeForPlayer";
                    bt = bathy.emplace(ps, b).first;
                }
                ride = bt->second;
            }
            // 2026-12-26 (0-Lighthouse, guest-led): the guest pulled the bathysphere lever; the replay's force move took
            // that guest out of the bathysphere to the host (695 uu, outside) and the sphere left empty. A run a player
            // caused moves the others to that player, and never the player who caused it.
            const auto so = ps ? g_scriptOrigin.find(ps) : g_scriptOrigin.end();
            const uint8_t org = so != g_scriptOrigin.end() ? so->second : 0;
            if (org != 0 && org == LocalPlayerId())
                Note("%s in %s: this player caused the run: not moved", ObjectName(cls).c_str(), ObjectName(ps).c_str());
            else
                SnapToHost(ObjectName(cls).c_str(), ride, org);
        }
    }
    if (GetTickCount64() < g_awayFromCineUntil) {
        static std::map<void*, int8_t> isBody;
        auto bt = isBody.find(cls);
        const int8_t body = bt != isBody.end() ? bt->second
                                               : (isBody[cls] = PlayerAffectingAction(cls) || ObjectName(cls) == "ActionChangePawnPhysics" ? 1 : 0);
        void* ps = g_parentScriptOff > 0 ? ReadPtr(self, g_parentScriptOff) : nullptr;
        if (body && !(ps && LiftCarOfScript(ps))) {  // lift scripts: LiftActionGate decided
            ++g_cnt.actionsSkipped;
            Note("SYNC REPAIR: skipped %s in %s (%s): this player is not in the host's cinematic (too far for its snap)",
                 ObjectName(cls).c_str(), ps ? ObjectName(ps).c_str() : "?", ps ? LabelOf(ps).c_str() : "-");
            return 1;
        }
    }
    int8_t skip;
    auto it = g_actClassSkip.find(cls);
    if (it == g_actClassSkip.end()) {
        skip = ClassInList(cls, g_set.clientSkipActions) ? 1 : 0;
        g_actClassSkip[cls] = skip;
    } else {
        skip = it->second;
    }
    if (!skip) return 0;
    if (g_parentScriptOff == -2) g_parentScriptOff = FindPropertyOffset(self, "parentScript");
    void* parent = g_parentScriptOff > 0 ? ReadPtr(self, g_parentScriptOff) : nullptr;
    if (parent && LocalRun(parent)) return 0;  // a Local script: vanilla (gamesync turns travel into a request)
    ++g_cnt.actionsSkipped;
    Note("client skipped %s in %s (%s): host-only action", ObjectName(cls).c_str(), parent ? ObjectPath(parent).c_str() : "?",
         parent ? LabelOf(parent).c_str() : "-");
    return 1;
}

uintptr_t ImageEnd() {
    const uintptr_t base = ExeBase();
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    return base + nt->OptionalHeader.SizeOfImage;
}

bool PatchSlot6(uintptr_t vt) {
    uintptr_t* slot = reinterpret_cast<uintptr_t*>(vt + 6 * 4);
    DWORD old = 0;
    if (!VirtualProtect(slot, 4, PAGE_READWRITE, &old)) return false;
    *slot = reinterpret_cast<uintptr_t>(&ActionPRF);
    VirtualProtect(slot, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), slot, 4);
    return true;
}

void SetupActionSkip() {
    if (g_set.clientSkipActions.empty()) return;
    const uintptr_t base = ExeBase(), end = ImageEnd();
    std::set<void*> classesDone;
    int patched = 0;
    for (void* a : ScanObjectsOfClass("Action", 200000)) {
        void* cls = ClassOf(a);
        if (!classesDone.insert(cls).second) continue;
        for (const wchar_t* fn : {L"execute", L"latentExecute"}) {
            void* f = FindFunctionObject(a, fn);
            if (f) g_actExecFuncs.insert(f);
        }
        uintptr_t vt = reinterpret_cast<uintptr_t>(ReadPtr(a, 0));
        if (!vt || !g_seenVtables.insert(vt).second) continue;
        uint32_t s6 = 0;
        if (vt < base || vt >= end || vt == base + kRvaUObjectVtbl || !SafeReadU32(reinterpret_cast<void*>(vt + 24), s6)) {
            Log("story: Action vtable %p (class %s) not patched (outside image or UObject's)", reinterpret_cast<void*>(vt), ObjectName(cls).c_str());
            continue;
        }
        if (s6 == reinterpret_cast<uintptr_t>(&ActionPRF)) continue;
        if (s6 != base + kRvaObjectStub) {
            Log("story: Action vtable RVA %#x slot 6 = %#x (not the UObject stub); not patched", static_cast<unsigned>(vt - base), s6);
            continue;
        }
        if (PatchSlot6(vt)) {
            g_patchedVtables.insert(vt);
            ++patched;
            Log("story: patched Action vtable RVA %#x (first seen on %s) slot 6", static_cast<unsigned>(vt - base), ObjectName(cls).c_str());
        }
    }
    Log("story: %u Action classes, %u execute functions watched, %d vtables patched now (%u total)",
        static_cast<unsigned>(classesDone.size()), static_cast<unsigned>(g_actExecFuncs.size()), patched,
        static_cast<unsigned>(g_patchedVtables.size()));
}

// ---- setup per map ------------------------------------------------------------------------------------
void HookFirst(const char* cls, const wchar_t* fn, ScriptHookFn cb, bool always, const char* what) {
    auto list = ScanObjectsOfClass(cls, 4000);
    std::set<void*> funcs;
    for (void* o : list) {
        void* f = FindFunctionObject(o, fn);
        if (f && funcs.insert(f).second) {
            HookScriptFunctionEx(f, cb, always);
            if (funcs.size() > 8) break;
        }
    }
    Log("story: %s: %u %s in memory, %u function(s) %s hooked", what, static_cast<unsigned>(list.size()), cls,
        static_cast<unsigned>(funcs.size()), Narrow(fn, -1).c_str());
}

// 2026-12-24 (guest hangs: 4-Recreation Script232 SurviveOutburst, 7-Gauntlet Script106 KASetup; same stack, last
// script dispatch '<Script>.keepLooping' both times): a script loop whose body completes at once never yields the frame.
// Vanilla bodies spawn AI (a latent wait); on a client the spawn is host-only (skipped or suppressed for replication),
// so the loop spins in one frame for good. keepLooping asked 2000 times for one script in one frame: answer "stop"
// (the call is skipped, its return value stays false). Logged once per script per map.
bool OnKeepLooping(void* self, void* /*func*/, void* /*parms*/) {
    static uint64_t frame = ~0ull;
    static std::map<void*, int> calls;
    if (frame != g_frame) {
        frame = g_frame;
        calls.clear();
    }
    if (++calls[self] < 2000) return false;
    static std::set<void*> told;
    static std::string toldMap;
    if (toldMap != g_map) told.clear(), toldMap = g_map;
    if (told.insert(self).second)
        Log("story: %s (%s) looped 2000 times in one frame (a loop body with nothing latent on this copy): loop ended",
            ObjectName(self).c_str(), LabelOf(self).c_str());
    return true;
}

void Setup() {
    if (!EnsureScriptHook()) return;
    InstallDispatchHook();
    if (!g_dispatchHooked) {
        g_setupDone = true;
        return;
    }
    HookFirst("Script", L"execute", &OnScriptExecute, true, "script starts");
    HookFirst("Script", L"keepLooping", &OnKeepLooping, true, "script loop guard");
    HookFirst("TriggerVolume", L"PawnEnteredVolume", &OnVolumeEnter, true, "volume enter");
    HookFirst("TriggerVolume", L"PawnLeavingVolume", &OnVolumeLeave, true, "volume leave");
    HookFirst("TriggerRadius", L"DispatchEnter", &OnRadiusEnter, true, "radius enter");
    HookFirst("TriggerRadius", L"DispatchExit", &OnRadiusExit, true, "radius exit");
    HookFirst("InPlayerViewTrigger", L"TriggerMessage", &OnViewTrigger, false, "view trigger");
    if (g_lp.controller) {
        void* f = FindFunctionObject(g_lp.controller, L"DispatchOnUsedEvents");
        if (f) HookScriptFunction(f, &OnUseRecord);  // not inside replays: only real local uses
    }
    SetupActionSkip();
    int scripts = 0, local = 0;
    for (void* s : ScanObjectsOfClass("Script", 20000)) {
        ++scripts;
        if (ClassInList(ClassOf(s), g_set.localScriptClasses)) ++local;
    }
    Log("story: map %s: %d scripts (%d local by class); role %s; sync %s", g_map.c_str(), scripts, local,
        IsHost() ? "host" : "client", Active() ? "ON" : "off (waiting for host policy / disabled / no net)");
    AuditLevel();
    g_setupDone = true;
}

// ---- message handlers ---------------------------------------------------------------------------------
void OnPolicy(uint8_t from, const uint8_t* p, size_t n) {
    if (IsHost() || from != 0) return;
    ByteReader r(p, n);
    const int en = r.u8();
    if (!r.ok) return;
    if (g_hostPolicy != en) Log("story: host says StorySync=%d%s", en, g_set.enabled ? "" : " (but this copy has StorySync=0: vanilla here)");
    g_hostPolicy = en;
}

void OnNote(uint8_t from, const uint8_t* p, size_t n) {
    if (from != 0) return;
    ByteReader r(p, n);
    std::string t = r.str();
    if (r.ok) Note("host note: %s", t.c_str());
}

void OnTrigger(uint8_t from, const uint8_t* p, size_t n) {
    if (!IsHost()) return;
    ByteReader r(p, n);
    const uint8_t kind = r.u8();
    const std::string map = r.str(), path = r.str();
    if (!r.ok) return;
    if (!Active()) {
        Note("player %u trigger %s ignored: story sync off here", from, path.c_str());
        return;
    }
    if (map != g_map) {
        Note("player %u trigger %s on '%s' ignored: host is on '%s'", from, path.c_str(), map.c_str(), g_map.c_str());
        return;
    }
    const uint64_t now = NowMs();
    const std::string key = std::to_string(from) + "|" + std::to_string(kind) + "|" + path;
    auto it = g_trigSeen.find(key);
    if (it != g_trigSeen.end() && now - it->second < 1500) return;
    if (it == g_trigSeen.end()) CapMap(g_trigSeen, 4096);
    g_trigSeen[key] = now;
    void* t = ResolvePath(path);
    const char* need = kind <= kTrVolLeave ? "TriggerVolume" : kind <= kTrRadExit ? "TriggerRadius" : "InPlayerViewTrigger";
    if (t && (!LocalLevelObject() || ReadPtr(t, 0xFC) != reinterpret_cast<void*>(LocalLevelObject()))) {
        // (no pawn yet: the load is not done; 12:01:25 a reload's first trigger hit a freed volume)
        // PvP test 2026-12-22: after a same-map reload a cached volume of the old load faulted (exe+0x7af7408b).
        Note("player %u trigger %s: object belongs to an old load, ignored", from, path.c_str());
        return;
    }
    if (!t || !IsA(t, need)) {
        Note("player %u trigger %s: not a %s here", from, path.c_str(), need);
        SendNote(from, "trigger " + path + " not found on host");
        return;
    }
    // 12:11:27 (same-map reload): the cached host pawn was the old load's (PawnEnteredVolume read [pawn+0x210] on freed
    // memory). Use the live one, and only if it belongs to this load.
    g_lp = ReadLocalPlayer();
    if (!g_lp.pawn || ReadPtr(g_lp.pawn, 0xFC) != reinterpret_cast<void*>(LocalLevelObject())) {
        Note("player %u trigger %s: host has no pawn (of this load)", from, path.c_str());
        return;
    }
    const unsigned before = g_cnt.hostExec;
    g_origin = from;
    ++g_forwardDepth;
    void* pawn = g_lp.pawn;
    bool called = false;
    const char* what = "?";
    switch (kind) {
        case kTrVolEnter: what = "PawnEnteredVolume"; called = CallFunction(t, L"PawnEnteredVolume", &pawn, sizeof(pawn)); break;
        case kTrVolLeave: what = "PawnLeavingVolume"; called = CallFunction(t, L"PawnLeavingVolume", &pawn, sizeof(pawn)); break;
        case kTrRadEnter: what = "DispatchEnter"; called = CallFunction(t, L"DispatchEnter", &pawn, sizeof(pawn)); break;
        case kTrRadExit: what = "DispatchExit"; called = CallFunction(t, L"DispatchExit", &pawn, sizeof(pawn)); break;
        case kTrView:
            what = "TriggerMessage";
            if (GetBoolProp(t, "enabled") == 0) {
                Note("player %u saw %s: already triggered here", from, path.c_str());
            } else {
                called = CallFunction(t, L"TriggerMessage");
                SetBoolProp(t, "enabled", false);
            }
            break;
        default: break;
    }
    --g_forwardDepth;
    g_origin = 0;
    if (kind == kTrVolEnter)
        for (auto& dd : g_deferred)
            if (dd.volume == t && dd.past.insert(from).second)
                Note("seal %s (%s): player %u entered %s: past it", ObjectPath(dd.script).c_str(), LabelOf(dd.script).c_str(), from,
                     LabelOf(t).c_str());
    const unsigned started = g_cnt.hostExec - before;
    if (started) ++g_cnt.fwdRun;
    else ++g_cnt.fwdRefused;
    Note("player %u trigger %s (%s): host ran %s(host pawn) -> %u synced script(s) started%s", from, path.c_str(),
         LabelOf(t).c_str(), what, started, called ? "" : " [call failed]");
    if (!started) SendNote(from, "trigger " + path + " (" + LabelOf(t) + ") started nothing on host (already fired / disabled)");
}

void OnForward(uint8_t from, const uint8_t* p, size_t n) {
    if (!IsHost()) return;
    ByteReader r(p, n);
    const std::string map = r.str(), path = r.str();
    WireMsg wm;
    if (!ReadMsg(r, wm)) return;
    if (!Active() || map != g_map) {
        Note("player %u fwd %s ignored (%s)", from, path.c_str(), Active() ? "other map" : "sync off");
        return;
    }
    void* script = ResolvePath(path);
    if (!script || !IsA(script, "Script")) {
        Note("player %u fwd %s: no such script here", from, path.c_str());
        SendNote(from, "script " + path + " not found on host");
        return;
    }
    const uint64_t now = NowMs();
    auto it = g_hostLastExec.find(path + "|" + wm.cls);
    if (it != g_hostLastExec.end() && now - it->second < static_cast<uint64_t>(g_set.dedupMs)) {
        Note("player %u fwd %s (%s) %s: host ran it %llu ms ago, dropped (dedup)", from, path.c_str(), LabelOf(script).c_str(),
             wm.cls.c_str(), static_cast<unsigned long long>(now - it->second));
        return;
    }
    std::string problems;
    void* msg = BuildMessage(wm, ReadPtr(script, kObjOuter), problems);
    if (!msg) {
        Note("player %u fwd %s: cannot rebuild %s (%s)", from, path.c_str(), wm.cls.c_str(), problems.c_str());
        return;
    }
    const unsigned before = g_cnt.hostExec;
    g_origin = from;
    ++g_forwardDepth;
    void* m = msg;
    const bool called = CallFunction(script, L"onMessage", &m, sizeof(m));
    --g_forwardDepth;
    g_origin = 0;
    DeleteMessageObj(msg);
    const bool ran = g_cnt.hostExec != before;
    if (ran) {
        CapMap(g_hostFwdExec, 8192);
        g_hostFwdExec[path + "|" + wm.cls] = NowMs();
    }
    if (ran) ++g_cnt.fwdRun;
    else ++g_cnt.fwdRefused;
    Note("player %u fwd %s (%s) msg %s -> %s%s%s", from, path.c_str(), LabelOf(script).c_str(), Describe(wm).c_str(),
         ran ? "ran on host" : "refused by the host's script (disabled / filter / class)", called ? "" : " [call failed]",
         problems.empty() ? "" : (" [props:" + problems + "]").c_str());
    if (!ran) SendNote(from, "script " + path + " (" + LabelOf(script) + ") refused " + wm.cls + " on host");
}

// 2026-12-23 (user: "the guest can't see any of the cinematics or in-game cinematics"): before a host story
// replay runs here, the guest is brought next to the host (a step behind it, facing the same way), so it sees the
// scene the host sees: scripted scenes, radio and vision moments, view-trigger scenes, cinematics. At most every
// 4 s, only when over 300 uu away (or out of sight) and alive. Logged as SYNC REPAIR (scene snap). Settings:
// [Coop] StorySceneSnap=1.
// 2026-12-24 (6-Resi: the guest was pulled away from a vending machine with its shop open, twice in a minute, by
// PlasmidJuggler's MessageTimerExpired; 7-Gauntlet snapped on every enemy death): background messages are no scene.
// Timer, death, spawn, damage, vent and variable messages do not snap.
bool SceneMessage(const std::string& cls) {
    static const char* const kNot[] = {"MessageTimerExpired", "MessagePawnDied", "MessageAISpawned", "MessageGathererExitedVent",
                                       "MessageVariable", "MessageDamage", "MessageAIAlert", "MessageAIState", "MessageHack",
                                       // 2026-12-26 (4-Recreation): RopeDancerLoop (an ambient cable loop, MessageMoverClosed
                                       // every few seconds) pulled a guest 8591 uu back to the host right after a tp to a lift.
                                       "MessageMover"};
    for (const char* k : kNot)
        if (cls.rfind(k, 0) == 0) return false;
    return true;
}
void SceneSnap(void* script, const std::string& msgCls) {
    if (!SceneMessage(msgCls)) return;
    if (!g_set.sceneSnap || !g_lp.pawn || g_lp.physics != 2) return;  // walking only (not in a bathysphere / scene)
    if (FindPropertyOffset(g_lp.pawn, "Health") >= 0 && FloatPropOr(g_lp.pawn, "Health") <= 0.f) return;
    static ULONGLONG lastAt = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - lastAt < 1500) return;
    for (auto& r : RemotePlayers()) {
        if (r.id != 0 || r.map != g_map) continue;
        if (r.physics != 2) return;  // the host rides / is in a scripted move: the force move or the ride takes us
        const float dx = r.location.X - g_lp.location.X, dy = r.location.Y - g_lp.location.Y, dz = r.location.Z - g_lp.location.Z;
        const float d = sqrtf(dx * dx + dy * dy + dz * dz);
        if (d < 300.f) return;
        lastAt = now;
        const float yaw = static_cast<float>(r.rotation.Yaw & 0xFFFF) * 6.2831853f / 65536.f;
        const FVector behind{r.location.X - cosf(yaw) * 110.f, r.location.Y - sinf(yaw) * 110.f, r.location.Z};
        bool ok = MoveActorTo(g_lp.pawn, behind, false);
        if (!ok) ok = MoveActorTo(g_lp.pawn, r.location, false);
        SetActorRotation(g_lp.pawn, FRotator{0, r.rotation.Yaw, 0});
        SetViewRotation(r.rotation);
        g_lp = ReadLocalPlayer();
        g_awayFromCineUntil = 0;
        Note("SYNC REPAIR: scene snap for %s (%s): guest was %.0f uu from the host; moved beside it, facing its way (%d)",
             ObjectName(script).c_str(), LabelOf(script).c_str(), d, ok);
        return;
    }
}
// Replays for the map a sync save is bringing (they reach us before that save is loaded).
struct PendingReplay {
    uint32_t seq;
    std::vector<uint8_t> data;
};
std::string g_expectMap;
uint32_t g_expectSeq = 0;
bool g_expectActive = false;
std::vector<PendingReplay> g_pendingReplays;
uint32_t ExecSeqImpl() { return g_seq; }
void ExpectSaveImpl(const char* map, uint32_t seq) {
    if (!map || !*map) return;
    if (!g_expectActive || _stricmp(g_expectMap.c_str(), map) != 0) {
        // keep replays queued for this map that came in before the save header
        std::vector<PendingReplay> keep;
        for (auto& r : g_pendingReplays) keep.push_back(r);
        g_pendingReplays.swap(keep);
    }
    g_expectMap = map;
    g_expectSeq = seq;
    g_expectActive = true;
    Note("sync save for '%s' taken at host exec #%u: later replays for it are kept for after the load", map, seq);
}
void OnExec(uint8_t from, const uint8_t* p, size_t n);
void SaveLoadedImpl(const std::string& map) {
    if (!g_expectActive) return;
    g_expectActive = false;
    std::vector<PendingReplay> q;
    q.swap(g_pendingReplays);
    unsigned run = 0, skipped = 0;
    for (auto& r : q) {
        ByteReader rd(r.data.data(), r.data.size());
        rd.i32();
        rd.u8();
        const std::string m = rd.str();
        if (_stricmp(m.c_str(), map.c_str()) != 0 || (g_expectSeq && r.seq <= g_expectSeq)) {
            ++skipped;
            continue;
        }
        Note("SYNC REPAIR: replay #%u ran after the sync load (the host ran it after taking the save)", r.seq);
        OnExec(0, r.data.data(), r.data.size());
        ++run;
    }
    Note("sync load on '%s': %u held replay(s) run, %u already in the save", map.c_str(), run, skipped);
}
void OnExec(uint8_t from, const uint8_t* p, size_t n) {
    if (IsHost() || from != 0) return;
    ByteReader r(p, n);
    const uint32_t seq = static_cast<uint32_t>(r.i32());
    const uint8_t origin = r.u8();
    const std::string map = r.str(), path = r.str();
    WireMsg wm;
    if (!ReadMsg(r, wm)) return;
    if (!Active()) {
        if (g_set.verbose) Note("replay #%u %s ignored: story sync off here", seq, path.c_str());
        return;
    }
    if (map != g_map) {
        // 2026-12-23 (1-Medical ResStation_FoyerActive, run by the host 4 s after it took the travel save: its quest
        // never reached the guest): kept, and run after the sync load if the host ran it after taking the save.
        if (g_pendingReplays.size() < 256) {
            g_pendingReplays.push_back({seq, std::vector<uint8_t>(p, p + n)});
            Note("replay #%u %s held: host map '%s', here '%s' (run after the sync load unless the save carries it)", seq, path.c_str(),
                 map.c_str(), g_map.c_str());
        }
        return;
    }
    void* script = ResolvePath(path);
    if (!script || !IsA(script, "Script")) {
        ++g_cnt.replayFailed;
        Note("replay #%u %s: no such script here", seq, path.c_str());
        return;
    }
    std::string problems;
    void* msg = BuildMessage(wm, ReadPtr(script, kObjOuter), problems);
    if (!msg) {
        ++g_cnt.replayFailed;
        Note("replay #%u %s: cannot rebuild %s (%s)", seq, path.c_str(), wm.cls.c_str(), problems.c_str());
        return;
    }
    // 2026-12-25 (guest-led 1-Medical): a run a guest caused (its keypad code, switch, pickup) is that guest's scene, where
    // it stands: the guest who typed TwilightFieldsKeypad's code was pulled 305 uu to the host. Only host-caused runs snap.
    if (origin == 0) SceneSnap(script, wm.cls);
    else if (g_set.verbose) Note("replay #%u %s: caused by player %u: no scene snap to the host", seq, path.c_str(), origin);
    if (g_scriptOrigin.size() > 4000) g_scriptOrigin.clear();
    g_scriptOrigin[script] = origin;
    ++g_replaying;
    void* m = msg;
    const bool ok = CallFunction(script, L"execute", &m, sizeof(m));
    --g_replaying;
    if (ok) QueueSpawnChecks(script);
    MaybeQueueGrant(msg, origin, "replay", script);
    DeleteMessageObj(msg);
    if (ok) ++g_cnt.replayed;
    else ++g_cnt.replayFailed;
    Note("replay #%u %s (%s) msg %s origin %u -> %s%s", seq, path.c_str(), LabelOf(script).c_str(), Describe(wm).c_str(), origin,
         ok ? "started" : "FAILED", problems.empty() ? "" : (" [props:" + problems + "]").c_str());
}

// Host: tell every client the policy once (and again after a rejoin / a change).
void UpdatePolicy() {
    static bool wasHosting = false;
    const bool hosting = IsHost() && IsNetActive();
    if (hosting != wasHosting) {
        wasHosting = hosting;
        g_policySentTo.clear();
    }
    if (!IsNetActive()) g_hostPolicy = -1;
    if (!hosting) return;
    std::set<uint8_t> present;
    for (auto& rp : RemotePlayers()) present.insert(rp.id);
    for (uint8_t id : present) {
        if (g_policySentTo.insert(id).second) {
            uint8_t en = g_set.enabled && g_dispatchHooked ? 1 : 0;
            SendMsg(kMsgStoryPolicy, &en, 1, id);
            Log("story: sent StorySync=%u to player %u", en, id);
        }
    }
    for (auto it = g_policySentTo.begin(); it != g_policySentTo.end();)
        it = present.count(*it) ? std::next(it) : g_policySentTo.erase(it);
}

std::string RunningScriptImpl() {
    for (void* s : ScanObjectsOfClass("Script", 20000)) {
        if (!GetBoolProp(s, "bIsExecuting") || ClassInList(ClassOf(s), g_set.localScriptClasses)) continue;
        const std::string label = LabelOf(s);
        return label.empty() ? ObjectName(s) : label;
    }
    return {};
}

void ListScripts(const char* filter) {
    int shown = 0, total = 0;
    for (void* s : ScanObjectsOfClass("Script", 20000)) {
        ++total;
        const std::string path = ObjectPath(s), label = LabelOf(s);
        const int toff = FindPropertyOffset(s, "TriggeredBy");
        const std::string by = toff > 0 ? ReadFString(reinterpret_cast<uint8_t*>(s) + toff) : "";
        void* mc = GetObjectProp(s, "scriptMessageClass");
        const std::string line = path + " label=" + label + " class=" + ClassName(s) + " msg=" + (mc ? ObjectName(mc) : "-") +
                                 " by='" + by + "' enabled=" + std::to_string(GetBoolProp(s, "enabled")) + " running=" +
                                 std::to_string(GetBoolProp(s, "bIsExecuting")) +
                                 (ClassInList(ClassOf(s), g_set.localScriptClasses) ? " [local class]" : "");
        if (filter && *filter) {
            std::string a = line, b = filter;
            for (auto& c : a) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
            for (auto& c : b) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
            if (a.find(b) == std::string::npos) continue;
        }
        if (shown++ < 400) Log("story:   %s", line.c_str());
    }
    Log("story: list: %d of %d scripts shown", shown, total);
}
}  // namespace

// ---- public -------------------------------------------------------------------------------------------
// ---- quest display sync (2026-12-24) -------------------------------------------------------------------------------
// 7-Gauntlet: the host's quest became "Escort the Little Sister" while the guest still showed "Summon a Little Sister".
// The guest's quest only changes when its replay of a script reaches the quest action, and EscortPart waits for a
// movement goal of the escorted sister (a host-run AI) first, so its replay never got there. The host sends its active
// quest once a second when it changes (and every 10 s); a client whose own active quest differs for 5 s takes the
// host's: QuestManager.ActiveQuest is set to that quest object, and the quest it leaves is marked completed.
std::string g_hostQuest, g_hostQuestMap;
std::string g_questPending;  // a quest a skipped quest action would have started here (ClientSkipQuestAhead)
std::string g_hostArrow;     // the host's active quest's ArrowActor (a name), sent with the quest

// 2026-12-26 (7-Gauntlet, after the escorted sister died): the guests' arrow named PlacedGathererVent17, the host's
// PlacedGathererVent7 (each copy picked a vent). With the same quest, a client takes the host's arrow when that actor
// is here (not a pawn: pawn names differ per copy; the escort HUD handles the sister).
std::string ArrowNameOf(const void* q) {
    const int off = q ? FindPropertyOffset(q, "ArrowActor") : -1;
    if (off < 0) return {};
    const auto idx = static_cast<int32_t>(reinterpret_cast<uintptr_t>(ReadPtr(q, off)));
    const auto num = static_cast<int32_t>(reinterpret_cast<uintptr_t>(ReadPtr(q, off + 4)));
    std::string t = NameEntryText(FNameValue{idx, 0});
    if (t.empty() || t == "None") return {};
    if (num > 0) t += std::to_string(num - 1);
    return t;
}
bool CopyName8(void* dst, const void* src) {
    __try {
        memcpy(dst, src, 8);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
uint64_t g_questDiffSince = 0;

void* QuestManagerOf(void* pawn) { return pawn ? GetObjectProp(pawn, "QuestManager") : nullptr; }

void OnQuestMsg(uint8_t from, const uint8_t* p, size_t n) {
    if (from != kToHost || IsHost()) return;
    const std::string t(reinterpret_cast<const char*>(p), n);
    const size_t nlp = t.find('\n');
    if (nlp == std::string::npos) return;
    g_hostQuestMap = t.substr(0, nlp);
    const std::string rest = t.substr(nlp + 1);
    const size_t nl2 = rest.find('\n');
    g_hostQuest = rest.substr(0, nl2);
    g_hostArrow = nl2 == std::string::npos ? std::string() : rest.substr(nl2 + 1);
}

void QuestSync() {
    if (!IsNetActive() || !g_lp.pawn) return;
    static uint64_t last = 0;
    const uint64_t now = NowMs();
    if (now - last < 1000) return;
    last = now;
    void* qm = QuestManagerOf(g_lp.pawn);
    if (!qm) return;
    void* aq = GetObjectProp(qm, "ActiveQuest");
    // 2026-12-26 (7-BossFight guest-led, save load): the host's ActiveQuest was a completed leftover (GettoHigherGround)
    // for a few seconds; the guest took it and marked its own DefeatAtlas completed, so when the host's DefeatAtlas came
    // back the guest's quest stayed done (no arrow, guest idle). A completed quest is not sent (reads as none), and the
    // quest taken from the host is made open again here.
    const std::string mine = aq && GetBoolProp(aq, "Completed") != 1 ? ObjectName(aq) : std::string();
    if (IsHost()) {
        static std::string sent, sentMap;
        static uint64_t sentAt = 0;
        const std::string arrow = mine.empty() ? std::string() : ArrowNameOf(aq);
        static std::string sentArrow;
        if (mine == sent && arrow == sentArrow && g_map == sentMap && now - sentAt < 10000) return;
        sent = mine;
        sentArrow = arrow;
        sentMap = g_map;
        sentAt = now;
        const std::string msg = g_map + "\n" + mine + "\n" + arrow;
        if (msg.size() < 900) SendMsg(kMsgStoryQuest, msg.data(), msg.size(), kToAll, true);
        return;
    }
    // The host's first seconds on a loaded level can name a leftover quest (BossFight: GettoHigherGround for ~7 s
    // before DefeatAtlas): no adoption in the first 15 s on a map.
    static std::string seenMap;
    static uint64_t mapAt = 0;
    if (seenMap != g_map) seenMap = g_map, mapAt = now;
    if (!g_hostQuest.empty() && g_hostQuestMap == g_map && mine == g_hostQuest && !g_hostArrow.empty() && now - mapAt >= 15000) {
        const std::string here = ArrowNameOf(aq);
        static std::string triedFor, diffKey;
        static uint64_t diffSince = 0;
        const std::string key = mine + "|" + g_hostArrow + "|" + here;
        // 05:30 (after a re-summon): the guest's arrow moved to its new sister 2 s before the host's did, and the host's
        // older arrow (a vent) was written over it. Only a lasting difference (3 s) is taken, and never over an arrow
        // that names a pawn here (the escort HUD takes the sister's).
        if (key != diffKey) diffKey = key, diffSince = now;
        void* hereObj = nullptr;
        if (!here.empty())
            for (void* o : FindObjectsOfClass("Actor", here.c_str(), 64))
                if (ObjectName(o) == here) {
                    hereObj = o;
                    break;
                }
        if (here != g_hostArrow && triedFor != key && now - diffSince >= 3000 && !(hereObj && IsA(hereObj, "Pawn"))) {
            triedFor = key;
            void* target = nullptr;
            for (void* o : FindObjectsOfClass("Actor", g_hostArrow.c_str(), 64))
                if (ObjectName(o) == g_hostArrow && ObjectPath(o).find(g_map + ".") == 0) {
                    target = o;
                    break;
                }
            const int off = FindPropertyOffset(aq, "ArrowActor");
            if (target && !IsA(target, "Pawn") && off >= 0) {
                const bool ok = CopyName8(static_cast<uint8_t*>(aq) + off, static_cast<const uint8_t*>(target) + 0x28);
                Log("story: quest sync: %s arrow %s -> %s (the host's) -> %d", mine.c_str(), here.empty() ? "None" : here.c_str(),
                    g_hostArrow.c_str(), ok && ArrowNameOf(aq) == g_hostArrow);
            }
        }
    }
    if (g_hostQuest.empty() || g_hostQuestMap != g_map || mine == g_hostQuest || now - mapAt < 15000) {
        g_questDiffSince = 0;
        return;
    }
    if (!g_questDiffSince) g_questDiffSince = now;
    // The host reached the quest a skipped quest action here would have started: taken at once (no 5 s wait).
    const bool pending = !g_questPending.empty() && g_questPending == g_hostQuest;
    if (now - g_questDiffSince < 5000 && !pending) return;
    if (pending) g_questPending.clear();
    g_questDiffSince = 0;
    void* q = nullptr;
    for (void* o : FindObjectsOfClass("Quest", g_hostQuest.c_str(), 64))
        if (ObjectName(o) == g_hostQuest) {
            q = o;
            break;
        }
    if (!q) {
        static std::string missLogged;
        if (missLogged != g_hostQuest) Log("story: quest sync: the host's quest %s is not loaded here", g_hostQuest.c_str());
        missLogged = g_hostQuest;
        return;
    }
    if (aq && GetBoolProp(aq, "Completed") == 0) SetBoolProp(aq, "Completed", true);
    // 2026-12-26 06:02 (7-Gauntlet): the client skipped ActionInitiateQuest(ElevatorToBoss) (the host decides); taking the
    // host's quest then set an ActiveQuest that was never started here (hidden, not among the top-level quests): no
    // quest, no arrow on both guests. A quest not started here is started the game's way first, without its effect.
    const int hid0 = GetBoolProp(q, "Hidden"), act0 = GetBoolProp(q, "Active");
    if (hid0 == 1 || act0 != 1) {
        bool started = false;
        const int size = FunctionParmsSize(g_lp.pawn, L"InitiateQuest");
        const int nOff = FunctionParamOffset(g_lp.pawn, L"InitiateQuest", "QuestName");
        if (size > 0 && size <= 64 && nOff >= 0) {
            uint8_t parms[64] = {};
            if (CopyName8(parms + nOff, static_cast<const uint8_t*>(q) + 0x28))
                started = CallFunction(g_lp.pawn, L"InitiateQuest", parms, static_cast<size_t>(size));
        }
        // 06:18: started (no longer hidden) but not active: the action's SetAsActiveQuest half, the game's way too.
        const int aSize = FunctionParmsSize(qm, L"SetQuestActive");
        const int aName = FunctionParamOffset(qm, L"SetQuestActive", "QuestName");
        const int aAct = FunctionParamOffset(qm, L"SetQuestActive", "Active");
        if (aSize > 0 && aSize <= 64 && aName >= 0 && aAct >= 0) {
            uint8_t parms[64] = {};
            if (CopyName8(parms + aName, static_cast<const uint8_t*>(q) + 0x28)) {
                parms[aAct] = 1;
                CallFunction(qm, L"SetQuestActive", parms, static_cast<size_t>(aSize));
            }
        }
        if (GetBoolProp(q, "Active") != 1) SetBoolProp(q, "Active", true);
        Log("story: quest sync: %s was not started here (hidden %d, active %d): InitiateQuest -> %d (hidden now %d, active %d)", g_hostQuest.c_str(),
            hid0, act0, started, GetBoolProp(q, "Hidden"), GetBoolProp(q, "Active"));
    }
    const bool reopened = GetBoolProp(q, "Completed") == 1 && SetBoolProp(q, "Completed", false);
    const bool ok = SetObjectProp(qm, "ActiveQuest", q);
    if (reopened) Log("story: quest sync: %s was marked completed here (an earlier sync): open again", g_hostQuest.c_str());
    Log("story: quest sync: active quest %s -> %s (the host's, 5 s apart) -> %d", mine.empty() ? "None" : mine.c_str(),
        g_hostQuest.c_str(), ok);
}

void StartStory() {
    LoadSettings();
    RegisterMsgHandler(kMsgStoryTrigger, &OnTrigger);
    RegisterMsgHandler(kMsgStoryForward, &OnForward);
    RegisterMsgHandler(kMsgStoryExec, &OnExec);
    RegisterMsgHandler(kMsgStoryPolicy, &OnPolicy);
    RegisterMsgHandler(kMsgStoryNote, &OnNote);
    RegisterMsgHandler(kMsgStoryQuest, &OnQuestMsg);
    Log("story: started (messages 160-165)");
}

// Shift 12 (20:43, "something pulls us back like a magnet", every player): the crank wheel's
// ActionForcePlayerMove ran on the host's own controller (level scripts run on the host, whoever used the
// wheel) and through the client snap replay. ShockPlayerController.LatentForcePlayerMove drags the player
// at 500 uu/s towards the marker until it arrives; with TimeOut 0 it never gives up. The marker
// (-5696, 9764, -401) was behind walls for the bots, so bIsForcingPlayerMove stayed 1 for good and every
// step was pulled back. Vanilla force moves start next to the marker and arrive within a second or two.
// A force move that starts far from its marker, or stops getting closer, is ended with the game's own
// StopForcePlayerMove (the latent loop then returns and the script goes on). Runs on every copy.
// 2026-12-25 (7-Gauntlet, pass 2): a save made during an escort part loads without that part's latent actions (its
// ActionPostMovementGoal / vent crawl), so the escorted sister walked to her last goal and stood there for good:
// 20+ minutes with both bots beside her until a manual `!story fire` of the next part. After every level (re)load the
// host watches her: no vent-exit script has run since the load, she has not moved 150 uu in 180 s, and no attacker is
// within 1200 uu (or 10 min still) -> run the escort part after the one her CurrentVent started, with the
// MessageGathererExitedVent the game would send. Once per load. Logged SYNC REPAIR.
void WatchEscortAfterLoad() {
    if (!g_escortArmMs || !IsHost()) return;
    const uint64_t now = NowMs();
    if (g_ventExitExecMs > g_escortArmMs) {
        Note("escort: a vent-exit script ran after the load: no repair needed");
        g_escortArmMs = 0;
        return;
    }
    if (now - g_escortArmMs > 60ull * 60 * 1000) {  // the 08:15 load stalled 29 min later
        g_escortArmMs = 0;
        return;
    }
    static uint64_t nextScan = 0, stillSince = 0;
    static float ref[3] = {};
    static void* refSis = nullptr;
    if (now - g_escortArmMs < 15000 || now < nextScan) return;
    nextScan = now + 2000;
    void* sis = nullptr;
    for (void* a : ScanObjectsOfClass("PlayerEscortedGatherer", 32))
        if (ActorLive(a) && FloatPropOr(a, "Health") > 0.f) sis = a;
    if (!sis) {
        refSis = nullptr;
        return;
    }
    float loc[3];
    if (!ReadActorLocation(sis, loc)) return;
    const float dx = loc[0] - ref[0], dy = loc[1] - ref[1], dz = loc[2] - ref[2];
    if (sis != refSis || dx * dx + dy * dy + dz * dz > 150.f * 150.f) {
        refSis = sis;
        memcpy(ref, loc, sizeof(ref));
        stillSince = now;
        return;
    }
    // 180 s: the first try used 45 s and fired 65 s after the load, while she stood in the BASC ambush (not stalled);
    // re-running the part there restarted it and she stood still for good. The real stall lasted 20+ minutes.
    if (now - stillSince < 180000) return;
    // A fight holds her too (09:41: the repair came during the BASC ambush): wait while a live attacker is within
    // 1200 uu of her, for at most 10 min of stillness.
    if (now - stillSince < 600000) {
        for (void* pw : ScanObjectsOfClass("Pawn", 4000)) {
            if (pw == sis || !ActorLive(pw) || FloatPropOr(pw, "Health") <= 0.f) continue;
            // 2026-12-26: a remote player's body is a Spawned* splicer here; the guest waiting by her (7-Gauntlet after
            // a travel to 7-Science and back) held this repair for 10 min as "an attacker nearby".
            if (PuppetOwnerOf(pw) >= 0) continue;
            const std::string c = ClassName(pw);
            if (c.rfind("Spawned", 0) != 0 || c.find("Gatherer") != std::string::npos || c.find("Camera") != std::string::npos)
                continue;
            float e[3];
            if (!ReadActorLocation(pw, e)) continue;
            const float ex = e[0] - loc[0], ey = e[1] - loc[1], ez = e[2] - loc[2];
            if (ex * ex + ey * ey + ez * ez < 1200.f * 1200.f) return;
        }
    }
    // Once per load: the repair starts the next part, which must not run twice.
    const double stillFor = (now - stillSince) / 1000.0;
    g_escortArmMs = 0;
    void* vent = GetObjectProp(sis, "CurrentVent");
    const std::string ventLabel = vent ? LabelOf(vent) : "";
    if (ventLabel.empty() && g_lastEscortPart.empty()) {
        Note("escort: %s stood still 180 s after the load but has no CurrentVent and no part ran: no repair", ObjectName(sis).c_str());
        return;
    }
    // The part that leaving her CurrentVent started (EscortPart4Mid) is the one the load cut short. Re-running it
    // failed live (09:14-09:22: it begins with the BASC ambush, whose wave was over, and she stood still for good);
    // running the NEXT part (EscortPart<N+1>, what her next vent exit would start) moved her on (08:50 by hand).
    std::vector<void*> ventScripts;
    for (void* sc : ScanObjectsOfClass("Script", 20000))
        if (ObjectName(GetObjectProp(sc, "scriptMessageClass")) == "MessageGathererExitedVent") ventScripts.push_back(sc);
    std::string cur;
    for (void* sc : ventScripts) {
        void* filt = GetObjectProp(sc, "messageFilter");
        const std::string l = LabelOf(sc);
        if (filt && _stricmp(GetNameProp(filt, "VentLabel").c_str(), ventLabel.c_str()) == 0 && l.rfind("EscortPart", 0) == 0 &&
            l.find("BackUp") == std::string::npos)
            cur = l;
    }
    // 2026-12-26: a sister brought back by a travel (7-Science and back) can stand with no CurrentVent, or one no
    // part names: the last escort part the host ran in this session tells where she was.
    if (cur.empty() && !g_lastEscortPart.empty()) {
        Note("escort: %s: her vent '%s' names no part: using the last part the host ran (%s)", ObjectName(sis).c_str(),
             ventLabel.c_str(), g_lastEscortPart.c_str());
        cur = g_lastEscortPart;
    }
    int n = -1;
    if (!cur.empty()) sscanf_s(cur.c_str() + 10, "%d", &n);
    const std::string next = n >= 0 ? "EscortPart" + std::to_string(n + 1) : "";
    int fired = 0;
    for (void* sc : ventScripts) {
        // Not gated on "enabled": EscortPart5 reads 0 after the load (what enables it was cut short too), and running
        // it by hand at 08:50 worked.
        if (next.empty() || _stricmp(LabelOf(sc).c_str(), next.c_str()) != 0) continue;
        void* filt = GetObjectProp(sc, "messageFilter");
        const std::string exitVent = filt ? GetNameProp(filt, "VentLabel") : "";
        WireMsg wm;
        wm.cls = "MessageGathererExitedVent";
        { WireProp wp; wp.name = "GathererLabel"; wp.type = 'n'; wp.val = LabelOf(sis); wm.props.push_back(wp); }
        { WireProp wp; wp.name = "VentLabel"; wp.type = 'n'; wp.val = exitVent; wm.props.push_back(wp); }
        std::string problems;
        void* msg = BuildMessage(wm, ReadPtr(sc, kObjOuter), problems);
        void* m = msg;
        g_escortRepairing = true;
        const bool ok = msg && CallFunction(sc, L"execute", &m, sizeof(m));
        g_escortRepairing = false;
        if (msg) DeleteMessageObj(msg);
        ++fired;
        Note("SYNC REPAIR: escort: %s stood still %.0f s after the load in part %s (vent '%s'): ran the next part %s (%s, exit vent '%s', enabled %d) -> %d %s",
             ObjectName(sis).c_str(), stillFor, cur.c_str(), ventLabel.c_str(), ObjectPath(sc).c_str(), next.c_str(),
             exitVent.c_str(), GetBoolProp(sc, "enabled"), ok, problems.c_str());
    }
    if (!fired) Note("escort: part '%s' (vent '%s'): no next part '%s': no repair", cur.c_str(), ventLabel.c_str(), next.c_str());
}

void WatchForceMove() {
    struct State {
        bool on = false;
        uint64_t start = 0, lastProgress = 0;
        float best = 0.f, first = 0.f;
    };
    static State s;
    void* ctrl = g_lp.controller;
    if (!ctrl || !g_lp.pawn || GetBoolProp(ctrl, "bIsForcingPlayerMove") != 1) {
        s.on = false;
        return;
    }
    const int off = FindPropertyOffset(ctrl, "ForcePlayerMoveTargetLocation");
    if (off < 0) return;
    FVector t{};
    memcpy(&t, reinterpret_cast<uint8_t*>(ctrl) + off, sizeof(t));
    const float dx = t.X - g_lp.location.X, dy = t.Y - g_lp.location.Y, dz = t.Z - g_lp.location.Z;
    const float d = sqrtf(dx * dx + dy * dy + dz * dz);
    const uint64_t now = NowMs();
    if (!s.on) {
        s = State{true, now, now, d, d};
        Note("force move started: target (%.0f, %.0f, %.0f), %.0f uu away", t.X, t.Y, t.Z, d);
    }
    if (d < s.best - 15.f) {
        s.best = d;
        s.lastProgress = now;
    }
    const char* why = nullptr;
    if (s.first > 600.f) why = "started over 600 uu from its marker (not meant for this player)";
    else if (now - s.lastProgress > 2000) why = "no progress towards the marker for 2 s";
    else if (now - s.start > 10000) why = "still running after 10 s";
    if (!why) return;
    const bool ok = CallFunction(ctrl, L"StopForcePlayerMove");
    Note("SYNC REPAIR: force move to (%.0f, %.0f, %.0f) stopped at %.0f uu (started %.0f uu, %.1f s): %s -> %d", t.X, t.Y,
         t.Z, d, s.first, (now - s.start) / 1000.0, why, ok);
    s.on = false;
}

void UpdateStory(float /*dt*/) {
    if (!g_gameThread) g_gameThread = GetCurrentThreadId();
    ++g_frame;
    g_ddepth = 0;  // top level: no dispatch in progress
    g_lp = ReadLocalPlayer();
    const std::string map = CurrentMapName();
    const uint64_t now = NowMs();
    static uintptr_t s_lvlSwap12 = 0;  // same-map reloads too (see LevelSwapped)
    if (LevelSwapped(s_lvlSwap12) | (map != g_map)) {
        g_escortArmMs = now;
        g_map = map;
        g_setupDone = false;
        g_setupDueMs = now + 1000;
        g_localRunning.clear();
        g_hostLastExec.clear();
        g_hostFwdExec.clear();
        g_fwdSent.clear();
        g_trigSeen.clear();
        g_grantQueue.clear();
        g_spawnChecks.clear();
        g_lastWire.clear();
        g_useObj = nullptr;
        g_dropLogged = 0;
        if (g_endGame) Log("story: end-game over: map %s", map.c_str());
        g_endGame = false;
    }
    if (!g_setupDone && g_lp.pawn && now >= g_setupDueMs && IsNetActive() && g_set.enabled) Setup();
    UpdatePolicy();
    WatchForceMove();
    WatchEscortAfterLoad();
    QuestSync();
    TickDeferred();
    g_actionSkipOn = Active();  // clients: host-only actions; every copy: the lift player-action gate
    // Forget finished Local runs (1 s grace: execute only switches state; actions start next tick).
    for (auto it = g_localRunning.begin(); it != g_localRunning.end();) {
        if (now - it->second > 1000 && GetBoolProp(it->first, "bIsExecuting") != 1) it = g_localRunning.erase(it);
        else ++it;
    }
    CheckSpawns();
    // Story plasmid pickups (guestkit.h): one gone here (another player took it: world.cpp hid it) and this player
    // lacks that plasmid -> it is given here too (the story needs it on this level, every player has it).
    static uint64_t s_kitAt = 0;
    if (IsNetActive() && g_lp.pawn && now - s_kitAt > 3000) {
        s_kitAt = now;
        static std::set<std::string> s_given;
        for (auto& [plasmid, label] : StoryKitPickups(map)) {
            const std::string key = map + "|" + plasmid;
            if (s_given.count(key)) continue;
            bool gone = false, seen = false;
            for (void* a : FindObjectsOfClass("PlasmidPickups", "", 64)) {  // cached index, no fresh walk
                if (LabelOf(a) != label || ObjectPath(a).rfind(map + ".", 0) != 0) continue;
                seen = true;
                if (GetBoolProp(a, "bHidden") == 1 || GetBoolProp(a, "bDeleteMe") == 1) gone = true;
            }
            if (!seen || !gone || LoadoutHasPlasmidFamily(plasmid.c_str())) continue;
            void* cls = FindLoadedClass(plasmid.c_str());
            if (!cls) continue;
            s_given.insert(key);
            g_grantQueue.push_back({cls, 1});
            Note("story pickup %s (%s) was taken by another player: %s is given to the local player too", label.c_str(), map.c_str(),
                 plasmid.c_str());
        }
    }
    if (!g_grantQueue.empty() && g_lp.pawn) {
        auto q = g_grantQueue;
        g_grantQueue.clear();
        for (auto& g : q) GrantItem(g.first, g.second);
    }
}

bool StoryCommand(const char* line) {
    if (strncmp(line, "story", 5) != 0 || (line[5] != 0 && line[5] != ' ')) return false;
    const char* arg = line[5] ? line + 6 : "status";
    if (strcmp(arg, "status") == 0 || !*arg) {
        Log("story: StorySync ini=%d host-policy=%d active=%d role=%s map=%s dispatchHook=%d setup=%d log=%d", g_set.enabled,
            g_hostPolicy, Active(), IsHost() ? "host" : "client", g_map.c_str(), g_dispatchHooked, g_setupDone, g_set.verbose);
        Log("story: host exec %u (broadcast %u), fwd run %u / refused %u | client blocked %u, fwd scripts %u, fwd triggers %u, "
            "replayed %u (failed %u), actions skipped %u | local runs %u, puppet triggers blocked %u, items given %u",
            g_cnt.hostExec, g_cnt.broadcast, g_cnt.fwdRun, g_cnt.fwdRefused, g_cnt.clientBlocked, g_cnt.forwarded,
            g_cnt.trigForwarded, g_cnt.replayed, g_cnt.replayFailed, g_cnt.actionsSkipped, g_cnt.local, g_cnt.puppetBlocked,
            g_cnt.granted);
        for (auto& s : g_recent) Log("story:   recent: %s", s.c_str());
        return true;
    }
    if (strcmp(arg, "snap on") == 0 || strcmp(arg, "snap off") == 0) {  // stress tests: players stay spread out
        g_set.sceneSnap = strcmp(arg, "snap on") == 0;
        Log("story: scene snap %s", g_set.sceneSnap ? "on" : "off");
        return true;
    }
    if (strcmp(arg, "log on") == 0 || strcmp(arg, "log off") == 0) {
        g_set.verbose = strcmp(arg, "log on") == 0;
        Log("story: verbose log %s", g_set.verbose ? "on" : "off");
        return true;
    }
    if (strncmp(arg, "list", 4) == 0) {
        ListScripts(arg[4] == ' ' ? arg + 5 : "");
        return true;
    }
    if (strcmp(arg, "sync on") == 0 || strcmp(arg, "sync off") == 0) {
        g_set.enabled = strcmp(arg, "sync on") == 0;
        g_policySentTo.clear();  // host: resend
        if (g_set.enabled && !g_setupDone) g_setupDueMs = 0;
        Log("story: StorySync %s on this copy%s", g_set.enabled ? "on" : "off", IsHost() ? " (sent to clients)" : "");
        return true;
    }
    if (strncmp(arg, "fire ", 5) == 0) {
        // Host test aid / CHEAT (2026-12-23, 1-Medical BotDoorsScript waits for MessagePlayerFinishedHacking, which the
        // hack success path did not send): "!story fire <script name or label> <MessageClass> [Name=value ...]" runs
        // the script with a new message (name-typed props); a host run is broadcast like any other.
        char sname[128] = {}, mcls[128] = {};
        int used = 0;
        if (sscanf_s(arg + 5, "%127s %127s%n", sname, static_cast<unsigned>(sizeof(sname)), mcls, static_cast<unsigned>(sizeof(mcls)), &used) < 2) {
            Log("story: usage !story fire <script> <MessageClass> [Name=value ...]");
            return true;
        }
        void* script = nullptr;
        for (void* sc : ScanObjectsOfClass("Script", 20000))
            if (_stricmp(ObjectName(sc).c_str(), sname) == 0 || _stricmp(LabelOf(sc).c_str(), sname) == 0) {
                script = sc;
                break;
            }
        if (!script) {
            Log("story: fire %s: no such script", sname);
            return true;
        }
        WireMsg wm;
        wm.cls = mcls;
        const char* rest = arg + 5 + used;
        char kv[256];
        int n2 = 0;
        while (sscanf_s(rest, " %255s%n", kv, static_cast<unsigned>(sizeof(kv)), &n2) == 1) {
            rest += n2;
            const char* eq = strchr(kv, '=');
            if (!eq) continue;
            { WireProp wp; wp.name = std::string(kv, static_cast<size_t>(eq - kv)); wp.type = 'n'; wp.val = eq + 1; wm.props.push_back(wp); }
        }
        std::string problems;
        void* msg = BuildMessage(wm, ReadPtr(script, kObjOuter), problems);
        void* m = msg;
        const bool ok = msg && CallFunction(script, L"execute", &m, sizeof(m));
        if (msg) DeleteMessageObj(msg);
        Log("story: CHEAT fire %s (%s) msg %s -> %d %s", ObjectPath(script).c_str(), LabelOf(script).c_str(), Describe(wm).c_str(), ok,
            problems.c_str());
        return true;
    }
    if (strncmp(arg, "rerun ", 6) == 0) {
        // Host test aid: run a level script again with the message of its last synced run (it is
        // broadcast like any host run). Name or label.
        void* script = nullptr;
        for (void* s : ScanObjectsOfClass("Script", 20000))
            if (_stricmp(ObjectName(s).c_str(), arg + 6) == 0 || _stricmp(LabelOf(s).c_str(), arg + 6) == 0) {
                script = s;
                break;
            }
        auto it = script ? g_lastWire.find(ObjectPath(script)) : g_lastWire.end();
        if (!script || it == g_lastWire.end()) {
            Log("story: rerun %s: %s", arg + 6, script ? "no synced run recorded for it on this copy" : "no such script");
            return true;
        }
        std::string problems;
        void* msg = BuildMessage(it->second, ReadPtr(script, kObjOuter), problems);
        void* m = msg;
        const bool ok = msg && CallFunction(script, L"execute", &m, sizeof(m));
        if (msg) DeleteMessageObj(msg);
        Log("story: rerun %s (%s) msg %s -> %d %s", ObjectPath(script).c_str(), LabelOf(script).c_str(), Describe(it->second).c_str(),
            ok, problems.c_str());
        return true;
    }
    Log("story: usage: !story status | log on|off | list [filter] | sync on|off | rerun <script name or label>");
    return true;
}
// Runs a level script with a new message (name-typed props); a host run is broadcast like any other.
bool StoryFireScript(void* script, const char* msgClass, const std::vector<std::pair<std::string, std::string>>& props) {
    if (!script) return false;
    WireMsg wm;
    wm.cls = msgClass;
    for (auto& kv : props) {
        WireProp wp;
        wp.name = kv.first;
        wp.type = 'n';
        wp.val = kv.second;
        wm.props.push_back(wp);
    }
    std::string problems;
    void* msg = BuildMessage(wm, ReadPtr(script, kObjOuter), problems);
    void* m = msg;
    const bool ok = msg && CallFunction(script, L"execute", &m, sizeof(m));
    if (msg) DeleteMessageObj(msg);
    Log("story: CHEAT fire %s (%s) msg %s -> %d %s", ObjectPath(script).c_str(), LabelOf(script).c_str(), Describe(wm).c_str(), ok, problems.c_str());
    return ok;
}
uint32_t StoryExecSeq() { return ExecSeqImpl(); }
void StoryExpectSave(const char* map, uint32_t seq) { ExpectSaveImpl(map, seq); }
void StorySaveLoaded(const std::string& map) { SaveLoadedImpl(map); }
void StoryStateApplyBegin() { ++g_granting; }
void StoryStateApplyEnd() {
    if (g_granting > 0) --g_granting;
}
void StoryEchoBegin() { ++g_echo; }
void StoryEchoEnd() { if (g_echo > 0) --g_echo; }
bool StoryEndGameActive() { return g_endGame; }

std::string StoryRunningScript() { return RunningScriptImpl(); }
}  // namespace coop
