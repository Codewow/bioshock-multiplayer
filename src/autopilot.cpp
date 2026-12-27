#include <deque>
#include <functional>
#include "steamstats.h"
#include "ai.h"
#include "perf.h"
// Autopilot: a testing aid that plays the campaign by itself (host: objectives; guest: follows the
// host), so two local copies can run unattended while co-op sync is checked.
//
// Where the objective comes from (re/packages/classdump/all, re/packages/disasm, re/ini/Quests.ini):
//   - ShockPlayer (the pawn) owns the navigation arrow ("GPS"): GPSDestinationSet (bool),
//     GPSDestinationActor (Actor), GPSDestination (Vector), GPSPathList (array<Actor>: the game's own
//     route for the arrow) and GPSCurrentPathNodeIndex. SetGPSDestinationActor / SetGPSMapRegion are
//     events the native quest code calls; a map region target is a ZoneInfo (TestGPS/SetGPSMapRegion).
//   - ShockPlayer.QuestManager -> QuestManager.ActiveQuest (Quest) -> Quest.ArrowActor (name of an
//     actor in the level, e.g. PathNode119 / ZoneInfo38 / Int_Switch0) + ArrowActorLevelLabel (the
//     map it is in), FriendlyName / ObjectiveDescription (text). Scripts change it through
//     ActionChangeQuestArrowActor, which re-activates the quest (-> the GPS).
//   Priority: manual goto > route file > GPS > quest arrow > exploration > level exit.
//   - Exploration (when the game shows no arrow, e.g. the Lighthouse and the start of Welcome): story
//     trigger volumes that have not fired yet (Scripting.TriggerVolume with TriggerOnlyOnce, not
//     Disabled/AlreadyTriggeredEntered, whose Label is the TriggeredBy of an enabled level Script),
//     usable objects that a Script listens to, story items (AutopilotStoryItems). Level exits: actors
//     whose Label triggers a Script that holds an ActionChangeLevel. Never `open <map>`.
// Path: GPSPathList when the GPS is the target, else A* over NavigationPoint.PathList reachspecs
//   (ReachSpec.End / Distance), else Controller.FindPathToward (engine), else a straight line.
// Movement: rotation + Pawn.Velocity written before the level tick (walking physics does the rest,
//   so triggers are touched normally); AutopilotMove=step uses collision-checked FarMoveActor steps.
// Unstuck tiers (logged): re-path, jump, crouch, short collision-checked teleport along the path,
//   ghost for 3 s, use nearby usables, hard teleport to the next waypoint, give up on the target.
// Interaction: aims at a nearby usable (switches, story panels, pickups; never vending/hacking/
//   containers), then ShockPlayerController.Use() if it has use focus, else DispatchOnUsedEvents.
// Survival: `god` when Controller.bGodMode is off, `DisableVision` (AI stop seeing players).
#include "autopilot.h"
#include "pvpmodes.h"
#include "arena.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <queue>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "autocombat.h"
#include "worldsync.h"
#include "config.h"
#include "combat.h"
#include "engine.h"
#include "puppets.h"
#include "frontend.h"
#include "log.h"
#include "world.h"
#include "net.h"
#include "scripthook.h"
#include "rep.h"
#include "sisters.h"
#include "vending.h"
#include "story.h"

namespace coop {
bool GameSyncSelfFrozen();  // gamesync.cpp
}
namespace coop {
namespace {
// ---- constants --------------------------------------------------------------------------------------
constexpr uintptr_t kObjClass = 0x30;
constexpr uintptr_t kActLocation = 0x1D8;
constexpr uintptr_t kActXLevel = 0xFC;
constexpr uint8_t kPhysWalking = 2, kPhysFalling = 4, kPhysSwimming = 5, kPhysFlying = 6;
constexpr float kR2U = 32768.f / 3.14159265f;

// ---- settings ---------------------------------------------------------------------------------------
struct Settings {
    bool enabled = false;      // Autopilot
    bool god = true;           // AutopilotGod
    float followLeash = 600.f; // AutopilotFollowLeash (follower teleports behind the host beyond this; 0 = off)
    bool noTarget = true;      // AutopilotNoTarget (DisableVision)
    bool explore = true;       // AutopilotExplore
    bool usePickups = true;    // AutopilotUsePickups (any pickup within reach, not only story items)
    bool enginePath = true;    // AutopilotEnginePath (Controller.FindPathToward fallback)
    bool verbose = false;      // AutopilotLog
    int role = 0;              // AutopilotRole: 0 auto (host objective, client follow), 1 objective, 2 follow
    int move = 0;              // AutopilotMove: 0 walk (velocity), 1 step (FarMoveActor)
    float arrive = 96.f;       // AutopilotArriveRadius
    float useRadius = 190.f;   // AutopilotUseRadius
    float followNear = 600.f;  // AutopilotFollowNear
    float followFar = 2500.f;  // AutopilotFollowFar
    std::vector<std::string> storyItems;  // AutopilotStoryItems (class name parts)
    int sisters = 0;           // AutopilotSisters: 0 rescue, 1 harvest, 2 alternate (first rescue)
    float moveAxis = 1200.f;   // AutopilotMoveAxis: aBaseY/aForward held while moving (0 = off)
} g_set;
bool PlacedTarget(void* a);  // a real placed actor, not LevelInfo/Info or the world origin
float g_fleeRunUntil = -1e9f;  // autocombat has no means against the only threats: run (full speed) to the objective
float g_velSet = 300.f;  // AutopilotWalkSpeed / !autopilot velset: horizontal uu/s written before physics (0 = off)

// ---- small helpers ---------------------------------------------------------------------------------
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

float g_now = 0.f;  // seconds since start (game thread)
std::set<std::string> g_failed;

void Fail(const std::string& key, const char* fmt, ...) {
    if (!g_failed.insert(key).second) return;
    char buf[768];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    Log("autopilot: %s", buf);
}

bool EqI(const std::string& a, const std::string& b) { return _stricmp(a.c_str(), b.c_str()) == 0; }
bool HasI(const std::string& hay, const char* needle) {
    std::string a = hay, b = needle;
    for (auto& c : a) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    for (auto& c : b) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return a.find(b) != std::string::npos;
}

FVector Sub(const FVector& a, const FVector& b) { return {a.X - b.X, a.Y - b.Y, a.Z - b.Z}; }
FVector Add(const FVector& a, const FVector& b) { return {a.X + b.X, a.Y + b.Y, a.Z + b.Z}; }
FVector Mul(const FVector& a, float s) { return {a.X * s, a.Y * s, a.Z * s}; }
FVector Up(const FVector& a, float z) { return {a.X, a.Y, a.Z + z}; }
float Len(const FVector& v) { return sqrtf(v.X * v.X + v.Y * v.Y + v.Z * v.Z); }
float Len2D(const FVector& v) { return sqrtf(v.X * v.X + v.Y * v.Y); }
float Dist(const FVector& a, const FVector& b) { return Len(Sub(a, b)); }
float Dist2D(const FVector& a, const FVector& b) { return Len2D(Sub(a, b)); }
bool Finite(const FVector& v) { return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z); }

FVector ActorLoc(const void* a) {
    FVector v{};
    Rd(U(a) + kActLocation, v);
    return v;
}
void* ActorLevel(const void* a) {
    uintptr_t l = 0;
    Rd(U(a) + kActXLevel, l);
    return reinterpret_cast<void*>(l);
}
void* ClassOf(const void* a) {
    uintptr_t c = 0;
    Rd(U(a) + kObjClass, c);
    return reinterpret_cast<void*>(c);
}
float FloatProp(const void* o, const char* n, float def) {
    const int off = o ? FindPropertyOffset(o, n) : -1;
    float v = def;
    return off >= 0 && Rd(U(o) + off, v) ? v : def;
}
bool SetFloatPropAp(void* o, const char* n, float v) {
    const int off = o ? FindPropertyOffset(o, n) : -1;
    return off >= 0 && Wr(U(o) + off, v);
}
int IntProp(const void* o, const char* n, int def) {
    const int off = o ? FindPropertyOffset(o, n) : -1;
    int v = def;
    return off >= 0 && Rd(U(o) + off, v) ? v : def;
}
bool VecProp(const void* o, const char* n, FVector& out) {
    const int off = o ? FindPropertyOffset(o, n) : -1;
    return off >= 0 && Rd(U(o) + off, out);
}
bool SetVecProp(void* o, const char* n, const FVector& v) {
    const int off = o ? FindPropertyOffset(o, n) : -1;
    return off >= 0 && Wr(U(o) + off, v);
}
struct RawArray {
    uintptr_t data;
    int32_t num, max;
};
bool ArrayProp(const void* o, const char* n, RawArray& out) {
    const int off = o ? FindPropertyOffset(o, n) : -1;
    if (off < 0 || !Rd(U(o) + off, out)) return false;
    return out.num >= 0 && out.num <= 100000 && (out.num == 0 || out.data >= 0x10000);
}
std::string FullNameProp(const void* o, const char* name);
bool LabelHas(const void* o, const char* needle) {
    std::string l = FullNameProp(o, "Label"), n = needle;
    for (auto& ch : l) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
    for (auto& ch : n) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
    return !n.empty() && l.find(n) != std::string::npos;
}
std::vector<void*> ObjArray(const void* o, const char* n) {
    std::vector<void*> v;
    RawArray a{};
    if (!ArrayProp(o, n, a)) return v;
    for (int i = 0; i < a.num; ++i) {
        uintptr_t e = 0;
        if (Rd(a.data + i * 4, e) && e) v.push_back(reinterpret_cast<void*>(e));
    }
    return v;
}
// Text of an FName the way ObjectName prints it (Number-1 appended, no separator).
std::string NameText(const FNameValue& n) {
    std::string s = NameEntryText(n);
    if (!s.empty() && n.number > 0) s += std::to_string(n.number - 1);
    return s;
}
std::string FullNameProp(const void* o, const char* name) {
    const int off = o ? FindPropertyOffset(o, name) : -1;
    FNameValue n;
    if (off < 0 || !Rd(U(o) + off, n)) return std::string();
    return NameText(n);
}
// Shift 15 (perf: scan "candidates" 22-50 ms): lower-case text of an FName, cached by its (index, number).
// 2026-12-25: FName slots ARE reused after a LOADGAME (6-Slums: 'ElevatorButton''s index named 'ButterflyMask'), so each
// hit is checked against the table entry's address.
const std::string& LowerNameCached(const FNameValue& n) {
    struct Memo {
        uintptr_t entry;
        std::string text;
    };
    thread_local std::unordered_map<uint64_t, Memo> memo;
    const uint64_t k = (static_cast<uint64_t>(static_cast<uint32_t>(n.index)) << 32) | static_cast<uint32_t>(n.number);
    const uintptr_t entry = NameEntryAddr(n.index);
    auto it = memo.find(k);
    if (it != memo.end() && it->second.entry == entry) return it->second.text;
    if (memo.size() > 200000) memo.clear();
    std::string s = NameText(n);
    for (auto& ch : s) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
    Memo& m = memo[k];
    m.entry = entry;
    m.text = std::move(s);
    return m.text;
}
// Lower(FullNameProp(o, "Label")) and Lower(ObjectName(o)) without building the text each time.
std::string LowerLabelOf(const void* o) {
    const int off = o ? FindPropertyOffset(o, "Label") : -1;
    FNameValue n;
    if (off < 0 || !Rd(U(o) + off, n)) return std::string();
    return LowerNameCached(n);
}
std::string LowerObjName(const void* o) {
    FNameValue n;
    if (!o || !Rd(U(o) + 0x28, n)) return std::string();  // UObject.Name (engine.cpp kObjName)
    return LowerNameCached(n);
}
std::vector<std::string> NameArray(const void* o, const char* name) {
    std::vector<std::string> out;
    RawArray a{};
    if (!ArrayProp(o, name, a)) return out;
    for (int i = 0; i < a.num && i < 64; ++i) {
        FNameValue n;
        if (Rd(a.data + i * 8, n)) out.push_back(NameText(n));
    }
    return out;
}
std::string StrProp(const void* o, const char* n) {
    RawArray s{};
    if (!ArrayProp(o, n, s) || s.num <= 0) return std::string();
    std::string out;
    for (int i = 0; i < s.num && i < 512; ++i) {
        wchar_t c = 0;
        if (!Rd(s.data + i * 2, c) || !c) break;
        out += c < 128 ? static_cast<char>(c) : '?';
    }
    return out;
}
std::vector<std::string> SplitLabels(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == ',' || c == ';' || c == ' ' || c == '\t' || c == '|') {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}
std::string Lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}
std::string V3(const FVector& v) {
    char b[64];
    snprintf(b, sizeof(b), "(%.0f, %.0f, %.0f)", v.X, v.Y, v.Z);
    return b;
}

// A cached actor pointer is used only while its class pointer is unchanged (guards against an actor
// that was destroyed and collected).
struct ActorRef {
    void* a = nullptr;
    void* cls = nullptr;
    bool Valid() const { return a && cls && ClassOf(a) == cls && GetBoolProp(a, "bDeleteMe") != 1; }
};
ActorRef MakeRef(void* a) { return ActorRef{a, a ? ClassOf(a) : nullptr}; }

// Actor.FastTrace(TraceEnd, optional TraceStart) -> bool (true = no world geometry in between).
bool FastTrace(void* actor, const FVector& end, const FVector& start, bool& clear) {
    {   // PvP test 2026-12-22: the script FastTrace through ProcessEvent never ran; the C++ helper directly.
        const int r = NativeFastTrace(actor, &end.X, &start.X);
        if (r >= 0) {
            clear = r == 1;
            return true;
        }
    }
    static int parms = -2;
    if (parms == -2) parms = actor ? FunctionParmsSize(actor, L"FastTrace") : -2;
    if (!actor || parms != 28) {
        if (actor) Fail("trace", "Actor.FastTrace unavailable (parms %d): no line-of-sight checks", parms);
        return false;
    }
    uint8_t p[28] = {};
    memcpy(p, &end, 12);
    memcpy(p + 12, &start, 12);
    if (!CallFunction(actor, L"FastTrace", p, sizeof(p))) return false;
    uint32_t r = 0;
    memcpy(&r, p + 24, 4);
    clear = (r & 1) != 0;
    return true;
}
// FastTrace through ProcessEvent never reads clear in this build; Actor.Trace (autocombat) decides.
bool Visible(void* pawn, const FVector& from, const FVector& to) {
    bool clear = false;
    if (FastTrace(pawn, to, from, clear) && clear) return true;
    return TraceClear(pawn, from, to);
}

// ---- state ------------------------------------------------------------------------------------------
enum class Role { Objective, Follow };
enum class TKind { None, Manual, Route, Gps, Quest, Explore, Exit, Follow };
const char* KindName(TKind k) {
    switch (k) {
        case TKind::None: return "none";
        case TKind::Manual: return "goto";
        case TKind::Route: return "route";
        case TKind::Gps: return "gps";
        case TKind::Quest: return "quest";
        case TKind::Explore: return "explore";
        case TKind::Exit: return "exit";
        case TKind::Follow: return "follow";
    }
    return "?";
}
struct Target {
    TKind kind = TKind::None;
    ActorRef actor;
    FVector loc{};
    void* zone = nullptr;  // ZoneInfo target: arrived when the pawn is in that zone
    std::string name;      // display
    std::string key;       // identity (objective changes when the key changes)
    bool usable = false, volume = false;
};

bool g_on = false;
Role g_role = Role::Objective;
std::string g_map;
void* g_lastPawn = nullptr;
float g_pawnAge = 0.f;

// navigation graph
struct Node {
    ActorRef ref;
    FVector p{};
    void* zone = nullptr;
    std::vector<std::pair<int, float>> e;
};
std::vector<Node> g_nodes;
// ReachSpec.reachFlags per edge (UE2: 1 walk, 2 fly, 4 swim, 8 jump, 16 door, 32 special, 64 ladder,
// 128 proscribed, 256 forced, 512 player only).
std::map<std::pair<int, int>, int> g_edgeFlags;
std::map<std::pair<int, int>, int> g_edgeHeight;  // ReachSpec.CollisionHeight per edge (shift 9: crawl spaces)
std::string ReachFlagsStr(int f) {
    static const char* names[] = {"walk", "fly", "swim", "jump", "door", "special", "ladder", "proscribed", "forced", "playeronly"};
    std::string out;
    for (int i = 0; i < 10; ++i)
        if (f & (1 << i)) out += (out.empty() ? "" : "+") + std::string(names[i]);
    char raw[24];
    snprintf(raw, sizeof raw, "0x%x", f);
    return f < 0 ? std::string("?") : std::string(raw) + " (UE2 names: " + (out.empty() ? "none" : out) + ")";
}
std::unordered_map<void*, int> g_nodeIdx;
bool g_graphTried = false;
std::map<std::pair<int, int>, float> g_edgePenalty;
std::map<int, float> g_nodePenalty;
struct BadStart { int node; FVector from; float at; };
std::vector<BadStart> g_badStarts;  // shift 13: start nodes the pawn got stuck walking to (see AStar)
// 2026-12-25 (7-BossFight pass 2): after Fontaine's knockback the host landed by a lower-floor node near his drain
// spot; A* ended every plan there and the last leg (274 uu up to Marker1, no nav node on the platform) could not be
// walked, so seats 4-9 were missed. A goal node the pawn got stuck leaving for the target is not a goal for that
// target for 5 min.
struct BadGoal { int node; std::string key; float at; };
std::vector<BadGoal> g_badGoals;

// scan cache
struct Cand {
    ActorRef ref;
    FVector p{};
    std::string name;
    int kind = 0;  // 0 trigger volume, 1 story usable, 2 exit, 3 story breakable
};
std::vector<ActorRef> g_usables;
std::vector<Cand> g_cands;
std::vector<ActorRef> g_hiddenStory;
// Story breakables: visible ReactiveActors a level script listens to that tell the scripting system
// when they are destroyed (the Medical debris a TK-thrown grenade clears, ice that Incineration
// melts). The autopilot cannot aim plasmids: it deals the damage directly when it is next to one.
std::set<void*> g_breakable;
std::map<void*, int> g_breakHits;
std::set<void*> g_storyUsable;  // usables a level script listens to (switches, story panels)  // story usables that are hidden for now (the radio before Atlas calls)
float g_scanAt = -1e9f;
std::set<void*> g_used;
std::set<void*> g_volFlown;  // trigger volumes "reached" without firing, flown into once
bool CanBeUsedNow(void* obj);
float g_drainHoldUntil = 0.f;  // shift 20: still while draining Fontaine
bool g_atlasOut = false;  // shift 20: Fontaine seen out of his chair since the last look
// Shift 20: the Fontaine fight (7-BossFight): his pawn while alive in this level, looked up once a second.
void* FontaineNow(const LocalPlayer& p) {
    static float at = -10.f;
    static void* f = nullptr;
    if (g_now - at < 1.f && (!f || ClassOf(f))) return f;
    at = g_now;
    f = nullptr;
    if (!p.pawn) return f;
    for (void* a : FindObjectsOfClass("Atlas", "", 8))
        if (ActorLevel(a) == ActorLevel(p.pawn) && GetBoolProp(a, "bDeleteMe") != 1 && FloatProp(a, "Health", 0.f) > 0.f) f = a;
    return f;
}
std::map<void*, int> g_useFails;  // uses that did nothing (CanBeUsedNow=false): retried, at most 6 times
std::map<void*, float> g_useFailAt;  // ... not before 20 s later; meanwhile nearby story triggers come first
std::map<std::string, float> g_blacklist;  // target key -> until (g_now)
std::set<std::string> g_arrivedKeys;       // GPS/quest objectives already reached (until they change)
std::map<std::string, std::pair<float, void*>> g_nameCache;  // object name -> (when, actor)

// Crouch the way the crouch key does: PlayerWalking.ProcessMove calls Pawn.ShouldCrouch(bDuck != 0) every
// tick, so Pawn.bWantsToCrouch alone is reset at once (shift 9: heartbeats showed crouched=0 wantsCrouch=0
// right after the crouch tier set it). Controller.bDuck (byte) is what holds.
bool SetCrouch(void* pawn, void* controller, bool on) {
    bool ok = SetBoolProp(pawn, "bWantsToCrouch", on);
    if (controller) {
        const int off = FindPropertyOffset(controller, "bDuck");
        if (off >= 0) ok = Wr(reinterpret_cast<uintptr_t>(controller) + off, static_cast<uint8_t>(on ? 1 : 0)) && ok;
    }
    return ok;
}
// path
std::vector<FVector> g_path;
std::vector<int> g_pathNodes;  // node index per waypoint, -1 if none
// Flags of the edge into waypoint `wp` (from the previous node), -1 if unknown.
int PathEdgeFlags(size_t wp) {
    if (wp == 0 || wp >= g_pathNodes.size() || g_pathNodes[wp - 1] < 0 || g_pathNodes[wp] < 0) return -1;
    auto it = g_edgeFlags.find({g_pathNodes[wp - 1], g_pathNodes[wp]});
    return it == g_edgeFlags.end() ? -1 : it->second;
}
int PathEdgeHeight(size_t wp) {
    if (wp == 0 || wp >= g_pathNodes.size() || g_pathNodes[wp - 1] < 0 || g_pathNodes[wp] < 0) return -1;
    auto it = g_edgeHeight.find({g_pathNodes[wp - 1], g_pathNodes[wp]});
    return it == g_edgeHeight.end() ? -1 : it->second;
}
size_t g_wp = 0;
std::string g_pathSrc;
float g_pathLen = 0.f;
FVector g_pathGoal{};
float g_smoothAt = 0.f, g_planAt = -1e9f;

Target g_target;
float g_targetSince = 0.f, g_chooseAt = -1e9f;
std::string g_explKey;  // current exploration choice (kept until reached/blacklisted)

// stuck handling
FVector g_stuckRef{};
float g_stuckWin = 0.f, g_stuckTime = 0.f;
int g_tier = 0, g_episodes = 0, g_stuckEvents = 0, g_noSlideEpisodes = 0;
float g_stepUntil = -1.f;  // step moves are a temporary fallback (not real physics)
float g_crouchLeft = 0.f, g_ghostLeft = 0.f, g_exitWait = 0.f;
FVector g_crouchFrom{};       // where an unstuck crouch began
std::map<std::string, std::vector<FVector>> g_crawlSpots;  // per map: where crouching got the pawn moving again
float g_crouchTotal = 0.f;    // seconds crouched in this low section
bool g_crouchLogged = false;
// Ghost travel budget: a ghost hop is for one geometry snag, not a way across the level (shift 3
// logs: "ghost over" 11000-14000 uu from where the hop began, through bulkheads).
float g_ghostBudget = 0.f, g_ghostMoved = 0.f;
FVector g_ghostFrom{};
// Shift 10 cheat budget (19:49-19:50 chained 400 uu tier-4 steps climbed out of the core pit = the banned long
// flight in pieces): at most 2 movement cheats (tier-4 step, tier-5 ghost, tier-7 step, ghost-flight) per 60 s
// and 800 uu of their summed displacement per 5 min. Beyond that the target is set aside / re-planned.
// Shift 11: kept in wall-clock seconds and in <game dir>\coop_cheat_budget_<host|guest>.txt, so a relaunch
// does not reset it (20:10:38-20:10:50 two steps right after a relaunch went over the 5-min sum).
struct CheatMove { double at; float dist; };
std::deque<CheatMove> g_cheatMoves;
std::wstring GameDir();
double WallNow() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return static_cast<double>((static_cast<unsigned long long>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) / 1e7;
}
// Shift 16: per client name (Guest, Guest2, Guest3 on one PC shared coop_cheat_budget_guest.txt, so each
// copy's moves spent the others' budget: 23:06 the guest was wedged with "3 in the last 60 s").
std::wstring LocalFileTag() {
    if (IsHost()) return L"host";
    std::wstring t = L"guest";
    const std::string& n = Cfg().playerName;
    if (!n.empty() && _stricmp(n.c_str(), "Guest") != 0)
        for (char c : n) t += (isalnum(static_cast<unsigned char>(c)) ? static_cast<wchar_t>(c) : L'_');
    return t;
}
std::wstring CheatBudgetFile() { return GameDir() + L"\\coop_cheat_budget_" + LocalFileTag() + L".txt"; }
void CheatBudgetLoad() {
    static std::wstring loaded;
    const std::wstring f = CheatBudgetFile();
    if (loaded == f) return;
    loaded = f;
    g_cheatMoves.clear();
    if (FILE* fp = _wfopen(f.c_str(), L"r")) {
        double at = 0;
        float d = 0;
        const double now = WallNow();
        while (fscanf(fp, "%lf %f", &at, &d) == 2)
            if (now - at <= 300.0) g_cheatMoves.push_back({at, d});
        fclose(fp);
    }
    if (!g_cheatMoves.empty()) Log("autopilot: cheat budget: %u move(s) of the last 5 min carried over from before the relaunch", static_cast<unsigned>(g_cheatMoves.size()));
}
// Shift 13 (approved): ONE tier-4 step (400 uu, door rules as always) past the budget in the first 2 min after a load,
// when the pawn is stuck there (the 20:09 save started every reload wedged beside a Vita-Chamber).
extern float g_pawnAge;
bool UnwedgeAllowed(const LocalPlayer& p) {
    static void* usedFor = nullptr;
    if (g_pawnAge > 120.f || usedFor == p.pawn) return false;
    usedFor = p.pawn;
    Log("autopilot: CHEAT unwedge: one tier-4 step past the cheat budget, %.0f s after the load (stuck at %s)", g_pawnAge, V3(p.location).c_str());
    return true;
}
bool CheatBudgetOk(float want, const char* what) {
    CheatBudgetLoad();
    const double now = WallNow();
    while (!g_cheatMoves.empty() && now - g_cheatMoves.front().at > 300.0) g_cheatMoves.pop_front();
    int last60 = 0;
    float sum = 0.f;
    for (auto& c : g_cheatMoves) {
        sum += c.dist;
        if (now - c.at <= 60.0) ++last60;
    }
    // Shift 13 (approved by the coordinator): 3 moves per 60 s, 1200 uu per 5 min (was 2 / 800).
    if (last60 >= 3 || sum + want > 1200.f) {
        static double saidAt = 0;
        if (now - saidAt > 10.0) {
            saidAt = now;
            Log("autopilot: cheat budget: no %s (%d in the last 60 s, %.0f uu in 5 min + %.0f > 1200)", what, last60, sum, want);
        }
        return false;
    }
    return true;
}
void CheatSpent(float dist) {
    CheatBudgetLoad();
    const double now = WallNow();
    g_cheatMoves.push_back({now, dist});
    if (FILE* fp = _wfopen(CheatBudgetFile().c_str(), L"w")) {
        for (auto& c : g_cheatMoves)
            if (now - c.at <= 300.0) fprintf(fp, "%.3f %.1f\n", c.at, c.dist);
        fclose(fp);
    }
}
FVector g_stuckSpot{};      // where the current stuck episode began
float g_recoverTime = 0.f;  // moving again since (a short hop does not end the episode)
bool g_ghosting = false;
bool g_flying = false;                    // ghosting straight to the target (no progress by walking)
float g_bestDist = 1e9f, g_bestAt = 0.f;  // closest the pawn got to the target, and when
bool g_waitLogged = false;
float g_settle = 0.f;  // stand still after a story use (let the scene / door play out)
// Level scripts that are executing, and since when (-1e9: already running when the pawn appeared,
// i.e. ambient). A script that started because of what this copy just did (a story use, a reached
// trigger; for the follower: anything) holds the autopilot for up to 15 s: the plasmid scene's
// ActionForcePlayerMove / root-motion fall break when the pawn walks or teleports away meanwhile.
std::map<void*, float> g_runSince;
float g_runScanAt = -1e9f, g_storyActAt = -1e9f, g_noControl = 0.f;
std::string g_busyLogged;

// use
struct UseState {
    ActorRef obj;
    float t = 0.f;
    bool active = false;
    std::string why;
} g_use;
float g_useScanAt = 0.f;
int g_uses = 0;

// manual / route
bool g_manual = false;
FVector g_manualLoc{};
std::vector<FVector> g_route;
size_t g_routeIdx = 0;
// Route file sections (2026-12-23, 1-Welcome): points before any "@quest <Id>" line are walked at the level start;
// a "@quest <Id>" section is walked once when that quest becomes the active one (an area the nav graph does not join).
struct RouteSection {
    std::string quest;
    std::vector<FVector> pts;
    bool used = false;
};
std::vector<RouteSection> g_routeSecs;
std::vector<FVector> g_backPts;  // follower: route waypoints walked toward the host (no nav path)
size_t g_backIdx = 0;
void RouteForQuest(const std::string& quest, const FVector& at);
void BreakBlockageAhead(const LocalPlayer& p);
std::string DamageActor(const LocalPlayer& p, void* o, const char* setName, float atten, void* damager = nullptr);
extern std::set<void*> g_stateWaiting;

float g_hbAt = 0.f, g_surviveAt = -1e9f, g_visionAt = -1e9f;
float g_distAtHb = 0.f;
int g_levels = 0;

// ---- settings / files -------------------------------------------------------------------------------
std::wstring GameDir() {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring d = exe;
    return d.substr(0, d.find_last_of(L"\\/"));
}
std::wstring RoutePath(const std::string& map) {
    return GameDir() + L"\\coop_autopilot_" + std::wstring(map.begin(), map.end()) + L".txt";
}
void LoadRoute() {
    g_route.clear();
    g_routeIdx = 0;
    g_routeSecs.clear();
    g_backPts.clear();
    g_backIdx = 0;
    FILE* f = nullptr;
    if (_wfopen_s(&f, RoutePath(g_map).c_str(), L"r") != 0 || !f) return;
    char line[256];
    g_routeSecs.push_back(RouteSection{});
    while (fgets(line, sizeof(line), f)) {
        char q[128] = {};
        if (sscanf_s(line, " @quest %127s", q, static_cast<unsigned>(sizeof(q))) == 1) {
            g_routeSecs.push_back(RouteSection{q, {}, false});
            continue;
        }
        FVector v{};
        if (sscanf_s(line, "%f %f %f", &v.X, &v.Y, &v.Z) == 3) g_routeSecs.back().pts.push_back(v);
    }
    fclose(f);
    g_route = g_routeSecs[0].pts;
    g_routeSecs[0].used = true;
    std::string secs;
    for (size_t i = 1; i < g_routeSecs.size(); ++i)
        secs += " " + g_routeSecs[i].quest + "(" + std::to_string(g_routeSecs[i].pts.size()) + ")";
    Log("autopilot: route file for %s: %u waypoints at the start; quest sections:%s", g_map.c_str(), static_cast<unsigned>(g_route.size()),
        secs.empty() ? " none" : secs.c_str());
}
void RouteForQuest(const std::string& quest, const FVector& at) {
    for (auto& sec : g_routeSecs)
        if (!sec.used && !sec.quest.empty() && _stricmp(sec.quest.c_str(), quest.c_str()) == 0) {
            sec.used = true;
            // From the waypoint nearest the player: a save loaded mid-quest (16:10, in the tunnel) sent the host 5,243 uu
            // back to the section's first waypoint. Every waypoint over 3000 uu away: the player is past it, not used.
            size_t bi = 0;
            float bd = 1e30f;
            for (size_t i = 0; i < sec.pts.size(); ++i)
                if (Dist(sec.pts[i], at) < bd) bd = Dist(sec.pts[i], at), bi = i;
            if (bd > 3000.f) {
                Log("autopilot: route file %s: quest %s section not used: its nearest waypoint is %.0f uu away", g_map.c_str(), quest.c_str(), bd);
                return;
            }
            g_route = sec.pts;
            g_routeIdx = bi;
            Log("autopilot: route file %s: quest %s section, %u waypoints, from #%u (%.0f uu)", g_map.c_str(), quest.c_str(),
                static_cast<unsigned>(g_route.size()), static_cast<unsigned>(bi), bd);
            return;
        }
}

// A route file waypoint of this map within 350 uu (and 160 uu of height) of `at`: hand-placed, so a walkable spot.
bool NearRoutePoint(const FVector& at) {
    for (const auto& sec : g_routeSecs)
        for (const auto& v : sec.pts) {
            const float dx = v.X - at.X, dy = v.Y - at.Y;
            if (dx * dx + dy * dy < 350.f * 350.f && fabsf(v.Z - at.Z) < 160.f) return true;
        }
    return false;
}

std::string g_leader;  // shift 13: leader mode (a player name; empty = off)
float g_stallSecs = 60.f;  // shift 14: [Autopilot] StallSeconds
void LoadSettings() {
    const std::wstring ini = ConfigPath();
    auto I = [&](const wchar_t* k, int d) { return static_cast<int>(GetPrivateProfileIntW(L"Coop", k, d, ini.c_str())); };
    auto S = [&](const wchar_t* k, const wchar_t* d) {
        wchar_t buf[1024];
        GetPrivateProfileStringW(L"Coop", k, d, buf, 1024, ini.c_str());
        char out[1024];
        WideCharToMultiByte(CP_UTF8, 0, buf, -1, out, sizeof(out), nullptr, nullptr);
        return std::string(out);
    };
    g_set.enabled = I(L"Autopilot", 0) != 0;
    g_set.god = I(L"AutopilotGod", 1) != 0;
    AutoCombatLoadSettings();
    // Combat on: the enemies must see the players (no DisableVision); god mode stays on.
    g_set.noTarget = !AutoCombatEnabled() && I(L"AutopilotNoTarget", 1) != 0;
    g_set.explore = I(L"AutopilotExplore", 1) != 0;
    g_set.usePickups = I(L"AutopilotUsePickups", 1) != 0;
    g_set.enginePath = I(L"AutopilotEnginePath", 1) != 0;
    g_set.verbose = I(L"AutopilotLog", 0) != 0;
    const std::string role = Lower(S(L"AutopilotRole", L"auto"));
    g_set.role = role == "objective" ? 1 : (role == "follow" || role == "guest") ? 2 : 0;
    g_set.move = Lower(S(L"AutopilotMove", L"walk")) == "step" ? 1 : 0;
    g_set.arrive = static_cast<float>(I(L"AutopilotArriveRadius", 96));
    g_set.useRadius = static_cast<float>(I(L"AutopilotUseRadius", 190));
    g_set.followNear = static_cast<float>(I(L"AutopilotFollowNear", 600));
    g_set.followFar = static_cast<float>(I(L"AutopilotFollowFar", 2500));
    g_set.moveAxis = static_cast<float>(I(L"AutopilotMoveAxis", 1200));
    // Walk speed (uu/s, 0 = the game's own ~125): written into Pawn.Velocity before physics; physics keeps
    // it (measured ~296 at 300). Shift 7, 15:44.
    g_velSet = static_cast<float>(I(L"AutopilotWalkSpeed", 300));
    g_set.followLeash = static_cast<float>(I(L"AutopilotFollowLeash", 600));
    g_set.storyItems = SplitLabels(S(L"AutopilotStoryItems", L"Wrench,Plasmid,Radio,Key,Camera,Code,Rose,Photo,Diary,LogPickup"));
    const std::string sis = Lower(S(L"AutopilotSisters", L"rescue"));
    g_set.sisters = sis == "harvest" ? 1 : sis == "alternate" ? 2 : 0;
    // Shift 13 leader mode (user: "I can lead. Have them follow me and help fight."): [Autopilot] Leader=<name>
    // (or [Coop] AutopilotLeader=): every bot copy, the host too, follows that player. Empty = off.
    {
        wchar_t buf[128];
        GetPrivateProfileStringW(L"Autopilot", L"Leader", L"", buf, 128, ini.c_str());
        char out[128];
        WideCharToMultiByte(CP_UTF8, 0, buf, -1, out, sizeof(out), nullptr, nullptr);
        g_leader = out;
        if (g_leader.empty()) g_leader = S(L"AutopilotLeader", L"");
        if (EqI(g_leader, "off")) g_leader.clear();
        if (!g_leader.empty()) Log("autopilot: leader mode: following player '%s'", g_leader.c_str());
        // Shift 14 (user: "increase stall checks to 60 seconds"): progress watchdog window.
        g_stallSecs = static_cast<float>(GetPrivateProfileIntW(L"Autopilot", L"StallSeconds", 60, ini.c_str()));
        if (g_stallSecs < 20.f) g_stallSecs = 20.f;
        Log("autopilot: progress watchdog: StallSeconds=%.0f (warning + alternative), %.0f s escalation", g_stallSecs, 2.f * g_stallSecs);
    }
    Log("autopilot: settings Autopilot=%d role=%s move=%s god=%d notarget=%d explore=%d pickups=%d enginepath=%d "
        "arrive=%.0f use=%.0f follow=%.0f/%.0f",
        g_set.enabled, g_set.role == 1 ? "objective" : g_set.role == 2 ? "follow" : "auto", g_set.move ? "step" : "walk",
        g_set.god, g_set.noTarget, g_set.explore, g_set.usePickups, g_set.enginePath, g_set.arrive, g_set.useRadius,
        g_set.followNear, g_set.followFar);
}

void PickRole() {
    if (g_set.role == 1) g_role = Role::Objective;
    else if (g_set.role == 2) g_role = Role::Follow;
    else g_role = IsHost() ? Role::Objective : Role::Follow;
    if (!g_leader.empty()) g_role = Role::Follow;  // leader mode: every bot follows the leader
}

// ---- reset ------------------------------------------------------------------------------------------
void ResetStuck(const FVector& at) {
    g_stuckRef = at;
    g_stuckWin = 0.f;
    g_stuckTime = 0.f;
    g_tier = 0;
    g_recoverTime = 0.f;
}
extern std::vector<uint8_t> g_pathFlags;
void ClearPath() {
    g_pathFlags.clear();
    g_path.clear();
    g_pathNodes.clear();
    g_wp = 0;
    g_pathLen = 0.f;
    g_pathSrc.clear();
}
void EndGhost(void* pawn);
extern ActorRef g_gatePursuit;
extern std::vector<ActorRef> g_gates;
extern std::string g_gateName;
// Nodes penalized next to a gate found locked, per gate: lifted again once the gate is open (4-Recreation
// 13:40: the entrance blast doors opened after Cohen's line, and the route still avoided them).
std::map<void*, std::vector<int>> g_gatePen;
// A gate whose unlock trigger was reached but that is still locked: its script waits for a story event
// (4-Recreation: the crawler ambush and Cohen's "come in" line). The autopilot waits near it.
ActorRef g_waitGate;
float g_waitGateSince = 0.f, g_waitGateLog = -1e9f;
std::string g_waitGateQuest;
ActorRef g_pursuitGate;  // the gate g_gatePursuit opens
std::string g_gateScripts;  // the scripts that unlock it (IceMeltScript...)
bool GateClosed(void* g);
bool GateLocked(void* g);
void PenalizeSealedDoors();
extern std::set<void*> g_storyDevices;
bool CallBoolFn(void* o, const wchar_t* fn, bool& out);
// How far from its origin a trigger fires (TriggerRadius: CollisionRadius; 0 for others).
float TriggerReach(void* a) {
    if (!a || IsA(a, "Pawn")) return 0.f;
    float r = FloatProp(a, "CollisionRadius", 0.f);
    if (!(r > 0.f && r < 5000.f)) r = FloatProp(a, "Radius", 0.f);
    return r > 0.f && r < 5000.f ? r : 0.f;
}
void StartGateWait(void* g) {
    if (g_waitGate.a != g) g_waitGateSince = g_now;
    g_waitGate = MakeRef(g);
    g_waitGateLog = -1e9f;
}
void Penalize(const char* why);
int g_arcadiaVisits = 0;  // 3-Arcadia is visited twice: to the market first, then to Fort Frolic
std::string g_prevMap;     // the level we came from: its exits and "To<Level>Door"s lead back
// "2-SubBay" -> "subbay": how transition doors name it (ToSubBayDoor, ToArcadiaDoor).
std::string MapStem(const std::string& m) {
    std::string out;
    for (char c : m.substr(m.find('-') == std::string::npos ? 0 : m.find('-') + 1)) out += static_cast<char>(tolower(c));
    return out;
}
bool LeadsBack(void* a) {
    if (g_prevMap.empty() || !a) return false;
    const std::string cls = Lower(ClassName(a));
    return cls.rfind("to", 0) == 0 && cls.find(MapStem(g_prevMap)) != std::string::npos;
}
void ResetContainerState();
void ResetForMap(const std::string& map) {
    if (!g_map.empty() && map != g_map && !map.empty()) {
        ++g_levels;
        Log("autopilot: level change '%s' -> '%s' (level #%d this run)", g_map.c_str(), map.c_str(), g_levels);
    }
    if (EqI(map, "3-Arcadia") && !EqI(g_map, map)) ++g_arcadiaVisits;
    if (!g_map.empty() && !map.empty() && !EqI(g_map, map)) g_prevMap = g_map;
    g_map = map;
    g_nodes.clear();
    g_nodeIdx.clear();
    g_graphTried = false;
    g_edgePenalty.clear();
    g_nodePenalty.clear();
    g_badStarts.clear();
    g_usables.clear();
    g_storyDevices.clear();
    g_cands.clear();
    g_scanAt = -1e9f;
    g_used.clear();
    g_useFails.clear();
    g_volFlown.clear();
    g_useFailAt.clear();
    g_breakable.clear();
    g_breakHits.clear();
    g_stateWaiting.clear();
    g_gatePursuit = ActorRef{};
    g_gates.clear();
    g_gatePen.clear();
    g_waitGate = ActorRef{};
    g_blacklist.clear();
    g_arrivedKeys.clear();
    g_nameCache.clear();
    ResetContainerState();
    ClearPath();
    g_target = Target{};
    g_explKey.clear();
    g_use = UseState{};
    g_ghosting = false;
    g_ghostLeft = g_crouchLeft = g_exitWait = g_settle = 0.f;
    g_runSince.clear();
    g_runScanAt = g_storyActAt = -1e9f;
    g_lastPawn = nullptr;
    g_pawnAge = 0.f;
    g_manual = false;
    g_surviveAt = g_visionAt = -1e9f;
    if (!map.empty()) LoadRoute();
    if (g_on && g_set.role == 0) PickRole();  // a client knows it is one by now
}

// ---- navigation graph -------------------------------------------------------------------------------
void* ZoneOf(const void* a) {
    const int off = a ? FindPropertyOffset(a, "Region") : -1;
    uintptr_t z = 0;
    return off >= 0 && Rd(U(a) + off, z) ? reinterpret_cast<void*>(z) : nullptr;
}

// Shift 20 (coordinator; 7-Gauntlet 03:35-03:41): the edge PatrolPoint12 -> FloorPoint345 cannot be walked; the
// host (and Guest2) wedged on it again after every re-plan and restart. An edge left out after 3 wedges is saved
// per map in coop_bad_edges.txt (map|from|to, node names) and left out again whenever the graph is built.
std::wstring GameDir();
std::wstring BadEdgesFile() { return GameDir() + L"\\coop_bad_edges.txt"; }
void LoadBadEdges() {
    FILE* f = nullptr;
    if (_wfopen_s(&f, BadEdgesFile().c_str(), L"r") != 0 || !f) return;
    std::unordered_map<std::string, int> idx;
    for (size_t i = 0; i < g_nodes.size(); ++i)
        if (g_nodes[i].ref.Valid()) idx[ObjectName(g_nodes[i].ref.a)] = static_cast<int>(i);
    char line[512];
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        std::string l(line);
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
        const size_t a = l.find('|'), b = a == std::string::npos ? a : l.find('|', a + 1);
        if (b == std::string::npos || !EqI(l.substr(0, a), g_map)) continue;
        auto x = idx.find(l.substr(a + 1, b - a - 1)), y = idx.find(l.substr(b + 1));
        if (x == idx.end() || y == idx.end()) continue;
        g_edgePenalty[{x->second, y->second}] += 1e6f;
        ++n;
        Log("autopilot: saved bad edge %s -> %s: left out of the routes on %s", x->first.c_str(), y->first.c_str(), g_map.c_str());
    }
    fclose(f);
    (void)n;
}
void SaveBadEdge(int a, int b) {
    if (a < 0 || b < 0 || !g_nodes[a].ref.Valid() || !g_nodes[b].ref.Valid()) return;
    FILE* f = nullptr;
    if (_wfopen_s(&f, BadEdgesFile().c_str(), L"a") != 0 || !f) return;
    fprintf(f, "%s|%s|%s\n", g_map.c_str(), ObjectName(g_nodes[a].ref.a).c_str(), ObjectName(g_nodes[b].ref.a).c_str());
    fclose(f);
}
void BuildGraph(const LocalPlayer& p) {
    g_graphTried = true;
    g_nodes.clear();
    g_nodeIdx.clear();
    void* level = ActorLevel(p.pawn);
    std::vector<void*> navs;
    const char* src = "LevelInfo.NavigationPointList";
    if (void* li = GetObjectProp(p.pawn, "Level")) navs = ObjArray(li, "NavigationPointList");
    if (navs.empty()) {
        src = "object scan";
        for (void* a : FindObjectsOfClass("NavigationPoint", "", 60000))
            if (IsA(a, "Actor") && ActorLevel(a) == level) navs.push_back(a);
    }
    int aiOnly = 0;
    for (void* a : navs) {
        if (g_nodeIdx.count(a)) continue;
        // AI-only nodes: ceiling crawler routes, flyers, AI teleports (15:13 A* walked the host into
        // FloorPoint212 -> CeilingPathNode285 and stuck there).
        if (IsA(a, "CeilingPathNode") || IsA(a, "CeilingPatrolPoint") || IsA(a, "FlyingPathNode") || IsA(a, "TeleportPoint")) {
            ++aiOnly;
            continue;
        }
        Node n;
        n.ref = MakeRef(a);
        n.p = ActorLoc(a);
        n.zone = ZoneOf(a);
        if (!Finite(n.p)) continue;
        g_nodeIdx[a] = static_cast<int>(g_nodes.size());
        g_nodes.push_back(n);
    }
    size_t edges = 0;
    int flagCount[10] = {};
    g_edgeFlags.clear();
    g_edgeHeight.clear();
    std::map<int, int> heightCount;
    int zeroFlagEdges = 0;
    for (auto& n : g_nodes) {
        for (void* spec : ObjArray(n.ref.a, "PathList")) {
            void* end = GetObjectProp(spec, "End");
            auto it = end ? g_nodeIdx.find(end) : g_nodeIdx.end();
            if (it == g_nodeIdx.end()) continue;
            float d = static_cast<float>(IntProp(spec, "Distance", 0));
            if (d <= 0.f || d > 100000.f) d = Dist(n.p, g_nodes[it->second].p);
            const int fl = IntProp(spec, "reachFlags", -1);
            // 2026-12-23 (1-Welcome): reachspecs with no flags at all (PathNode172/173 on the gallery -> PlayerPathNode11/12
            // 900 uu below, the overdose fall over the railing) are scripted moves, not walks: the follower re-planned onto
            // them every 3 s and stood on the gallery. Left out.
            if (fl == 0 && g_nodes[it->second].p.Z < n.p.Z - 200.f) {  // no flags and a drop of over 200 uu
                ++zeroFlagEdges;
                continue;
            }
            n.e.push_back({it->second, d});
            g_edgeFlags[{static_cast<int>(&n - &g_nodes[0]), it->second}] = fl;
            const int ch = IntProp(spec, "CollisionHeight", -1);
            g_edgeHeight[{static_cast<int>(&n - &g_nodes[0]), it->second}] = ch;
            ++heightCount[ch];
            if (fl >= 0)
                for (int b = 0; b < 10; ++b)
                    if (fl & (1 << b)) ++flagCount[b];
            ++edges;
        }
    }
    // 2026-12-23 (3-Arcadia arrival): PathNode445 -> PathNode63 had no reverse reachspec, so the arrival cave
    // (PlayerStart4, PathNode305, PathNode63) was an island and every plan from it failed. A plain walk edge on near-level
    // ground (under 40 uu up the other way, not ladder/special/forced/swim) gets its missing reverse; an edge that turns
    // out unwalkable is penalized by the stuck-edge rule like any other.
    int implied = 0;
    {
        std::set<std::pair<int, int>> have;
        for (int i = 0; i < static_cast<int>(g_nodes.size()); ++i)
            for (auto& e : g_nodes[i].e) have.insert({i, e.first});
        std::vector<std::tuple<int, int, float, int>> add;
        for (int i = 0; i < static_cast<int>(g_nodes.size()); ++i)
            for (auto& e : g_nodes[i].e) {
                const int j = e.first;
                if (have.count({j, i})) continue;
                const int fl = g_edgeFlags[{i, j}];
                if (fl <= 0 || !(fl & 1) || (fl & (4 | 32 | 64 | 256))) continue;
                if (g_nodes[i].p.Z - g_nodes[j].p.Z > 40.f || e.second > 1200.f) continue;  // j -> i climbs over 40 uu
                add.push_back({j, i, e.second, fl});
            }
        for (auto& [j, i, d, fl] : add) {
            g_nodes[j].e.push_back({i, d});
            g_edgeFlags[{j, i}] = fl;
            g_edgeHeight[{j, i}] = g_edgeHeight[{i, j}];
            ++implied;
        }
    }
    if (implied) Log("autopilot: nav graph for %s: %d implied reverse walk edges added (one-way reachspecs on level ground)", g_map.c_str(), implied);
    // Per-map crawl links (route file lines "@crawl x y z x y z ..."): low passages with no nav nodes (1-Medical's
    // crouch hole into the Incinerate office: the only other way in, IncinerateOfficeDoor, is locked). The points
    // become nodes joined in order with crouch edges (height 1); each end is joined to its 2 nearest nodes (500 uu,
    // dz 100) with walk edges both ways.
    {
        FILE* f = nullptr;
        int links = 0;
        if (_wfopen_s(&f, RoutePath(g_map).c_str(), L"r") == 0 && f) {
            char line[512];
            while (fgets(line, sizeof(line), f)) {
                const char* c = line;
                while (*c == ' ' || *c == '\t') ++c;
                if (strncmp(c, "@crawl", 6) != 0) continue;
                std::vector<float> v;
                for (char* q = const_cast<char*>(c + 6);;) {
                    char* e = nullptr;
                    const float x = strtof(q, &e);
                    if (e == q) break;
                    v.push_back(x);
                    q = e;
                }
                if (v.size() < 6 || v.size() % 3) continue;
                const int first = static_cast<int>(g_nodes.size());
                for (size_t k = 0; k + 2 < v.size(); k += 3) {
                    Node n;
                    n.p = FVector{v[k], v[k + 1], v[k + 2]};
                    g_nodes.push_back(n);
                }
                const int last = static_cast<int>(g_nodes.size()) - 1;
                auto link = [&](int i, int j, int height) {
                    const float d = Dist(g_nodes[i].p, g_nodes[j].p);
                    g_nodes[i].e.push_back({j, d});
                    g_nodes[j].e.push_back({i, d});
                    g_edgeFlags[{i, j}] = g_edgeFlags[{j, i}] = 1;
                    g_edgeHeight[{i, j}] = g_edgeHeight[{j, i}] = height;
                };
                for (int i = first; i < last; ++i) link(i, i + 1, 1);
                for (int end : {first, last}) {
                    std::vector<std::pair<float, int>> cands;
                    for (int i = 0; i < first; ++i)
                        if (fabsf(g_nodes[i].p.Z - g_nodes[end].p.Z) < 100.f && Dist(g_nodes[i].p, g_nodes[end].p) < 500.f)
                            cands.push_back({Dist(g_nodes[i].p, g_nodes[end].p), i});
                    std::sort(cands.begin(), cands.end());
                    for (size_t k = 0; k < cands.size() && k < 2; ++k) link(end, cands[k].second, -1);
                }
                ++links;
                Log("autopilot: nav graph for %s: crawl link %s -> %s (%d points) from the route file", g_map.c_str(),
                    V3(g_nodes[first].p).c_str(), V3(g_nodes[last].p).c_str(), last - first + 1);
            }
            fclose(f);
        }
        (void)links;
    }
    Log("autopilot: nav graph for %s: %u nodes, %u reachspecs (from %s); %d AI-only nodes left out; flags: walk %d fly %d swim %d jump %d door %d special %d ladder %d proscribed %d forced %d playeronly %d",
        g_map.c_str(), static_cast<unsigned>(g_nodes.size()), static_cast<unsigned>(edges), src, aiOnly, flagCount[0], flagCount[1], flagCount[2],
        flagCount[3], flagCount[4], flagCount[5], flagCount[6], flagCount[7], flagCount[8], flagCount[9]);
    {
        std::string hs;
        for (auto& [h, c] : heightCount) hs += " " + std::to_string(h) + ":" + std::to_string(c);
        Log("autopilot: reachspec CollisionHeight (raw value:count):%s; %d flagless drops (over 200 uu down) left out (scripted moves)",
            hs.c_str(), zeroFlagEdges);
    }
    if (g_nodes.empty()) Fail("nograph:" + g_map, "no NavigationPoints in %s: straight-line movement only", g_map.c_str());
    LoadBadEdges();
}

std::vector<int> NearestNodes(const FVector& at, size_t k, float maxDist, float maxDz) {
    std::vector<std::pair<float, int>> d;
    for (int i = 0; i < static_cast<int>(g_nodes.size()); ++i) {
        const FVector& np = g_nodes[i].p;
        if (fabsf(np.Z - at.Z) > maxDz) continue;
        const float dd = Dist(np, at);
        if (dd <= maxDist) d.push_back({dd, i});
    }
    std::sort(d.begin(), d.end());
    std::vector<int> out;
    for (size_t i = 0; i < d.size() && out.size() < k; ++i) out.push_back(d[i].second);
    return out;
}

// Highest climb a walking player makes without a ladder, lift or jump spec (stairs and ramps are many
// short edges; a jump is ~60 uu).
constexpr float kMaxStepUp = 140.f;
bool ClimbNode(int i) {
    const std::string c = ClassName(g_nodes[i].ref.a);
    return HasI(c, "Ladder") || HasI(c, "Lift") || HasI(c, "Elevator") || HasI(c, "Jump");
}
// An edge that climbs steeply far up (more up than across, over 140 uu) is not walked up: a shaft, a
// balcony overhead, an AI edge. Ladder/lift/jump nodes excepted.
bool WalkableUp(int a, int b) {
    const FVector& pa = g_nodes[a].p;
    const FVector& pb = g_nodes[b].p;
    const float up = pb.Z - pa.Z;
    if (up <= kMaxStepUp) return true;
    if (up < Dist2D(pa, pb) * 0.8f) return true;  // a long ramp or stairway edge
    return ClimbNode(a) || ClimbNode(b);
}
// A* from the player's position to the goal (or any node in the goal zone).
bool AStar(const LocalPlayer& p, const Target& t, std::vector<int>& out) {
    PERF_SCOPE("ap.astar");
    out.clear();
    if (g_nodes.empty()) return false;
    const FVector eye = Up(p.location, 40.f);
    // A start node must be within a step's height above the pawn (below is fine: a drop). 17:05 5-Hephaestus:
    // every plan from the core floor (1334, 9730, 7) began at a node 541 uu straight overhead (the fallback
    // took nodes up to 600 uu up) and the host stood under it for minutes.
    auto reachableUp = [&](int i) { return g_nodes[i].p.Z - p.location.Z <= kMaxStepUp; };
    // Shift 13 (off-mesh start): a start node the pawn got stuck walking to from about here ("stuck edge: (start)
    // -> X", re-plan loops of 5-14 tries) is not a start again from within 400 uu for 5 min: the next nearest
    // reachable node is walked to first (tier 1 crouches, tier 2 jumps), then the long route planned from there.
    auto badStart = [&](int i) {
        for (auto& b : g_badStarts)
            if (b.node == i && g_now - b.at < 300.f && Dist(b.from, p.location) < 400.f) return true;
        return false;
    };
    std::vector<int> starts;
    int skipped = 0;
    for (int i : NearestNodes(p.location, 10, 2000.f, 300.f)) {
        if (starts.size() >= 3) break;
        if (badStart(i)) {
            ++skipped;
            continue;
        }
        // 2026-12-23 (3-Arcadia arrival): PlayerStart4 (FromFisheriesPS) has no edges; as the only start every plan failed
        // ("A* found none") and the host stood at the level start. A node with no way on is never a start.
        if (g_nodes[i].e.empty()) continue;
        if (reachableUp(i) && Visible(p.pawn, eye, Up(g_nodes[i].p, 20.f))) starts.push_back(i);
    }
    if (starts.empty())
        for (int i : NearestNodes(p.location, 16, 3000.f, 600.f))
            if (starts.size() < 2 && !g_nodes[i].e.empty() && reachableUp(i) && !badStart(i)) starts.push_back(i);
    if (skipped && !starts.empty())
        Fail("offmesh:" + g_map + std::to_string(starts[0]), "off-mesh start: %d start node(s) stuck on from here left out; first walking to %s (%.0f uu)",
             skipped, g_nodes[starts[0]].ref.Valid() ? ObjectName(g_nodes[starts[0]].ref.a).c_str() : "?", Dist(p.location, g_nodes[starts[0]].p));
    if (starts.empty()) {
        Fail("nostart:" + g_map + V3(p.location), "A*: no nav node within reach at %s (all within 3000 uu are over %.0f uu up)",
             V3(p.location).c_str(), kMaxStepUp);
        return false;
    }
    std::set<int> goals;
    if (t.zone) {
        for (int i = 0; i < static_cast<int>(g_nodes.size()); ++i)
            if (g_nodes[i].zone == t.zone) goals.insert(i);
    }
    // Shift 16 (6-Slums Get2ndDoseAtLab, 23:05-23:31): LysergicAcidPickup0 (10216, 180, 371) is on the upper floor;
    // PatrolPoint32 (10246, 461, -11), 382 uu below in the bathroom, counted as a goal (400 uu allowed), so the cheapest
    // "path" ended under the pickup and the host stood there or re-routed for 25 min. Goals on the target's floor
    // (within 150 uu up/down) first; 400 uu only when there are none.
    std::vector<int> goalNear = NearestNodes(t.loc, 4, 1500.f, 150.f);
    if (goalNear.empty()) goalNear = NearestNodes(t.loc, 4, 1500.f, 400.f);
    auto badGoal = [&](int i) {
        for (auto& b : g_badGoals)
            if (b.node == i && b.key == t.key && g_now - b.at < 300.f) return true;
        return false;
    };
    for (int i : goalNear)
        if (!badGoal(i)) goals.insert(i);
    if (goals.empty())
        for (int i : NearestNodes(t.loc, 6, 1500.f, 400.f))
            if (!badGoal(i)) goals.insert(i);
    if (goals.empty()) for (int i : NearestNodes(t.loc, 2, 4000.f, 100000.f)) goals.insert(i);
    if (goals.empty()) return false;

    const size_t n = g_nodes.size();
    std::vector<float> g(n, 1e30f);
    std::vector<int> prev(n, -1);
    std::vector<char> closed(n, 0);
    using QE = std::pair<float, int>;
    std::priority_queue<QE, std::vector<QE>, std::greater<QE>> open;
    // A locked door node costs 5000 uu more: another way in (a crawl link, 1-Medical's IncinerateOfficeDoor) is
    // taken when there is one; with none the path still leads to the door (gate pursuit: keypad, hack, script).
    std::map<int, float> doorCost;
    auto lockedCost = [&](int i) -> float {
        auto it = doorCost.find(i);
        if (it != doorCost.end()) return it->second;
        void* a = g_nodes[i].ref.Valid() ? g_nodes[i].ref.a : nullptr;
        // 2026-12-24 (pass 2): a locked door its script also hid is sealed for good (1-Medical TunnelBlockageScript
        // locks and hides SurgeryTunnelDoor at the tunnel collapse): no way through, never a route
        // 2026-12-24 (2-Fisheries GetTheCamera): PeepHoleDoor0 (Peach's slot door, opened only by the DeliverPhotos
        // scripts) is no ShockDoor and cost nothing, so every route to the camera led into it. A closed door-like
        // actor that only scripts open counts as locked too.
        const bool locked = a && ((IsA(a, "ShockDoor") && GateLocked(a)) ||
                                  (!IsA(a, "ShockDoor") && HasI(ClassName(a), "Door") && GateClosed(a) && GateLocked(a)));
        const float c = !locked ? 0.f : GetBoolProp(a, "bHidden") == 1 && GetBoolProp(a, "bLocked") == 1 ? 1e9f : 5000.f;
        doorCost[i] = c;
        return c;
    };
    // 2026-12-24 (2-Fisheries GetTheCamera): routes also crossed the closed, locked PeepHoleDoor0 between two other
    // nodes (PlayerPathNode6 -> PlayerPathNode5), not through its own node. An edge passing within 100 uu (2D,
    // 200 uu of height) of a closed locked gate costs 5000 uu more too.
    std::vector<FVector> lockedAt;
    for (auto& gt : g_gates)
        if (gt.Valid() && GateClosed(gt.a) && GateLocked(gt.a)) lockedAt.push_back(ActorLoc(gt.a));
    auto crossesLocked = [&](const FVector& a, const FVector& b) -> bool {
        for (const FVector& c : lockedAt) {
            if (fabsf(c.Z - a.Z) > 200.f && fabsf(c.Z - b.Z) > 200.f) continue;
            const float dx = b.X - a.X, dy = b.Y - a.Y, l2 = dx * dx + dy * dy;
            float t = l2 > 1.f ? ((c.X - a.X) * dx + (c.Y - a.Y) * dy) / l2 : 0.f;
            t = t < 0.f ? 0.f : t > 1.f ? 1.f : t;
            const float px = a.X + dx * t - c.X, py = a.Y + dy * t - c.Y;
            if (px * px + py * py < 100.f * 100.f) return true;
        }
        return false;
    };
    for (int s : starts) {
        g[s] = Dist(p.location, g_nodes[s].p);
        g[s] += lockedCost(s);  // a start on a locked door node (just inside 1-Medical's office) too
        auto sp = g_nodePenalty.find(s);  // shift 13: a penalized start node counts its penalty too
        if (sp != g_nodePenalty.end()) g[s] += sp->second;
        open.push({g[s] + Dist(g_nodes[s].p, t.loc), s});
    }
    int found = -1, expanded = 0;
    while (!open.empty() && expanded < 200000) {
        const int cur = open.top().second;
        open.pop();
        if (closed[cur]) continue;
        closed[cur] = 1;
        ++expanded;
        if (goals.count(cur)) {
            found = cur;
            break;
        }
        for (auto& [nx, w] : g_nodes[cur].e) {
            if (closed[nx]) continue;
            if (!WalkableUp(cur, nx)) continue;
            float cost = w;
            auto ep = g_edgePenalty.find({cur, nx});
            if (ep != g_edgePenalty.end()) cost += ep->second;
            auto np = g_nodePenalty.find(nx);
            if (np != g_nodePenalty.end()) cost += np->second;
            const float lc = lockedCost(nx);
            if (lc >= 1e8f) continue;  // a sealed door
            cost += lc;
            if (lc == 0.f && !lockedAt.empty() && crossesLocked(g_nodes[cur].p, g_nodes[nx].p)) cost += 5000.f;
            const float ng = g[cur] + cost;
            if (ng < g[nx]) {
                g[nx] = ng;
                prev[nx] = cur;
                open.push({ng + Dist(g_nodes[nx].p, t.loc), nx});
            }
        }
    }
    if (found < 0) return false;
    for (int c = found; c >= 0; c = prev[c]) out.push_back(c);
    std::reverse(out.begin(), out.end());
    return true;
}

// Controller.FindPathToward(Actor, optional bool bWeightDetours) -> Actor; route in Controller.PathList.
bool EnginePath(const LocalPlayer& p, void* goal, std::vector<void*>& route) {
    route.clear();
    if (!goal || !g_set.enginePath) return false;
    const int size = FunctionParmsSize(p.controller, L"FindPathToward");
    const int oRet = FunctionParamOffset(p.controller, L"FindPathToward", "ReturnValue");
    if (size <= 0 || size > 64 || oRet < 0) {
        Fail("enginepath", "Controller.FindPathToward unavailable (parms %d, ret %d)", size, oRet);
        return false;
    }
    uint8_t parms[64] = {};
    memcpy(parms, &goal, 4);
    if (!CallFunction(p.controller, L"FindPathToward", parms, sizeof(parms))) return false;
    void* next = nullptr;
    memcpy(&next, parms + oRet, 4);
    if (!next) return false;
    route = ObjArray(p.controller, "PathList");
    if (route.empty() || route.front() != next) route.insert(route.begin(), next);
    return true;
}

// ---- objective ---------------------------------------------------------------------------------------
void* FindActorByName(const LocalPlayer& p, const std::string& name) {
    PERF_SCOPE("ap.FindActorByName");
    if (name.empty() || EqI(name, "None")) return nullptr;
    auto it = g_nameCache.find(Lower(name));
    if (it != g_nameCache.end() && (it->second.second || g_now - it->second.first < 30.f)) {
        void* a = it->second.second;
        if (!a || ClassOf(a)) return a;
    }
    void* level = ActorLevel(p.pawn);
    void* found = nullptr;
    for (void* a : FindObjectsOfClass("Actor", name.c_str(), 64)) {
        if (EqI(ObjectName(a), name) && ActorLevel(a) == level) {
            found = a;
            break;
        }
    }
    // Shift 20 (7-BossFight DefeatAtlas "Drain ADAM from Fontaine!"): the arrow names a label ('Atlas', on
    // SpawnedAtlas0), not an object name. Fall back to the label; a visible one first.
    if (!found) {
        const std::string want = Lower(name);
        for (void* a : FindObjectsOfClass("Actor", "", 400000)) {
            if (ActorLevel(a) != level || IsA(a, "Script") || LowerLabelOf(a) != want) continue;
            if (!found || (GetBoolProp(found, "bHidden") == 1 && GetBoolProp(a, "bHidden") != 1)) found = a;
        }
        if (found) Log("autopilot: actor '%s' found by its label: %s (%s)", name.c_str(), ObjectName(found).c_str(), ClassName(found).c_str());
    }
    g_nameCache[Lower(name)] = {g_now, found};
    if (!found) Fail("noactor:" + g_map + name, "objective actor '%s' not found in %s", name.c_str(), g_map.c_str());
    return found;
}

struct QuestInfo {
    void* quest = nullptr;
    std::string id, title, objective, arrow, arrowLevel;
};
// The deck of a map or level label: "2-SubBay" -> "2". Quests of 2-SubBay are labelled 2-Fisheries
// (ReleventLevelLabel) with the arrow in 2-Subbay; 3-Arcadia and 3-Market share theirs.
std::string Deck(const std::string& m) {
    const size_t d = m.find('-');
    return d == std::string::npos ? std::string() : m.substr(0, d);
}
bool QuestOpen(void* q) {
    return q && GetBoolProp(q, "Active") == 1 && GetBoolProp(q, "Completed") != 1 && GetBoolProp(q, "Hidden") != 1;
}
// Collectables ("Find all Gene Tonics", "... Little Sisters"): never the story.
bool QuestOptional(const std::string& id) {
    return HasI(id, "AllLittleOnes") || HasI(id, "FindAll") || HasI(id, "Plasmids");
}
bool QuestForMap(void* q) {
    const std::string deck = Deck(g_map);
    auto labels = NameArray(q, "ReleventLevelLabel");
    labels.push_back(FullNameProp(q, "ArrowActorLevelLabel"));
    bool any = false;
    for (auto& l : labels) {
        if (l.empty() || EqI(l, "None")) continue;
        any = true;
        if (EqI(l, g_map) || (!deck.empty() && Deck(l) == deck)) return true;
    }
    return !any;
}
// An open quest's open child, down to the leaf ("Destroy the debris" -> "Find Telekinesis").
void* QuestLeaf(void* q, int depth = 0) {
    if (depth < 6)
        for (void* c : ObjArray(q, "Children"))
            if (QuestOpen(c)) return QuestLeaf(c, depth + 1);
    return q;
}
// Index of a quest in QuestManager.QuestNames (story order: later = further in the story).
int QuestOrder(void* qm, const std::string& id) {
    RawArray a{};
    if (!ArrayProp(qm, "QuestNames", a)) return -1;
    for (int i = 0; i < a.num && i < 1000; ++i) {
        FNameValue n;
        if (Rd(a.data + i * 8, n) && EqI(NameText(n), id)) return i;
    }
    return -1;
}
std::string g_questWhy;  // how the current quest was picked (logged when it changes)
std::string g_questSeen;  // the host's current quest id (QuestStallKill)
QuestInfo ReadQuestNow(const LocalPlayer& p) {
    QuestInfo q;
    void* qm = GetObjectProp(p.pawn, "QuestManager");
    if (!qm) {
        Fail("noqm", "ShockPlayer.QuestManager not readable (pawn %s)", ClassName(p.pawn).c_str());
        return q;
    }
    // QuestManager.ActiveQuest is not reliable: after a level change or a load it kept the 1-Welcome
    // quest "OverrideDoor" through 2-Fisheries, 2-SubBay and 3-Arcadia while the HUD showed the real
    // one. Use it only while it is open (Active, not Completed, not Hidden) and belongs to this deck;
    // else take the open quest of this deck that comes last in the story (QuestNames order),
    // preferring one whose arrow is in this map.
    void* active = GetObjectProp(qm, "ActiveQuest");
    void* pick = nullptr;
    std::string why;
    auto arrowHere = [](void* leaf) {
        const std::string arrowLevel = FullNameProp(leaf, "ArrowActorLevelLabel");
        const std::string arrow = FullNameProp(leaf, "ArrowActor");
        return !arrow.empty() && !EqI(arrow, "None") && (arrowLevel.empty() || EqI(arrowLevel, "None") || EqI(arrowLevel, g_map));
    };
    auto bestOpen = [&](bool needArrowHere) -> void* {
        void* best = nullptr;
        int bestScore = -1;
        for (void* top : ObjArray(qm, "TopLevelQuests")) {
            if (!QuestOpen(top) || !QuestForMap(top) || QuestOptional(ObjectName(top))) continue;
            void* leaf = QuestLeaf(top);
            const bool here = arrowHere(leaf);
            if (needArrowHere && !here) continue;
            const int score = (here ? 100000 : 0) + std::max(0, QuestOrder(qm, ObjectName(top)));
            if (score > bestScore) {
                bestScore = score;
                best = leaf;
            }
        }
        return best;
    };
    if (QuestOpen(active) && QuestForMap(active) && !QuestOptional(ObjectName(active))) {
        pick = QuestLeaf(active);
        why = "ActiveQuest";
        // An ActiveQuest without an arrow here ("Obtain 7 Enzyme Samples.", picked up by radio in
        // 3-Arcadia) while another open quest points somewhere in this map ("Go to the Farmer's
        // Market." -> the metro): follow the arrow; the arrowless one is for a later level.
        if (!arrowHere(pick))
            if (void* other = bestOpen(true)) {
                pick = other;
                why = "open quest with an arrow here (ActiveQuest " + ObjectName(active) + " has none here)";
            }
    } else {
        pick = bestOpen(false);
        if (pick) why = std::string("open quest of this deck (ActiveQuest ") + (active ? ObjectName(active) : "None") + (QuestOpen(active) ? ", other deck)" : ", closed)");
    }
    q.quest = pick;
    if (!q.quest) {
        g_questWhy = "none open";
        return q;
    }
    g_questWhy = why;
    q.id = ObjectName(q.quest);
    q.title = StrProp(q.quest, "FriendlyName");
    q.objective = StrProp(q.quest, "ObjectiveDescription");
    q.arrow = FullNameProp(q.quest, "ArrowActor");
    q.arrowLevel = FullNameProp(q.quest, "ArrowActorLevelLabel");
    // Shift 18 (7-Science BecomeAProtector "Become a Big Daddy.": no arrow; its children are inactive but
    // carry arrows: GetHelmet -> ZoneInfo73, ProtectorSpeech -> ZoneInfo64 (EnteringPlasmidLabsTV ->
    // UseVoiceboxMachine), GetBoots2 -> FloorPoint143). An arrowless quest follows the arrow of a missing
    // part: not completed, not hidden, arrow in this map. The part picked stays until it is done; else the nearest.
    if (!arrowHere(q.quest)) {
        auto kids = ObjArray(q.quest, "Children");
        auto base = [](std::string n) {
            while (!n.empty() && isdigit(static_cast<unsigned char>(n.back()))) n.pop_back();
            return Lower(n);
        };
        std::set<std::string> doneBase;
        for (void* c : kids)
            if (GetBoolProp(c, "Completed") == 1) doneBase.insert(base(ObjectName(c)));
        static std::string stickyParent, stickyPart;
        void* bestKid = nullptr;
        float bd = 1e18f;
        for (void* c : kids) {
            const std::string cn = ObjectName(c);
            if (GetBoolProp(c, "Completed") == 1 || GetBoolProp(c, "Hidden") == 1 || !arrowHere(c)) continue;
            // (No "<name>2 after <name>" skip: 7-Science GetBoots was the clue diary LogPickup2; GetBoots2 "Find Big
            // Daddy Boots in the library" is the real boots, ProtectorBoots1 -> GotBoots -> the 3rd suit piece.)
            (void)doneBase;
            void* a = FindActorByName(p, FullNameProp(c, "ArrowActor"));
            if (!a) continue;
            float d = Dist(ActorLoc(a), p.location);
            if (stickyParent == q.id && stickyPart == cn) d = -1.f;
            if (d < bd) {
                bd = d;
                bestKid = c;
            }
        }
        if (bestKid) {
            const std::string kn = ObjectName(bestKid);
            if (stickyParent != q.id || stickyPart != kn)
                Log("autopilot: quest '%s' has no arrow: following part '%s' \"%s\" arrow %s", q.id.c_str(), kn.c_str(),
                    StrProp(bestKid, "FriendlyName").c_str(), FullNameProp(bestKid, "ArrowActor").c_str());
            stickyParent = q.id;
            stickyPart = kn;
            q.arrow = FullNameProp(bestKid, "ArrowActor");
            q.arrowLevel = FullNameProp(bestKid, "ArrowActorLevelLabel");
            g_questWhy += ", arrow of part " + kn;
        }
    }
    return q;
}
// Cached for 0.5 s (read every frame by the stalled-quest rule); logs every change of quest.
QuestInfo ReadQuest(const LocalPlayer& p) {
    static QuestInfo cache;
    static float at = -1e9f;
    static void* pawn = nullptr;
    static std::string map, logged;
    if (pawn == p.pawn && map == g_map && g_now - at < 0.5f && g_now >= at) return cache;
    cache = ReadQuestNow(p);
    at = g_now;
    pawn = p.pawn;
    map = g_map;
    const std::string key = g_map + "|" + cache.id + "|" + cache.arrow;
    if (key != logged) {
        logged = key;
        Log("autopilot: quest now '%s' \"%s\" arrow '%s'@'%s' on %s (%s)", cache.id.c_str(), cache.title.c_str(), cache.arrow.c_str(),
            cache.arrowLevel.c_str(), g_map.c_str(), g_questWhy.c_str());
        if (!cache.id.empty()) RouteForQuest(cache.id, p.location);
    }
    return cache;
}

bool IsUsableObject(void* a);
bool ReadGps(const LocalPlayer& p, Target& t) {
    const int set = GetBoolProp(p.pawn, "GPSDestinationSet");
    if (set < 0) Fail("nogps", "ShockPlayer.GPSDestinationSet not readable: GPS objective unavailable");
    if (set != 1) return false;
    void* a = GetObjectProp(p.pawn, "GPSDestinationActor");
    FVector loc{};
    if (a) loc = ActorLoc(a);
    else if (!VecProp(p.pawn, "GPSDestination", loc)) return false;
    if (!Finite(loc)) return false;
    t.kind = TKind::Gps;
    t.actor = MakeRef(a);
    t.loc = loc;
    t.zone = a && IsA(a, "ZoneInfo") ? a : nullptr;
    t.volume = a && IsA(a, "Volume");
    t.usable = a && IsUsableObject(a);
    t.name = a ? ObjectName(a) + " (" + ClassName(a) + ")" : "GPSDestination";
    char k[96];
    if (a) snprintf(k, sizeof(k), "gps:%s", ObjectName(a).c_str());  // a moving actor keeps its identity
    else snprintf(k, sizeof(k), "gps:%.0f:%.0f:%.0f", loc.X / 64.f, loc.Y / 64.f, loc.Z / 64.f);
    t.key = k;
    return true;
}

bool ReadQuestArrow(const LocalPlayer& p, Target& t) {
    QuestInfo q = ReadQuest(p);
    if (q.arrow.empty() || EqI(q.arrow, "None")) return false;
    if (!q.arrowLevel.empty() && !EqI(q.arrowLevel, "None") && !EqI(q.arrowLevel, g_map)) return false;
    void* a = FindActorByName(p, q.arrow);
    if (!a) return false;
    t.kind = TKind::Quest;
    t.actor = MakeRef(a);
    t.loc = ActorLoc(a);
    t.zone = IsA(a, "ZoneInfo") ? a : nullptr;
    t.volume = IsA(a, "Volume");
    t.usable = IsUsableObject(a);
    t.name = q.id + " -> " + q.arrow;
    t.key = "quest:" + q.id + ":" + q.arrow;
    // Shift 20 (7-BossFight "Drain ADAM from Fontaine!"): Fontaine (Atlas) sits in the MegaPlasmidMachine
    // (bInChair) between his fight phases; the player drains him with the harvesting tool from his
    // PlayerDrainPosition marker (Atlas.MaxDrainingDistance 80). In the chair: go to the marker and use him
    // (the game's own use, CanBeUsedNow decides). Out of it he fights: autocombat takes him on.
    // 2026-12-25 (guest takeover with the host dead): the guest's replica of Fontaine keeps bInChair 1 from the load
    // (the flag is not replicated, his position is), so the guest went to the marker and "use of SpawnedAtlas0 dropped:
    // now 1859 uu away". On a client he is in the chair only while his replica is within 400 uu of the drain marker.
    bool inChair = IsA(a, "Atlas") && GetBoolProp(a, "bInChair") == 1;
    if (inChair && !IsHost() && !WorldHostChairKnown()) {
        void* dm = GetObjectProp(a, "PlayerDrainPosition");
        if (dm && Dist(ActorLoc(dm), ActorLoc(a)) > 400.f) {
            inChair = false;
            static float said = -1e9f;
            if (g_now - said > 30.f) {
                said = g_now;
                Log("autopilot: replica %s has bInChair 1 but stands %.0f uu from %s: out of the chair (client)", ObjectName(a).c_str(),
                    Dist(ActorLoc(dm), ActorLoc(a)), ObjectName(dm).c_str());
            }
        }
    }
    if (IsA(a, "Atlas") && !inChair) g_atlasOut = true;
    if (inChair) {
        void* m = GetObjectProp(a, "PlayerDrainPosition");
        if (m) {
            t.loc = ActorLoc(m);
            t.usable = true;
            t.name = q.id + " -> drain " + ObjectName(a) + " at " + ObjectName(m);
            // Each time he is back in the chair is a new drain chance (PhaseIndex stayed 0 across them; the
            // phase-0 key was already "arrived" and the host fought on while the ~12 s window ran out, 04:40:38).
            static void* who = nullptr;
            static int seat = 0;
            static bool wasIn = false;
            if (who != a) {
                who = a;
                seat = 0;
                wasIn = false;
            }
            if (g_atlasOut) wasIn = false;
            g_atlasOut = false;
            if (!wasIn) {
                ++seat;
                Log("autopilot: %s is in his chair (seat #%d, ADAM %.2f): drain him", ObjectName(a).c_str(), seat, FloatProp(a, "AdamPercentage", -1.f));
                g_used.erase(a);
                g_useFails.erase(a);
                if (seat > 1) AutoCombatHoldOff(12.f, "Fontaine is back in his chair: drain window");
            }
            wasIn = true;
            char k[32];
            snprintf(k, sizeof(k), ":drain%d", seat);
            t.key = "quest:" + q.id + k;
            // Still in the chair 20 s after the last try on this phase (the use came too early, or the host
            // stopped short of the marker): go back and try again.
            static std::map<std::string, float> tried;
            if (g_arrivedKeys.count(t.key) || g_used.count(a)) {
                if (!tried.count(t.key)) tried[t.key] = g_now;
                if (g_now - tried[t.key] > 20.f) {
                    Log("autopilot: %s still in the chair (phase %d) 20 s after the drain try: again", ObjectName(a).c_str(), IntProp(a, "PhaseIndex", -1));
                    g_arrivedKeys.erase(t.key);
                    g_used.erase(a);
                    g_useFails.erase(a);
                    tried.erase(t.key);
                }
            }
        }
    }
    return true;
}

// ---- scanning: story triggers, usables, exits --------------------------------------------------------
bool MenuOrContainer(void* a) {
    // Shift 15 (perf): the class part per class object: 1 menu, 0 story device, -1 decided by the Container prop.
    static std::unordered_map<void*, int> memo;
    void* c = ClassOf(a);
    auto it = memo.find(c);
    int byClass;
    if (it != memo.end()) byClass = it->second;
    else {
        byClass = -1;
        if (IsA(a, "StaticMeshContainer") || IsA(a, "AnimatedContainer") || IsA(a, "KeypadContainer")) byClass = 1;
        else {
            const std::string cls = ClassName(a);
            // A story device, not a menu (3-Arcadia MistingMachine: "INSERT VECTOR" for "Circulate the
            // Lazarus Vector.").
            // Shift 18: 7-Science VoiceboxModificationMachine (UseVoiceboxMachine "Use the Larynx Modification Machine.",
            // Script47 on its use) was skipped as a menu for its "Machine".
            // Shift 20: 7-Gauntlet GetGathererTool "Get the Adam Harvesting Tool": Gauntlet_Gatherer ('GauntletGatherer',
            // a ReactiveActor at the arrow Marker7) hands it over on use (Script100 BackingUp, MessageRAReacted).
            if (HasI(cls, "MistingMachine") || HasI(cls, "VoiceboxModification") || HasI(cls, "Gauntlet_Gatherer")) byClass = 0;
            else
                for (const char* w : {"Keypad", "Vend", "Machine", "Gatherer", "Station", "Bank", "Circus", "Inventor", "Upgrade",
                                      "Hack", "Turret", "Container", "Corpse", "Security", "Alarm", "Booty"})
                    if (HasI(cls, w)) {
                        byClass = 1;
                        break;
                    }
        }
        if (memo.size() > 8192) memo.clear();
        memo[c] = byClass;
    }
    if (byClass >= 0) return byClass == 1;
    return GetObjectProp(a, "Container") != nullptr;  // loot on a body/prop opens the container UI
}
std::set<void*> g_storyDevices;  // shift 20: see Scan (a level script is triggered by it)
bool IsUsableObject(void* a) {
    if (!a) return false;
    // Gene tonics (Weapons/Physical/EngineeringPlasmidPickup): with every tonic slot taken the pickup
    // opens the PlasmiNow equip screen and pauses the game (level time stopped on the host for minutes
    // while the guest's world ran on). Tonics are optional; plasmids (ActivePlasmidPickup) are not.
    if (IsA(a, "WeaponsPlasmidPickup") || IsA(a, "PhysicalPlasmidPickup") || IsA(a, "EngineeringPlasmidPickup")) return false;
    // Shift 18 (7-Science GetAGatherer "Summon a Little Sister.", Proving Grounds): GPGEntranceScript sets
    // PlacedGathererVent1 ('GPGVent1a') bPlayerCanSpawn; using it ("SUMMON A LITTLE SISTER") spawns the escorted
    // sister. A GathererVent is neither a pickup nor a ReactiveActor, and "Gatherer" reads as a menu.
    if (IsA(a, "GathererVent"))
        return GetBoolProp(a, "bPlayerCanSpawn") == 1 && GetBoolProp(a, "bHidden") != 1 && !GetObjectProp(a, "CurrentAI");
    const bool pickup = IsA(a, "Pickup");
    if (!pickup && !IsA(a, "ReactiveActor")) return false;
    if ((MenuOrContainer(a) && !g_storyDevices.count(a)) || GetBoolProp(a, "bHidden") == 1) return false;
    if (pickup) return true;
    return GetBoolProp(a, "bShowHudElements") == 1 && FindFunctionObject(a, L"OnUsed");
}
bool IsStoryItem(void* a) {
    if (!IsA(a, "Pickup")) return false;
    const std::string cls = ClassName(a), nm = ObjectName(a);
    for (auto& w : g_set.storyItems)
        if (!w.empty() && (HasI(cls, w.c_str()) || HasI(nm, w.c_str()))) return true;
    return false;
}
bool TriggerPending(void* v) {
    if (GetBoolProp(v, "TriggerOnlyOnce") != 1) return false;
    if (GetBoolProp(v, "Disabled") == 1 || GetBoolProp(v, "AlreadyTriggeredEntered") == 1) return false;
    auto labels = NameArray(v, "TriggerOnlyByLabel");
    if (labels.empty()) return true;
    for (auto& l : labels)
        if (HasI(l, "Player")) return true;
    return false;
}

// A level change somewhere in a script's actions: directly, inside ActionIf branches, or in a script
// it runs (2-SubBay: the ToArcadiaDoor bulkhead runs TransitionBulkheadUsed, which runs
// TransitionBulkhead, whose ActionIfs hold the ActionChangeLevels).
bool ActionsLeaveLevel(const std::vector<void*>& acts, const std::map<std::string, void*>& byLabel, int depth, std::string& dest) {
    if (depth > 4) return false;
    for (void* act : acts) {
        if (!act) continue;
        if (IsA(act, "ActionChangeLevel")) {
            dest = StrProp(act, "MapName");
            return true;
        }
        if (IsA(act, "ActionIf")) {
            for (const char* arr : {"trueActions", "falseActions"})
                if (ActionsLeaveLevel(ObjArray(act, arr), byLabel, depth + 1, dest)) return true;
            continue;
        }
        if (HasI(ClassName(act), "ExecuteScript")) {
            auto it = byLabel.find(Lower(FullNameProp(act, "targetScript")));
            if (it != byLabel.end() && ActionsLeaveLevel(ObjArray(it->second, "Actions"), byLabel, depth + 1, dest)) return true;
        }
    }
    return false;
}
// Transition objects by class: metro switches and the "To<Level>Door" bulkheads.
bool TransitionClass(void* a) {
    static std::unordered_map<void*, bool> memo;  // per class object (game thread); bounded
    void* c = ClassOf(a);
    auto it = memo.find(c);
    if (it != memo.end()) return it->second;
    if (memo.size() > 8192) memo.clear();
    const std::string cls = Lower(ClassName(a));
    return memo[c] = HasI(cls, "BathysphereSwitch") || (cls.rfind("to", 0) == 0 && cls.size() > 6 && cls.compare(cls.size() - 4, 4, "door") == 0);
}
void ScanGates(const std::vector<void*>& all, void* level, const std::map<std::string, void*>& scriptByLabel);
void ScanKeypads(const std::vector<void*>& all, void* level);
extern std::map<void*, std::string> g_keypadCode;
extern std::map<std::string, std::string> g_doorCodeByLabel;
extern std::vector<void*> g_keypadOpenCand;
std::set<void*> g_exitObjs;  // every actor that leaves the level when reached/used (never used in passing)
std::vector<ActorRef> g_farIce;  // story ice beyond 4000 uu: only when nothing else is left

std::vector<std::string> QuestNameWords(const QuestInfo& q);
std::set<void*> g_qnameCands;  // story triggers named after an arrowless quest (CobbRantingTrigger)
// 2026-12-24 (6-Resi SearchSuChong): the GPS route ran through the sewer gate; its SewerWheelSocket does nothing
// without the SewerWheelItem lying 1,200 uu away, which no rule picked up, so the host used the socket over and over.
// A usable "<X>Item" is a story usable when a usable "<X>Socket" is in the level.
bool SocketItem(void* u, const std::vector<void*>& usables) {
    const std::string c = ClassName(u);
    if (c.size() <= 4 || c.compare(c.size() - 4, 4, "Item") != 0) return false;
    const std::string sock = c.substr(0, c.size() - 4) + "Socket";
    for (void* o : usables)
        if (ClassName(o) == sock) return true;
    return false;
}
void Scan(const LocalPlayer& p) {
    PERF_SCOPE("ap.scan");
    g_scanAt = g_now;
    // Shift 14: stage times, logged when the scan takes over 40 ms (the 100-150 ms autopilot HITCHes).
    LARGE_INTEGER qf, q0, qa, qb, qc, qd, qe;
    QueryPerformanceFrequency(&qf);
    QueryPerformanceCounter(&q0);
    void* level = ActorLevel(p.pawn);
    std::set<std::string> storyLabels, exitLabels;
    std::vector<void*> volumes, usables, labelled, hidden;
    int scripts = 0;
    std::vector<void*> all = FindObjectsOfClass("Actor", "", 400000);
    QueryPerformanceCounter(&qa);
    std::map<std::string, void*> scriptByLabel;
    for (void* a : all)
        if (ActorLevel(a) == level && IsA(a, "Script")) scriptByLabel[LowerLabelOf(a)] = a;
    QueryPerformanceCounter(&qb);
    ScanGates(all, level, scriptByLabel);
    const std::string questArrowLevel = ReadQuest(p).arrowLevel;
    QueryPerformanceCounter(&qc);
    for (void* a : all) {
        if (ActorLevel(a) != level || a == p.pawn) continue;
        if (IsA(a, "Script")) {
            ++scripts;
            if (GetBoolProp(a, "enabled") == 0) continue;
            auto labels = SplitLabels(StrProp(a, "TriggeredBy"));
            std::string dest;
            const bool exit = ActionsLeaveLevel(ObjArray(a, "Actions"), scriptByLabel, 0, dest);
            // An exit back to the level we came from (3-Arcadia's bulkhead to 2-SubBay): not an exit
            // to take; the autopilot rode back and forth between the two.
            // ...unless the open quest's arrow is in that level (3-Market CraftMPRUpdateA: the crafting station is in 3-Arcadia).
            const bool back = exit && !g_prevMap.empty() && EqI(dest, g_prevMap) && !EqI(questArrowLevel, dest);
            for (auto& l : labels) {
                storyLabels.insert(Lower(l));
                if (exit && !back) exitLabels.insert(Lower(l));
            }
            if (exit)
                Fail("exit:" + g_map + ObjectName(a), "level exit script %s (TriggeredBy '%s') -> %s", ObjectName(a).c_str(),
                     StrProp(a, "TriggeredBy").c_str(), dest.c_str());
            continue;
        }
        if (IsA(a, "TriggerVolume")) volumes.push_back(a);
        else if (IsUsableObject(a)) usables.push_back(a);
        else if ((IsA(a, "Pickup") || IsA(a, "ReactiveActor")) && !MenuOrContainer(a) && GetBoolProp(a, "bHidden") == 1 &&
                 FindFunctionObject(a, L"OnUsed"))
            hidden.push_back(a);
        labelled.push_back(a);
    }
    QueryPerformanceCounter(&qd);
    // Shift 20 (coordinator): the class-name menu rule ("Machine", "Gatherer") hid story devices three times
    // (MistingMachine, VoiceboxModificationMachine, Gauntlet_Gatherer). A reactive actor with a use HUD whose label
    // (or name) a level script is triggered by is a story device, whatever its class.
    {
        static std::set<void*> said;
        for (void* a : labelled) {
            if (!IsA(a, "ReactiveActor") || g_storyDevices.count(a) || GetBoolProp(a, "bHidden") == 1) continue;
            if (GetBoolProp(a, "bShowHudElements") != 1 || !FindFunctionObject(a, L"OnUsed") || !MenuOrContainer(a)) continue;
            if (IsA(a, "StaticMeshContainer") || IsA(a, "AnimatedContainer") || IsA(a, "KeypadContainer")) continue;
            if (!storyLabels.count(LowerLabelOf(a)) && !storyLabels.count(LowerObjName(a))) continue;
            g_storyDevices.insert(a);
            usables.push_back(a);
            if (said.insert(a).second)
                Log("autopilot: %s (%s, label '%s') is a story device: a level script is triggered by it", ObjectName(a).c_str(), ClassName(a).c_str(),
                    FullNameProp(a, "Label").c_str());
        }
    }
    g_usables.clear();
    for (void* a : usables) g_usables.push_back(MakeRef(a));
    // Shift 14 (perf: scan 113-138 ms on 6-Resi, of which "candidates" 52-61 ms): a follower in leader mode never
    // picks objective candidates (story triggers, exits, breakables); gates and usables are all it needs.
    if (!g_leader.empty() && g_role == Role::Follow) {
        QueryPerformanceCounter(&qe);
        const double total = 1000.0 * (qe.QuadPart - q0.QuadPart) / qf.QuadPart;
        if (total > 40.0) Log("perf: autopilot scan (leader follower, no candidates) %.1f ms", total);
        return;
    }
    // Exits: actors whose label starts a level change, and transition objects by class. They are
    // never story triggers or story usables (2-Fisheries: Trigger_ToSubBay was explored as a story
    // trigger volume and skipped the freezer).
    auto labelOf = [](void* a) { return LowerLabelOf(a); };
    g_exitObjs.clear();
    for (void* a : labelled)
        if (exitLabels.count(labelOf(a)) || exitLabels.count(LowerObjName(a)) || TransitionClass(a)) g_exitObjs.insert(a);
    g_cands.clear();
    g_farIce.clear();
    g_hiddenStory.clear();
    g_storyUsable.clear();
    for (void* h : hidden) {
        const std::string l = LowerLabelOf(h);
        bool story = storyLabels.count(l) || storyLabels.count(LowerObjName(h));
        for (auto& w : g_set.storyItems)
            if (!w.empty() && (HasI(ClassName(h), w.c_str()) || HasI(ObjectName(h), w.c_str()))) story = true;
        if (story) g_hiddenStory.push_back(MakeRef(h));
    }
    int nVol = 0, nUse = 0, nExit = 0;
    for (void* v : volumes) {
        const std::string l = labelOf(v);
        if (g_exitObjs.count(v)) continue;
        if (!storyLabels.empty() && !storyLabels.count(l) && !storyLabels.count(LowerObjName(v))) continue;
        if (!TriggerPending(v)) continue;
        g_cands.push_back({MakeRef(v), ActorLoc(v), ObjectName(v), 0});
        ++nVol;
    }
    // An arrowless quest ("Kill Silas Cobb."): story triggers (volumes and radius triggers, enabled or
    // hidden) whose label carries a name from its title. Their scripts start the encounter.
    g_qnameCands.clear();
    {
        const QuestInfo qn = ReadQuest(p);
        if (qn.arrow.empty() || EqI(qn.arrow, "None")) {
            const auto words = QuestNameWords(qn);
            for (void* a : labelled) {
                if (words.empty()) break;
                // 2026-12-25 (4-Recreation KillCobb): an enabled seen-type view trigger too (CobbLookTrigger0 starts
                // BlowAwayFakeCobb -> SpawnCobb); reaching it lets LookAtViewTriggers fire it.
                const bool view = IsA(a, "InPlayerViewTrigger") && GetBoolProp(a, "enabled") == 1 && GetBoolProp(a, "TriggerWhenNotSeen") != 1;
                if (!(IsA(a, "TriggerVolume") || IsA(a, "TriggerRadius") || view) || g_exitObjs.count(a) || GetBoolProp(a, "Disabled") == 1) continue;
                const std::string l = labelOf(a);
                if (!storyLabels.count(l)) continue;
                for (auto& w : words)
                    if (HasI(l, w.c_str())) {
                        FVector at = ActorLoc(a);
                        // 2026-12-25: CobbLookTrigger0 floats off the nav mesh (A* found no path to it); a view
                        // trigger is reached by standing at a nav node near it that sees it.
                        if (view)
                            for (int ni : NearestNodes(at, 8, 500.f, 400.f))
                                if (Visible(p.pawn, Up(g_nodes[ni].p, 60.f), at)) {
                                    at = g_nodes[ni].p;
                                    break;
                                }
                        if (!(IsA(a, "TriggerVolume") && TriggerPending(a))) g_cands.push_back({MakeRef(a), at, ObjectName(a), 0});
                        g_qnameCands.insert(a);
                        if (view) {
                            static std::set<void*> said;
                            if (said.insert(a).second)
                                Log("autopilot: quest-name view trigger %s ('%s') at %s: a candidate", ObjectName(a).c_str(), l.c_str(), V3(ActorLoc(a)).c_str());
                        }
                        ++nVol;
                        break;
                    }
            }
        }
    }
    ScanKeypads(all, level);
    for (auto& kc : g_keypadCode)
        if (!g_used.count(kc.first)) {
            g_cands.push_back({MakeRef(kc.first), ActorLoc(kc.first), ObjectName(kc.first), 1});
            g_storyUsable.insert(kc.first);
            ++nUse;
        }
    for (void* k : g_keypadOpenCand)  // a trigger-like candidate: reaching it is enough (KeypadLootTick loots)
        if (!g_used.count(k)) {
            g_cands.push_back({MakeRef(k), ActorLoc(k), ObjectName(k), 1});
            ++nUse;
        }
    // The socket again once its item is gone from the level (picked up): it was used without the item before.
    static std::set<void*> socketRetried;
    for (void* u : usables) {
        const std::string c = ClassName(u);
        if (!g_used.count(u) || socketRetried.count(u) || c.size() <= 6 || c.compare(c.size() - 6, 6, "Socket") != 0) continue;
        const std::string item = c.substr(0, c.size() - 6) + "Item";
        bool itemLeft = false;
        for (void* o : usables) itemLeft |= ClassName(o) == item && GetBoolProp(o, "bHidden") != 1;
        if (itemLeft) continue;
        socketRetried.insert(u);
        g_used.erase(u);
        Log("autopilot: %s: no %s left in the level (picked up): using the socket again", ObjectName(u).c_str(), item.c_str());
    }
    for (void* u : usables) {
        if (g_used.count(u) || g_exitObjs.count(u)) continue;
        // Shift 9 (17:58): CoreBombPlatform0 used on HeatLossMonitoring ran PlantedBomb (no bomb: nothing) and
        // RyanGuard (its guards spawned early). The bomb spot only once a quest is about the bomb.
        if (IsA(u, "CoreBombPlatform") && !HasI(g_questSeen, "bomb")) continue;
        const std::string l = labelOf(u);
        if (storyLabels.count(l) || storyLabels.count(LowerObjName(u))) g_storyUsable.insert(u);
        if (storyLabels.count(l) || storyLabels.count(LowerObjName(u)) || IsStoryItem(u) || SocketItem(u, usables)) {
            g_cands.push_back({MakeRef(u), ActorLoc(u), ObjectName(u), 1});
            ++nUse;
        }
    }
    g_breakable.clear();
    int nBreak = 0;
    // Only while the active quest asks for it ("Destroy the debris"), and only near its arrow: other
    // story breakables are grates, crates and scripted victims (SteinmanGirlInChair) that the story
    // does not need broken, and damage to them is not shared with the other players.
    const QuestInfo quest = ReadQuest(p);
    bool questBreaks = HasI(quest.id, "Destroy") || HasI(quest.id, "Melt") || HasI(quest.id, "Break") ||
                       HasI(quest.id, "Debris") || HasI(quest.title, "Destroy") || HasI(quest.title, "Melt") ||
                       HasI(quest.title, "debris");
    // Not while the quest still has unfinished sub-quests: "Destroy the debris" first sends the
    // player for Telekinesis (FindTelekinesis), then back (ReturnToSteinmanDebris). Breaking it on
    // the first visit left FindTelekinesis active with nothing to do.
    if (questBreaks && quest.quest)
        for (void* c : ObjArray(quest.quest, "Children"))
            if (GetBoolProp(c, "Completed") == 0) {
                questBreaks = false;
                break;
            }
    void* questArrow = nullptr;
    if (!quest.arrow.empty() && !EqI(quest.arrow, "None")) questArrow = FindActorByName(p, quest.arrow.c_str());
    for (void* a : labelled) {
        if (!IsA(a, "ReactiveActor") || IsA(a, "Pawn") || GetBoolProp(a, "bHidden") != 0 || g_breakHits[a] >= 4) continue;
        // Ice that a script waits to see melted (IceBlockage in front of Dandy Dental, quest "Find
        // Telekinesis"): always, within 4000 uu of the pawn or the arrow; Incinerate melts it.
        const bool ice = HasI(FullNameProp(a, "Label"), "ice") && HasI(ClassName(a), "ReactiveActor");
        // 2026-12-24 (pass 2, 2-SubBay "Open the hatch."): Padlock0 breaks on damage (ReactionDestroySelf) and its
        // Event_Padlock script opens PadlockDoor1; the quest title says nothing of breaking, so the autopilot "used" it
        // and stalled 2 min. A padlock near the pawn or the quest arrow is always a story breakable.
        const bool lock = HasI(ClassName(a), "Padlock");
        if (!questBreaks && !ice && !lock) continue;
        float dArrow = Dist(ActorLoc(a), questArrow ? ActorLoc(questArrow) : p.location);
        if (lock) dArrow = std::min(dArrow, Dist(ActorLoc(a), p.location));
        bool farIce = false;
        if (ice ? std::min(dArrow, Dist(ActorLoc(a), p.location)) > 4000.f : dArrow > 2500.f) {
            if (!ice) continue;
            farIce = true;
        }
        const std::string l = labelOf(a);
        // Destroyed/Died -> scripting system: a script waits for it to break (its message filter, not
        // TriggeredBy, names it). Damaged -> scripting system only counts with a story label.
        bool notifies = false;
        for (const char* arr : {"DestroyedReactions", "DiedReactions", "DamagedReactions"})
            for (void* r : ObjArray(a, arr))
                if (r && (HasI(ClassName(r), "NotifyScripting") || HasI(ObjectName(r), "NotifyScripting")) && (arr[1] != 'a' || storyLabels.count(l))) notifies = true;
        if (!notifies) continue;
        g_breakable.insert(a);
        if (farIce) {
            g_farIce.push_back(MakeRef(a));
            continue;
        }
        g_cands.push_back({MakeRef(a), ActorLoc(a), ObjectName(a), 3});
        ++nBreak;
    }
    for (void* a : g_exitObjs) {
        g_cands.push_back({MakeRef(a), ActorLoc(a), ObjectName(a), 2});
        ++nExit;
    }
    static std::string lastSummary;
    char sum[256];
    snprintf(sum, sizeof(sum), "%s: %d scripts, %u story labels, %d pending trigger volumes, %d story usables, %d breakables (+%u far ice), %d exits, %u usables",
             g_map.c_str(), scripts, static_cast<unsigned>(storyLabels.size()), nVol, nUse, nBreak, static_cast<unsigned>(g_farIce.size()), nExit,
             static_cast<unsigned>(g_usables.size()));
    if (lastSummary != sum || g_set.verbose) Log("autopilot: scan %s", sum);
    lastSummary = sum;
    QueryPerformanceCounter(&qe);
    auto ms = [&](const LARGE_INTEGER& x, const LARGE_INTEGER& y) { return 1000.0 * (y.QuadPart - x.QuadPart) / qf.QuadPart; };
    if (ms(q0, qe) > 40.0)
        Log("perf: autopilot scan %.1f ms: actors %.1f (%u), script labels %.1f, gates %.1f, classify %.1f, candidates %.1f", ms(q0, qe), ms(q0, qa),
            static_cast<unsigned>(all.size()), ms(qa, qb), ms(qb, qc), ms(qc, qd), ms(qd, qe));
}

bool Blacklisted(const std::string& key) {
    auto it = g_blacklist.find(key);
    return it != g_blacklist.end() && it->second > g_now;
}
bool IsStoryHolderKey(const std::string& key);
void Blacklist(const std::string& key, float seconds, const char* why) {
    // User (18:5x): "they're not grabbing the bomb part": a story item the level waits for is never given up
    // for long (NitroglycerinPickup0 was dropped for 180 s twice): retried after 20 s.
    // 2026-12-25 (5-Hephaestus FindEMPBomb, 10+ min): NitroglycerinPickup0 behind the locked WahlsOfficeDoor (no script in
    // this level opens it now) was retried every 20 s, and each retry cut off the 5,200 uu GPS walk to the quest arrow.
    // A locked gate keeps its own (longer) time.
    if (seconds > 20.f && IsStoryHolderKey(key) && strncmp(why, "no nav path", 11) != 0 && strncmp(why, "behind locked gate", 18) != 0) {
        seconds = 20.f;
        Log("autopilot: %s holds a story item: retry in 20 s, not %s", key.c_str(), why);
    }
    g_blacklist[key] = g_now + seconds;
    Log("autopilot: giving up on %s for %.0f s (%s)", key.c_str(), seconds, why);
    // 2026-12-23 (0-Lighthouse): a manual goto or route waypoint is chosen before the blacklist is read, so giving up
    // on one re-chose it every frame (5,388 "path (direct) new" lines in 4 s). The goto ends; the waypoint is skipped.
    if (key.rfind("goto:", 0) == 0 && g_manual) {
        g_manual = false;
        Log("autopilot: manual goto dropped (%s)", why);
    } else if (key.rfind("route:", 0) == 0 && g_routeIdx < g_route.size() && key == "route:" + std::to_string(g_routeIdx)) {
        Log("autopilot: route %s: waypoint #%u %s skipped (%s)", g_map.c_str(), static_cast<unsigned>(g_routeIdx),
            V3(g_route[g_routeIdx]).c_str(), why);
        ++g_routeIdx;
    }
}

// Exits (level-exit volumes, transition doors, metro switches) are taken only when the story points
// there: the quest arrow (or GPS) is next to the exit or in its zone, or the quest's arrow is in
// another map. Without any arrow, only once nothing else is left to explore (ChooseTarget asks for
// exits last), and that is logged. Shift 2 rode the metro and the bulkheads before the quests led
// there and skipped the 2-Fisheries freezer and most of 2-SubBay.
// A quest that is done by travelling: "Go to / Leave / Travel / Escape ..." in its title or name.
// 2026-12-24 (3-Market CraftMPRUpdateA "Create the Lazarus Vector.", arrow CraftingStation0@3-Arcadia): the arrow is in
// another level, so the way on is this level's exit; the host collected audio logs instead.
bool ArrowInOtherLevel(const QuestInfo& q) {
    return !q.arrow.empty() && !EqI(q.arrow, "None") && !q.arrowLevel.empty() && !EqI(q.arrowLevel, "None") && !EqI(q.arrowLevel, g_map);
}
bool IsTravelQuest(const QuestInfo& q) {
    // Shift 18: 7-Science ReturnToTesting "Return to Proving Grounds." (arrow ZoneInfo0 holds ToGauntDoor0 -> 7-Gauntlet).
    for (const char* w : {"Go to ", "Leave ", "Travel ", "Escape ", "Return to "})
        if (q.title.rfind(w, 0) == 0) return true;
    for (const char* w : {"GoTo", "Leave", "Travel", "Escape", "ReturnTo"})
        if (HasI(q.id, w)) return true;
    return false;
}
void* NoArrowQuestVolume(const LocalPlayer& p, const std::string& questId, bool allowExit, std::string& why,
                         const std::set<void*>* skip);
extern std::set<void*> g_noArrowUsed;
// 2026-12-24 (5-Ryan KillRyan "Kill Andrew Ryan.", no arrow): with nothing reachable left, the host took the back exit to
// 5-Hephaestus while FoundRyanTV (the trigger that starts the scene) was still in 5-Ryan. A no-arrow quest that is not
// travel-like keeps the level while a trigger named for it is unused here (the no-arrow teleport reaches it).
bool QuestTriggerLeftHere(const LocalPlayer& p, const QuestInfo& q, std::string& which) {
    static std::string key;
    static float at = -1e9f;
    static bool left = false;
    static std::string name;
    const std::string k = g_map + "|" + q.id + "|" + std::to_string(g_noArrowUsed.size());
    if (k != key || g_now - at > 30.f) {
        key = k;
        at = g_now;
        std::string why;
        void* v = NoArrowQuestVolume(p, q.id, false, why, &g_noArrowUsed);
        left = v != nullptr;
        name = v ? ObjectName(v) + " (" + why + ")" : "";
    }
    which = name;
    return left;
}
bool ExitAllowed(const LocalPlayer& p, const Cand& c, std::string& why) {
    if (!c.ref.Valid()) return false;
    const QuestInfo q = ReadQuest(p);
    if (LeadsBack(c.ref.a)) {
        // Back to the previous map only when the story sends the player there ("Create the Lazarus
        // Vector." in 3-Market points at the crafting station in 3-Arcadia).
        if (!EqI(q.arrowLevel, g_prevMap)) {
            why = "leads back to " + g_prevMap;
            return false;
        }
        why = "quest '" + q.id + "' points back into " + q.arrowLevel;
        return true;
    }
    Target arrow;
    const bool gps = ReadGps(p, arrow);
    const bool haveArrow = gps || ReadQuestArrow(p, arrow);
    if (haveArrow) {
        const bool isNear = arrow.zone ? ZoneOf(c.ref.a) == arrow.zone || Dist(arrow.loc, c.p) < 1500.f : Dist(arrow.loc, c.p) < 3000.f;
        why = std::string(isNear ? "next to the " : "away from the ") + (gps ? "GPS target " : "quest arrow ") + arrow.name;
        // Shift 17 (coordinator; 7-Science SearchProtector 00:29: the zone arrow ZoneInfo0 holds ToGauntDoor0, the
        // host went for 7-Gauntlet before the level's story was done): a nearby exit only for a travel quest, or
        // with the arrow on the exit itself.
        // Shift 18 (7-Science EscortGathererToEnd "Escort the Little Sister"): the arrow is the escorted sister; EscortPart
        // walks her to GathererWaitPoint (PathNode63, 370 uu from ToGauntDoor0) "to wait for level transition". An
        // escort quest whose arrow waits within 800 uu of the exit takes it.
        // Only once she has arrived (coordinator): standing still (under 20 uu/s), not while she walks past.
        FVector av{};
        const bool still = arrow.actor.Valid() && VecProp(arrow.actor.a, "Velocity", av) && sqrtf(av.X * av.X + av.Y * av.Y) < 20.f;
        const bool escortAtExit = HasI(q.id, "Escort") && Dist(arrow.loc, c.p) < 800.f && still;
        if (isNear && !IsTravelQuest(q) && !escortAtExit && Dist(arrow.loc, c.p) > 300.f) {
            why = "exit ignored: quest " + q.id + " isn't a travel quest";
            return false;
        }
        return isNear;
    }
    if (!q.arrow.empty() && !EqI(q.arrow, "None") && !q.arrowLevel.empty() && !EqI(q.arrowLevel, "None") && !EqI(q.arrowLevel, g_map)) {
        why = "quest '" + q.id + "' points into " + q.arrowLevel;
        return true;
    }
    std::string trig;
    if (!IsTravelQuest(q) && q.title.rfind("Find the ", 0) != 0 && QuestTriggerLeftHere(p, q, trig)) {
        why = "exit refused: no arrow (quest '" + q.id + "'), but its trigger " + trig + " is still in this level";
        return false;
    }
    why = "no arrow (quest '" + q.id + "'), nothing else left to explore";
    return true;
}

// Names in a quest's title ("Kill Silas Cobb." -> Silas, Cobb): capitalised words after the first,
// at least 4 letters. Cohen's disciple quests have no arrow; the level's story triggers and scripts
// for them carry the name in their labels (CobbLookTrigger1, CobbRantingTrigger).
std::vector<std::string> QuestNameWords(const QuestInfo& q) {
    std::vector<std::string> out;
    std::string w;
    int idx = 0;
    auto flush = [&]() {
        if (idx > 0 && w.size() >= 4 && isupper(static_cast<unsigned char>(w[0])) && !EqI(w, "The") && !EqI(w, "Little") &&
            !EqI(w, "Sister") && !EqI(w, "Sisters") && !EqI(w, "Rapture") && !EqI(w, "ADAM"))
            out.push_back(w);
        if (!w.empty()) ++idx;
        w.clear();
    };
    for (char ch : q.title) {
        if (isalpha(static_cast<unsigned char>(ch))) w += ch;
        else flush();
    }
    flush();
    return out;
}

FVector g_goToArrow{};
std::string g_goToQuest, g_goToMap;  // the quest done last here, when it is a "Go to ..." with its arrow here
float g_goToAt = -1e9f;
float g_questSince = 0.f;  // when the open quest last changed (set by the quest-stall rule)
bool PickExploreImpl(const LocalPlayer& p, Target& t, int wantKind);
bool PickExplore(const LocalPlayer& p, Target& t, int wantKind) { return PickExploreImpl(p, t, wantKind); }
// An arrowless quest's story trigger named for it (g_qnameCands), not reached yet.
bool QnameCandOpen() {
    for (auto& c : g_cands)
        if (c.kind == 0 && g_qnameCands.count(c.ref.a) && c.ref.Valid() && !Blacklisted("explore:" + c.name)) return true;
    return false;
}
bool ApMove(void* actor, const FVector& loc, bool noCheck);
bool PickExploreImpl(const LocalPlayer& p, Target& t, int wantKind) {
    // Keep the current choice while it is still valid.
    const Cand* best = nullptr;
    float bestScore = 1e30f;
    std::string bestWhy;
    // Story work at the quest arrow comes first: a zone arrow counts as reached at its edge (3-Arcadia:
    // "Collect a rose specimen", ZoneInfo6 reached on a balcony 400 uu above the roses, then the
    // autopilot walked off to a crawl space 4500 uu away and back, over and over).
    Target arrow;
    const bool haveArrow = ReadGps(p, arrow) || ReadQuestArrow(p, arrow);
    const std::vector<std::string> qWords = haveArrow ? std::vector<std::string>{} : QuestNameWords(ReadQuest(p));
    // 2026-12-25 (4-Recreation KillCobb): the current choice (a keypad 4000 uu off, walked to for minutes) was kept
    // over a story trigger named for the arrowless quest (CobbLookTrigger0). Such a trigger, while open, ends that.
    const bool qnameOpen = QnameCandOpen();
    for (auto& c : g_cands) {
        if (wantKind == 2 ? c.kind != 2 : c.kind == 2) continue;
        std::string why;
        if (c.kind == 2 && !ExitAllowed(p, c, why)) {
            Fail("exitno:" + g_map + c.name + why, "exit %s not taken: %s", c.name.c_str(), why.c_str());
            continue;
        }
        const std::string key = std::string(c.kind == 2 ? "exit:" : "explore:") + c.name;
        if (Blacklisted(key) || !c.ref.Valid() || !PlacedTarget(c.ref.a)) continue;
        if (c.kind == 0 && !g_qnameCands.count(c.ref.a) && !TriggerPending(c.ref.a)) continue;
        if (c.kind == 1 && g_used.count(c.ref.a)) continue;
        if (key == g_explKey && !(qnameOpen && !g_qnameCands.count(c.ref.a))) {
            best = &c;
            break;
        }
        if (c.kind == 1 && g_useFailAt.count(c.ref.a) && g_now - g_useFailAt[c.ref.a] < 20.f) continue;
        // A story usable that refuses use right now (the plasmid before Atlas_PlasmidIntro, the
        // SteinmanDebrisBlockageSign) is not worth the trip; it is picked once it says yes.
        if (c.kind == 1 && !CanBeUsedNow(c.ref.a)) continue;
        float score = Dist(p.location, c.p) + 1.5f * fabsf(c.p.Z - p.location.Z);
        // A story usable refused to be used (the plasmid before Atlas_PlasmidIntroTV has fired): the
        // story triggers around it are probably what unlocks it.
        if (c.kind == 0)
            for (auto& f : g_useFailAt)
                if (g_now - f.second < 120.f && !g_used.count(f.first) && Dist(ActorLoc(f.first), c.p) < 2000.f) score *= 0.3f;
        if (haveArrow && c.kind != 2 && (arrow.zone ? ZoneOf(c.ref.a) == arrow.zone : Dist(arrow.loc, c.p) < 2000.f)) score *= 0.1f;
        // No arrow: story work labelled with a name from the quest title ("Kill Silas Cobb." ->
        // CobbRantingTrigger) comes first.
        if (c.kind != 2)
            for (auto& w : qWords)
                if (LabelHas(c.ref.a, w.c_str()) || HasI(c.name, w.c_str())) {
                    score *= 0.05f;
                    why = "quest name '" + w + "'";
                    break;
                }
        if (c.kind == 1) score *= 0.4f;  // story usables (radio, wrench, plasmid) first: they gate the story
        // A breakable the active quest asks for (the debris in front of Steinman) before anything
        // else: at 0.4 the loot and switches on the way kept winning until the stalled-quest rule.
        if (c.kind == 3) score *= 0.05f;
        if (score < bestScore) {
            bestScore = score;
            best = &c;
            bestWhy = why;
        }
    }
    if (!best) return false;
    if (best->kind == 2 && ("exit:" + best->name) != g_explKey)
        Log("autopilot: exit %s allowed: %s", best->name.c_str(), bestWhy.c_str());
    else if (best->kind != 2 && !bestWhy.empty() && ("explore:" + best->name) != g_explKey)
        Log("autopilot: explore %s first: %s (no arrow)", best->name.c_str(), bestWhy.c_str());
    t.kind = best->kind == 2 ? TKind::Exit : TKind::Explore;
    t.actor = best->ref;
    t.loc = IsA(best->ref.a, "InPlayerViewTrigger") ? best->p : ActorLoc(best->ref.a);  // its seeing node (see the scan)
    t.volume = best->kind == 0 || IsA(best->ref.a, "Volume");
    t.usable = best->kind == 1 || (best->kind != 3 && IsUsableObject(best->ref.a));
    t.name = best->name + " (" + ClassName(best->ref.a) + ")";
    t.key = std::string(best->kind == 2 ? "exit:" : "explore:") + best->name;
    g_explKey = t.key;
    return true;
}

// Containers the autopilot opened (time of the last open), and whether the loot screen is up.
std::map<void*, float> g_containerOpenAt;
std::map<void*, int> g_containerTries;    // opens without a loot screen
std::set<void*> g_containerSearched;      // opened with the loot screen up
bool IsContainerActor(void* a) {
    return a && !IsA(a, "Pawn") &&
           (GetObjectProp(a, "Container") || IsA(a, "StaticMeshContainer") || IsA(a, "AnimatedContainer"));
}
bool ContainerUiOpen(void* pawn) {
    void* im = pawn ? GetObjectProp(pawn, "InventoryManager") : nullptr;
    return im && GetObjectProp(im, "CurrentContainer");
}
// Opens `box` (container actor or body) the way a use does, takes every slot and closes the loot
// screen. ShockPlayer.TakeAll only starts a timer (TakeAllTimerDelegate) that takes one slot per
// tick, so closing right after it left slots 1-2 behind (credits, chlorophyll): TakeSlot(i) takes
// each slot now. Returns whether the loot screen came up.
// 2026-12-24 (pass 2, 1-Medical): the guest's combat loot opened Steinman's body while the host's grant was still on
// its way (screen 0, nothing taken); the loot screen came up 60 ms later and stayed open 21 s, holding the lease,
// so the host could not take the quarantine key ("being searched by player 1; not opening") and four hard-stuck
// teleports followed. A loot open with no screen yet is finished when the screen comes (take all, close), or
// closed after 3 s.
static void* g_lootPendingBox = nullptr;
static float g_lootPendingUntil = 0.f;
int TakeAllAndClose(const LocalPlayer& p, bool& closed) {
    int took = 0;
    const int ps = FunctionParmsSize(p.pawn, L"TakeSlot");
    for (int i = 0; i < 3 && ps >= 4 && ps <= 16; ++i) {
        uint8_t parms[16] = {};
        memcpy(parms, &i, 4);
        if (ContainerUiOpen(p.pawn) && CallFunction(p.pawn, L"TakeSlot", parms, static_cast<size_t>(ps))) ++took;
    }
    closed = ContainerUiOpen(p.pawn) && CallFunction(p.pawn, L"CloseContainer");
    return took;
}
void LootPendingTick(const LocalPlayer& p) {
    if (!g_lootPendingBox || !p.pawn) return;
    if (ContainerUiOpen(p.pawn)) {
        bool closed = false;
        const int took = TakeAllAndClose(p, closed);
        Log("autopilot: loot screen of %s came after the grant: TakeSlot x%d, CloseContainer %d", ObjectName(g_lootPendingBox).c_str(), took, closed);
        g_lootPendingBox = nullptr;
    } else if (g_now > g_lootPendingUntil) {
        g_lootPendingBox = nullptr;
    }
}
bool LootNow(const LocalPlayer& p, void* box, std::string& how) {
    const bool opened = CallFunction(p.controller, L"DispatchOnUsedEvents", &box, sizeof(box));
    const bool ui = ContainerUiOpen(p.pawn);
    if (opened && !ui && !IsHost()) g_lootPendingBox = box, g_lootPendingUntil = g_now + 3.f;
    int took = 0;
    const int ps = FunctionParmsSize(p.pawn, L"TakeSlot");
    for (int i = 0; ui && i < 3 && ps >= 4 && ps <= 16; ++i) {
        uint8_t parms[16] = {};
        memcpy(parms, &i, 4);
        if (ContainerUiOpen(p.pawn) && CallFunction(p.pawn, L"TakeSlot", parms, static_cast<size_t>(ps))) ++took;
    }
    const bool closed = ui && ContainerUiOpen(p.pawn) && CallFunction(p.pawn, L"CloseContainer");
    char b[96];
    snprintf(b, sizeof(b), "open %d, screen %d, TakeSlot x%d (parms %d), CloseContainer %d", opened, ui, took, ps, closed);
    how = b;
    return ui;
}

// A floor pickup (ammo, money, hypos, plasmids) is taken by the use key, not a loot screen
// (14:20:58: DispatchOnUsedEvents on PhysicalPlasmidPickup1 -> "pickup did not happen").
bool IsFloorPickup(void* a) { return a && !IsA(a, "Pawn") && !GetObjectProp(a, "Container") && HasI(ClassName(a), "Pickup"); }
// Why a corpse opened no loot screen (guest 14:19:47: a replica corpse, screen 0).
std::string CorpseLootInfo(void* a) {
    void* c = IsA(a, "Pawn") ? GetObjectProp(a, "LootContainer") : GetObjectProp(a, "Container");
    uint32_t f = 0;
    int stacks = 0;
    if (c) {
        Rd(U(c) + 0x54, f);
        for (int i = 0; i < 3; ++i) {
            uintptr_t slot = 0, stack = 0;
            if (Rd(U(c) + 0x40 + 4 * i, slot) && slot && Rd(slot + 0x44, stack) && stack) ++stacks;
        }
    }
    char b[128];
    snprintf(b, sizeof(b), "container %p flags %#x, %d slots with items, replica %d", c, f, stacks, IsEnemyReplica(a));
    return b;
}

// The quest arrow sits on a container that was searched, and the quest is still open ("Obtain 7
// Enzyme Samples.": the arrow stays on hive Q, the samples are spread over the 26 apiary hives).
// Search the other containers of the same class around the arrow, nearest first, as a player does.
std::vector<ActorRef> g_siblings;
void* g_siblingsOf = nullptr;
void ResetContainerState() {
    g_containerOpenAt.clear();
    g_containerTries.clear();
    g_containerSearched.clear();
    g_siblings.clear();
    g_siblingsOf = nullptr;
}
bool PickSiblingContainer(const LocalPlayer& p, Target& t) {
    PERF_SCOPE("ap.PickSiblingContainer");
    QuestInfo q = ReadQuest(p);
    if (q.arrow.empty() || EqI(q.arrow, "None")) return false;
    if (!q.arrowLevel.empty() && !EqI(q.arrowLevel, "None") && !EqI(q.arrowLevel, g_map)) return false;
    void* arrow = FindActorByName(p, q.arrow);
    if (!IsContainerActor(arrow) || !g_containerOpenAt.count(arrow)) return false;
    const FVector at = ActorLoc(arrow);
    if (g_siblingsOf != arrow) {
        g_siblingsOf = arrow;
        g_siblings.clear();
        const std::string cls = ClassName(arrow);
        void* level = ActorLevel(p.pawn);
        for (void* a : FindObjectsOfClass(cls.c_str(), "", 256)) {
            if (a != arrow && ClassName(a) == cls && ActorLevel(a) == level && Dist(ActorLoc(a), at) <= 3000.f)
                g_siblings.push_back(MakeRef(a));
        }
        Log("autopilot: quest '%s' still open after searching %s: %zu more %s within 3000 uu to search", q.id.c_str(),
            q.arrow.c_str(), g_siblings.size(), cls.c_str());
    }
    void* best = nullptr;
    float bd = 1e9f;
    for (auto& r : g_siblings) {
        if (!r.Valid() || g_containerSearched.count(r.a) || g_containerTries[r.a] >= 3 ||
            (g_containerOpenAt.count(r.a) && g_now - g_containerOpenAt[r.a] < 40.f) || GetBoolProp(r.a, "bHidden") == 1 ||
            Blacklisted("sibling:" + ObjectName(r.a)))
            continue;
        const float d = Dist(ActorLoc(r.a), p.location);
        if (d < bd) {
            bd = d;
            best = r.a;
        }
    }
    if (!best) return false;
    t.kind = TKind::Quest;
    t.actor = MakeRef(best);
    t.loc = ActorLoc(best);
    t.name = q.id + " -> " + ObjectName(best) + " (" + ClassName(best) + " like the arrow's " + q.arrow + ")";
    t.key = "sibling:" + ObjectName(best);
    return true;
}

// An open "Obtain 7 Chlorophyll Solution." quest with no arrow: the item comes from loot rolls
// (3-Market checkDropChloro un-filters ChlorophyllSolutionComponent for loot rolling), so search
// containers and bodies, nearest first, as a player would. Searched ones are known from the
// container's PlayerSearched flag (bit 1 at +0x54 of the Container object), so a reload keeps them.
std::vector<ActorRef> g_lootBoxes;
std::map<void*, int> g_lootPicks;
float g_lootListAt = -1e9f;
bool QuestWantsLoot(const QuestInfo& q) {
    if (q.id.empty() || !(q.arrow.empty() || EqI(q.arrow, "None"))) return false;
    return q.title.rfind("Obtain ", 0) == 0 || q.title.rfind("Collect ", 0) == 0 || HasI(q.id, "Gather");
}
void* LootOf(void* a) {
    if (!a) return nullptr;
    if (IsA(a, "Pawn")) return FloatProp(a, "Health", 1.f) <= 0.f ? GetObjectProp(a, "LootContainer") : nullptr;
    // Locked loot (keypad safes, hackable safes) needs its code or a hack first: not searched here.
    const std::string cls = ClassName(a);
    if (IsA(a, "KeypadContainer") || HasI(cls, "Safe") || HasI(cls, "Hack")) return nullptr;
    return GetObjectProp(a, "Container");
}
bool LootSearched(void* a) {
    void* c = LootOf(a);
    uint32_t f = 0;
    if (!c || !Rd(U(c) + 0x54, f)) return true;
    if ((f & 2) == 0) return false;
    // Searched, but something was left in it (Container.LootSlots[3] at +0x40, LootSlot.Loot at +0x44).
    for (int i = 0; i < 3; ++i) {
        uintptr_t slot = 0, stack = 0;
        if (Rd(U(c) + 0x40 + 4 * i, slot) && slot && Rd(slot + 0x44, stack) && stack) return false;
    }
    return true;
}
bool PickLootTarget(const LocalPlayer& p, Target& t) {
    PERF_SCOPE("ap.PickLootTarget");
    if (g_role != Role::Objective) return false;
    const QuestInfo q = ReadQuest(p);
    if (!QuestWantsLoot(q)) return false;
    if (g_now - g_lootListAt > 15.f) {
        g_lootListAt = g_now;
        g_lootBoxes.clear();
        void* level = ActorLevel(p.pawn);
        for (const char* cls : {"StaticMeshContainer", "AnimatedContainer", "Pawn"})
            for (void* a : FindObjectsOfClass(cls, "", 4096))
                if (ActorLevel(a) == level && a != p.pawn && !IsA(a, "ShockPlayer") && PuppetOwnerOf(a) < 0 && LootOf(a) &&
                    !LootSearched(a))
                    g_lootBoxes.push_back(MakeRef(a));
    }
    void* best = nullptr;
    float bd = 1e9f;
    for (auto& r : g_lootBoxes) {
        if (!r.Valid() || g_containerSearched.count(r.a) || g_containerTries[r.a] >= 3 || g_lootPicks[r.a] >= 3 ||
            GetBoolProp(r.a, "bHidden") == 1 || LootSearched(r.a) || Blacklisted("loot:" + ObjectName(r.a)))
            continue;
        // Distance, a climb costs more, and another zone (another room or floor) costs 1500 uu:
        // a cheap stand-in for reachability.
        const float d = Dist(ActorLoc(r.a), p.location) + fabsf(ActorLoc(r.a).Z - p.location.Z) * 2.f +
                        (ZoneOf(r.a) != ZoneOf(p.pawn) ? 1500.f : 0.f) + 1000.f * (g_lootPicks[r.a] > 0 ? g_lootPicks[r.a] - 1 : 0);
        if (d < bd) {
            bd = d;
            best = r.a;
        }
    }
    if (!best) {
        Fail("loot-none:" + g_map + q.id, "quest '%s' (\"%s\") wants loot: no unsearched container or body left; exploring", q.id.c_str(),
             q.title.c_str());
        return false;
    }
    t.kind = TKind::Explore;
    t.actor = MakeRef(best);
    t.loc = ActorLoc(best);
    t.name = ObjectName(best) + " (" + ClassName(best) + ", search for '" + q.title + "')";
    t.key = "loot:" + ObjectName(best);
    if (g_target.key != t.key) ++g_lootPicks[best];
    return true;
}

// Story items held by a body, container or pickup: an enabled level script waits for the player to
// receive a class (MessageReceivedInventory.ActualClass). 5-Hephaestus: GotDoorLockClue waits for
// R-34, an audio log in Anya Andersdotter's body (DeadBodyContainer31); the core door (ToCoreDoors)
// opens after it. Its TriggeredBy is 'all', so the gate rule found no unlocker. The item classes a
// slot holds: LootSlot.Loot (rolled ItemStack, class at +0x50) or LootSlot.LootSpec.ItemClass.
void SlotItemClasses(void* slot, std::vector<void*>& out) {
    if (!slot) return;
    uintptr_t stack = 0, cls = 0;
    if (Rd(U(slot) + 0x44, stack) && stack && Rd(stack + 0x50, cls) && cls) out.push_back(reinterpret_cast<void*>(cls));
    void* spec = GetObjectProp(slot, "LootSpec");
    if (void* c = spec ? GetObjectProp(spec, "ItemClass") : nullptr) out.push_back(c);
}
std::vector<void*> HeldItemClasses(void* a) {
    std::vector<void*> out;
    if (IsA(a, "Pickup")) {
        SlotItemClasses(GetObjectProp(a, "LootSlot"), out);
        return out;
    }
    void* c = IsA(a, "Pawn") ? GetObjectProp(a, "LootContainer") : GetObjectProp(a, "Container");
    for (int i = 0; c && i < 3; ++i) {
        uintptr_t slot = 0;
        if (Rd(U(c) + 0x40 + 4 * i, slot) && slot) SlotItemClasses(reinterpret_cast<void*>(slot), out);
    }
    return out;
}
struct StoryHolder {
    ActorRef a;
    std::string item, script;
    void* cls = nullptr;
};
std::vector<StoryHolder> g_storyHolders;
// Quest parts (shift 10, 5-Hephaestus AssembleBomb "Finish Kyburz's EMP Bomb"): a story usable's script
// takes items from the player (ActionRemoveItemsFromPlayer): EMPBombCasing -> Script11 takes IonicGelCan x2,
// Nitroglycerin x1, R-34 x4, one branch each; with none it only shows EMPNotEnough. The casing is a workbench
// prop, not a pickup: the parts are collected elsewhere, then the casing is used once per complete part.
struct QuestPart {
    void* cls = nullptr;
    int need = 1;
    std::string script, usableLabel;
};
std::vector<QuestPart> g_questParts;
std::set<void*> g_partInstalled;  // part classes this map's usable took (count fell from >= need to below)
std::string g_partsMap;
std::map<void*, int> g_partCountSeen;
std::map<std::string, int> g_partUses;  // "partuse:" target -> arrivals (uses) at the usable
// Story pickup verification: the item count before the pickup/search, checked 4 s later.
struct PickupCheck {
    ActorRef a;
    void* cls = nullptr;
    int before = 0;
    float at = 0.f;
    int tries = 0;
};
std::vector<PickupCheck> g_pickupChecks;
bool IsStoryHolderKey(const std::string& key) {
    const size_t c = key.find(':');
    const std::string name = c == std::string::npos ? key : key.substr(c + 1);
    for (auto& h : g_storyHolders)
        if (h.a.Valid() && ObjectName(h.a.a) == name) return true;
    return false;
}
float g_storyHoldersAt = -1e9f;
std::string g_storyHoldersMap;
void ScanStoryHolders(const LocalPlayer& p) {
    g_storyHolders.clear();
    void* level = ActorLevel(p.pawn);
    std::map<void*, std::string> wanted;  // class -> script
    std::map<std::string, std::pair<void*, std::string>> clearLabels;  // container label -> (filter, script)
    for (void* s : FindObjectsOfClass("Script", "", 8000)) {
        if (ObjectPath(s).find(g_map) != 0 || GetBoolProp(s, "enabled") != 1) continue;
        void* f = GetObjectProp(s, "messageFilter");
        if (!f || !IsA(f, "MessageReceivedInventory")) continue;
        void* c = GetObjectProp(f, "ActualClass");
        // Shift 17 (7-Science SearchProtector "Search a Big Daddy corpse."): GotPCS waits for ProtectorControls
        // ("0 holders here": the corpses are Booty actors, not scanned) and, once it fires, empties the corpses
        // ProRosieBooty0/1 (ActionClearContainer). The containers a received-item script clears hold what it waits for.
        for (void* act : ObjArray(s, "Actions"))
            if (ClassName(act) == "ActionClearContainer") {
                const std::string lab = FullNameProp(act, "ContainerLabel");
                if (!lab.empty() && !EqI(lab, "None")) clearLabels[Lower(lab)] = {c ? c : f, ObjectName(s) + " '" + FullNameProp(s, "Label") + "'"};
            }
        if (!c) continue;
        const std::string cn = ObjectName(c);
        if (HasI(cn, "scotch") || HasI(cn, "vodka") || HasI(cn, "whisk") || HasI(cn, "beer") || HasI(cn, "wine") || HasI(cn, "champagne") ||
            HasI(cn, "alcohol"))
            continue;
        wanted[c] = ObjectName(s) + " '" + FullNameProp(s, "Label") + "'";
    }
    // Parts a story usable's script takes (see QuestPart).
    g_questParts.clear();
    if (g_partsMap != g_map) {
        g_partsMap = g_map;
        g_partInstalled.clear();
        g_partCountSeen.clear();
        g_pickupChecks.clear();
        g_partUses.clear();
    }
    for (void* act : FindObjectsOfClass("ActionRemoveItemsFromPlayer", "", 4000)) {
        void* s = GetObjectProp(act, "parentScript");
        if (!s || ObjectPath(s).find(g_map) != 0 || GetBoolProp(s, "enabled") != 1) continue;
        void* f = GetObjectProp(s, "messageFilter");
        void* c = GetObjectProp(act, "ItemClass");
        const std::string by = StrProp(s, "TriggeredBy");
        // Script11 has no messageFilter object (None); its scriptMessageClass is MessageRAReacted.
        void* mc = GetObjectProp(s, "scriptMessageClass");
        const bool ra = (f && IsA(f, "MessageRAReacted")) || (mc && EqI(ObjectName(mc), "MessageRAReacted"));
        if (!c || !ra || by.empty() || HasI(by, "gimme")) continue;
        QuestPart qp;
        qp.cls = c;
        qp.need = std::max(1, IntProp(act, "StackSize", 1));
        qp.script = ObjectName(s) + " '" + FullNameProp(s, "Label") + "'";
        qp.usableLabel = SplitLabels(by).empty() ? by : SplitLabels(by)[0];
        g_questParts.push_back(qp);
        if (!wanted.count(c)) wanted[c] = qp.script + " (part x" + std::to_string(qp.need) + " for " + qp.usableLabel + ")";
    }
    if (!clearLabels.empty())
        for (const char* cls : {"Booty", "StaticMeshContainer", "AnimatedContainer"})
            for (void* a : FindObjectsOfClass(cls, "", 8192)) {
                if (ActorLevel(a) != level || !GetObjectProp(a, "Container")) continue;
                auto it = clearLabels.find(Lower(FullNameProp(a, "Label")));
                if (it == clearLabels.end() || g_containerSearched.count(a)) continue;
                if (std::find_if(g_storyHolders.begin(), g_storyHolders.end(), [&](const StoryHolder& h) { return h.a.a == a; }) != g_storyHolders.end())
                    continue;
                g_storyHolders.push_back({MakeRef(a), "item of " + it->second.second, it->second.second, it->second.first});
                Fail("storyitem:" + g_map + ObjectName(a), "story holder %s (%s, cleared by script %s once it got its item) at %s", ObjectName(a).c_str(),
                     ClassName(a).c_str(), it->second.second.c_str(), V3(ActorLoc(a)).c_str());
            }
    if (wanted.empty()) return;
    std::map<void*, std::vector<void*>> holders;
    // Containers named by label in MessagePlayerRemovedItemFromContainer filters (FoundR34Free..E: containers
    // 'R34Free', 'R34FreeB'.. hold the R-34 wires; their loot slots read empty here, so HeldItemClasses misses them).
    {
        std::map<std::string, void*> byName;
        for (auto& w : wanted) byName[Lower(ObjectName(w.first))] = w.first;
        std::map<std::string, void*> labelWant;  // container label -> class
        for (void* s : FindObjectsOfClass("Script", "", 8000)) {
            if (ObjectPath(s).find(g_map) != 0 || GetBoolProp(s, "enabled") != 1) continue;
            void* f = GetObjectProp(s, "messageFilter");
            if (!f || !IsA(f, "MessagePlayerRemovedItemFromContainer")) continue;
            auto it = byName.find(Lower(FullNameProp(f, "ItemClass")));
            const std::string lab = FullNameProp(f, "ContainerLabel");
            if (it != byName.end() && !lab.empty() && !EqI(lab, "None")) labelWant[Lower(lab)] = it->second;
        }
        if (!labelWant.empty())
            for (const char* cls : {"StaticMeshContainer", "AnimatedContainer", "Actor"})
                for (void* a : FindObjectsOfClass(cls, "", 20000)) {
                    if (ActorLevel(a) != level) continue;
                    auto it = labelWant.find(Lower(FullNameProp(a, "Label")));
                    if (it == labelWant.end()) continue;
                    auto& v = holders[it->second];
                    if (std::find(v.begin(), v.end(), a) == v.end()) v.push_back(a);
                }
    }
    for (const char* cls : {"StaticMeshContainer", "AnimatedContainer", "Pawn", "Pickup"})
        for (void* a : FindObjectsOfClass(cls, "", 8192)) {
            if (ActorLevel(a) != level || a == p.pawn || IsA(a, "ShockPlayer") || PuppetOwnerOf(a) >= 0) continue;
            // Shift 9 (user: "one of the objectives is loot the Bouncer"): living enemies count too: kill, then loot.
            // 2026-12-24 (4-Recreation GoToFleetHall; 2-Fisheries before): gene tonics (Engineering/Physical/Combat
            // PlasmidPickup, scripts like 'GotPlasmidF' that only show the tonic tutorial) pulled the host 8,000 uu off the
            // quest arrow for minutes. A tonic is not story progress; story plasmids (Incinerate, Telekinesis) are other classes.
            if (HasI(ClassName(a), "EngineeringPlasmidPickup") || HasI(ClassName(a), "PhysicalPlasmidPickup") ||
                HasI(ClassName(a), "CombatPlasmidPickup"))
                continue;
            for (void* c : HeldItemClasses(a))
                if (wanted.count(c)) holders[c].push_back(a);
        }
    // 2026-12-25 (3-Market GatherWaterUpdateA "Obtain 7 Distilled Water.", 5/7): 13 things hold DistilledWaterComponent,
    // so the class was "not unique: ignored", the host circled the arrow (a plain Script) and the give cheat fired at 240 s.
    // The class an active "Obtain N <noun>" quest names is what the story waits for, however many hold it.
    std::string obtainNoun;
    {
        const QuestInfo q = ReadQuest(p);
        int n = 0;
        char noun[64] = {};
        if (!q.id.empty() && sscanf_s(q.title.c_str(), "Obtain %d %63[A-Za-z]", &n, noun, (unsigned)sizeof(noun)) == 2 && noun[0])
            obtainNoun = noun;
    }
    for (auto& w : wanted) {
        auto& hs = holders[w.first];
        // A story item is unique; a class many things hold (ammo, hypos) is not what a story waits for.
        bool isPart = false;
        for (auto& qp : g_questParts) isPart = isPart || qp.cls == w.first;
        const bool questNoun = !obtainNoun.empty() && HasI(ObjectName(w.first), obtainNoun.c_str());
        if (hs.empty() || hs.size() > (isPart || questNoun ? (questNoun ? 64u : 16u) : 3u)) {
            Fail("storyitem:" + g_map + ObjectName(w.first), "story item %s (script %s): %zu holders here%s", ObjectName(w.first).c_str(),
                 w.second.c_str(), hs.size(), hs.size() > 3 ? " (not unique: ignored)" : "");
            continue;
        }
        for (void* a : hs) {
            if (std::find_if(g_storyHolders.begin(), g_storyHolders.end(), [&](const StoryHolder& h) { return h.a.a == a; }) != g_storyHolders.end())
                continue;
            g_storyHolders.push_back({MakeRef(a), ObjectName(w.first), w.second, w.first});
            const bool alive = IsA(a, "Pawn") && FloatProp(a, "Health", 0.f) > 0.f;
            Fail("storyitem:" + g_map + ObjectName(a) + (alive ? ":alive" : ""), "story item %s (script %s) is held by %s (%s%s) at %s",
                 ObjectName(w.first).c_str(), w.second.c_str(), ObjectName(a).c_str(), ClassName(a).c_str(),
                 alive ? ", ALIVE: to be killed, then looted" : "", V3(ActorLoc(a)).c_str());
        }
    }
}
// nearArrowOnly: before the GPS/quest arrow only a holder within 3000 uu of the active quest arrow (17:27:
// with HeatLossMonitoring open the host left its arrow for the Nitroglycerin of a later quest); others come
// after the arrow, as exploration.
bool PickStoryHolder(const LocalPlayer& p, Target& t, bool nearArrowOnly) {
    PERF_SCOPE("ap.PickStoryHolder");
    if (g_role != Role::Objective) return false;
    if (g_storyHoldersMap != g_map || g_now - g_storyHoldersAt > 20.f) {
        g_storyHoldersMap = g_map;
        g_storyHoldersAt = g_now;
        ScanStoryHolders(p);
    }
    // Quest parts: what the player holds, what a usable already took, and a complete part to install.
    const std::map<void*, int> inv = PlayerInventoryCounts(p.pawn);
    auto have = [&](void* c) { auto it = inv.find(c); return it == inv.end() ? 0 : it->second; };
    for (auto& qp : g_questParts) {
        const int n = have(qp.cls);
        auto seen = g_partCountSeen.find(qp.cls);
        if (seen != g_partCountSeen.end() && seen->second >= qp.need && n < qp.need && !g_partInstalled.count(qp.cls)) {
            g_partInstalled.insert(qp.cls);
            Log("autopilot: part %s x%d installed by %s (count %d -> %d)", ObjectName(qp.cls).c_str(), qp.need, qp.script.c_str(), seen->second, n);
        }
        if (seen == g_partCountSeen.end() || seen->second != n)
            Log("autopilot: part %s for %s: have %d of %d%s", ObjectName(qp.cls).c_str(), qp.usableLabel.c_str(), n, qp.need,
                g_partInstalled.count(qp.cls) ? " (installed)" : "");
        g_partCountSeen[qp.cls] = n;
    }
    // Story pickups: did the item arrive? (user, shift 9-10: "they're not grabbing the bomb part")
    for (auto it = g_pickupChecks.begin(); it != g_pickupChecks.end();) {
        if (g_now - it->at < 4.f) {
            ++it;
            continue;
        }
        const int n = have(it->cls);
        void* a = it->a.Valid() ? it->a.a : nullptr;
        if (n > it->before) {
            Log("autopilot: story pickup %s taken (%s %d -> %d)", a ? ObjectName(a).c_str() : "?", ObjectName(it->cls).c_str(), it->before, n);
        } else if (a && ActorLive(a) && it->tries < 3) {
            // Not in the inventory: try the other way (touch for a floor pickup, the loot path again for a container).
            g_containerSearched.erase(a);
            g_used.erase(a);
            g_containerTries[a] = 0;
            g_blacklist.erase("storyloot:" + ObjectName(a));
            std::string how = "retry by walking to it again";
            if (IsFloorPickup(a) && FunctionParmsSize(a, L"Touch") == 4) {
                void* pawn = p.pawn;
                how = std::string("Touch(pawn) -> ") + (CallFunction(a, L"Touch", &pawn, sizeof(pawn)) ? "1" : "0");
            }
            Log("autopilot: story pickup %s NOT taken (%s still %d, attempt %d): %s", ObjectName(a).c_str(), ObjectName(it->cls).c_str(), n,
                it->tries + 1, how.c_str());
            PickupCheck again = *it;
            again.at = g_now;
            ++again.tries;
            it = g_pickupChecks.erase(it);
            if (IsFloorPickup(a)) g_pickupChecks.push_back(again);  // the touch is checked again in 4 s
            continue;
        } else {
            Log("autopilot: story pickup %s: %s count stays %d (holder %s)", a ? ObjectName(a).c_str() : "?", ObjectName(it->cls).c_str(), n,
                a && ActorLive(a) ? "still there, 3 tries done" : "gone: someone else took it?");
            // 2026-12-24 (pass 2, 1-Medical): the host went back to MachineGunAndStandardBulletPickup0 for 17 min (an
            // ammo pickup whose class count never rises once held as the weapon) instead of the metro: 3 failed
            // tries leave it alone for 15 min
            if (a) {
                Blacklist("storyloot:" + ObjectName(a), 900.f, "story pickup: 3 tries, count unchanged");
                Blacklist("explore:" + ObjectName(a), 900.f, "story pickup: 3 tries, count unchanged");
            }
        }
        it = g_pickupChecks.erase(it);
    }
    for (auto& qp : g_questParts) {
        if (g_partInstalled.count(qp.cls) || have(qp.cls) < qp.need) continue;
        void* u = nullptr;
        for (void* su : g_storyUsable)
            if (ActorLive(su) && GetBoolProp(su, "bHidden") != 1 && EqI(FullNameProp(su, "Label"), qp.usableLabel)) u = su;
        if (!u) u = FindActorByName(p, qp.usableLabel + "0");
        if (!u || Blacklisted("partuse:" + ObjectName(u) + ObjectName(qp.cls))) continue;
        const std::string key = "partuse:" + ObjectName(u) + ObjectName(qp.cls);
        // Shift 11 (user: "we need to call an elevator and redirect the lava flow" before the bomb can be placed):
        // a quest arrow far from the install spot (over 3000 uu) means another step comes first: follow the arrow.
        {
            const QuestInfo q = ReadQuest(p);
            void* arrow = q.arrow.empty() ? nullptr : FindActorByName(p, q.arrow);
            if (arrow && Dist(ActorLoc(arrow), ActorLoc(u)) > 3000.f) {
                static std::string said;
                if (said != key + q.id) {
                    said = key + q.id;
                    Log("autopilot: install %s at %s waits: quest '%s' arrow %s is %.0f uu from it (another step first)", ObjectName(qp.cls).c_str(),
                        ObjectName(u).c_str(), q.id.c_str(), q.arrow.c_str(), Dist(ActorLoc(arrow), ActorLoc(u)));
                }
                continue;
            }
        }
        if (g_target.key != key) {
            // A save from after an install (relaunch) does not know it: 3 uses that took nothing = installed before.
            if (g_partUses[key] >= 3) {
                g_partInstalled.insert(qp.cls);
                Log("autopilot: part %s: 3 uses of %s took nothing: taken as installed already", ObjectName(qp.cls).c_str(), ObjectName(u).c_str());
                continue;
            }
            g_used.erase(u);
            g_useFailAt.erase(u);
            Log("autopilot: target choice: install %s x%d (have %d) at %s (%s), %.0f uu", ObjectName(qp.cls).c_str(), qp.need, have(qp.cls),
                ObjectName(u).c_str(), qp.script.c_str(), Dist(ActorLoc(u), p.location));
        }
        t.kind = TKind::Explore;
        t.actor = MakeRef(u);
        t.loc = ActorLoc(u);
        t.usable = true;
        t.name = ObjectName(u) + " (" + ClassName(u) + ", install " + ObjectName(qp.cls) + ")";
        t.key = key;
        return true;
    }
    // The holder near the quest arrow first (5-Hephaestus: Anya's body is 400 uu from GoToHeatLoss's arrow;
    // the Nitroglycerin in Wahl's office is for a later quest and the autopilot went for it first), then
    // the nearest; the one already pursued stays (16:52 it swapped between the two as the pawn moved).
    void* arrow = nullptr;
    {
        const QuestInfo q = ReadQuest(p);
        if (!q.arrow.empty() && !EqI(q.arrow, "None") && (q.arrowLevel.empty() || EqI(q.arrowLevel, "None") || EqI(q.arrowLevel, g_map)))
            arrow = FindActorByName(p, q.arrow);
    }
    void* best = nullptr;
    const StoryHolder* bh = nullptr;
    float bd = 1e9f;
    int astarLeft = 2;  // shift 16 (perf): at most 2 path lengths per call; the rest keep the older length
    for (auto& h : g_storyHolders) {
        void* a = h.a.Valid() ? h.a.a : nullptr;
        if (!a || GetBoolProp(a, "bDeleteMe") == 1 || !PlacedTarget(a) || Blacklisted("storyloot:" + ObjectName(a))) continue;
        if (g_containerSearched.count(a) || g_containerTries[a] >= 3 || (IsA(a, "Pickup") ? g_used.count(a) > 0 : LootSearched(a))) continue;
        bool partDone = false;
        for (auto& qp : g_questParts)
            if (qp.cls == h.cls) {
                partDone = g_partInstalled.count(qp.cls) || have(qp.cls) >= qp.need;
                // Shift 11: a part whose workbench is over 3000 uu from the quest arrow belongs to another step
                // (20:29 PlaceBomb: the host went for IonicPickup2, gel for the assembled bomb).
                if (!partDone && arrow) {
                    void* u = FindActorByName(p, qp.usableLabel + "0");
                    for (void* su : g_storyUsable)
                        if (EqI(FullNameProp(su, "Label"), qp.usableLabel)) u = su;
                    if (!u || !ActorLive(u) || Dist(ActorLoc(u), ActorLoc(arrow)) > 3000.f) partDone = true;  // gone: assembled
                }
            }
        if (partDone) continue;
        // Ordered by nav path length, not straight line (19:47: IonicPickup3 2,361 uu straight was 2,400 uu up).
        float d = Dist(ActorLoc(a), p.location);
        {
            static std::map<void*, std::pair<float, float>> lenCache;  // holder -> (at, length; -1 = no path)
            auto& lc = lenCache[a];
            if ((g_now - lc.first > 30.f || lc.first == 0.f) && astarLeft-- > 0) {
                Target tt;
                tt.loc = ActorLoc(a);
                tt.actor = MakeRef(a);
                std::vector<int> idx;
                float len = -1.f;
                if (AStar(p, tt, idx) && !idx.empty()) {
                    FVector prev = p.location;
                    len = 0.f;
                    for (int i : idx) {
                        len += Dist(prev, g_nodes[i].p);
                        prev = g_nodes[i].p;
                    }
                    len += Dist(prev, tt.loc);
                }
                lc = {g_now, len};
            }
            if (lc.first == 0.f) continue;  // not measured yet (budget): a later call
            if (lc.second < 0.f && d > 600.f) continue;  // no nav path: not a choice now
            if (lc.second >= 0.f) d = lc.second;
        }
        bool nearArrow = arrow && Dist(ActorLoc(a), ActorLoc(arrow)) < 3000.f;
        // Shift 10 (user: "not picking up the gel either"): a part for a usable near the quest arrow (the EMP
        // casing) belongs to this quest wherever it lies (IonicPickup0-5 are 3000-12000 uu away); without this
        // only the Nitroglycerin counted and the far gels were never chosen (the arrow target came first).
        for (auto& qp : g_questParts)
            if (!nearArrow && arrow && qp.cls == h.cls) {
                void* u = nullptr;
                for (void* su : g_storyUsable)
                    if (EqI(FullNameProp(su, "Label"), qp.usableLabel)) u = su;
                if (u && Dist(ActorLoc(u), ActorLoc(arrow)) < 3000.f) nearArrow = true;
            }
        if (nearArrowOnly && !nearArrow) continue;
        if (nearArrow) d -= 100000.f;
        if (g_target.key == "storyloot:" + ObjectName(a)) d -= 50000.f;
        if (d < bd) {
            bd = d;
            best = a;
            bh = &h;
        }
    }
    if (!best) return false;
    // A locked door with a door keypad whose code the level knows, near the holder (5-Hephaestus: the
    // Nitroglycerin is in Wahl's office, EngineeringDoors2 'WahlsOfficeDoor', keypad 'wahlsofficekeypad',
    // code 0126 from Script12). The honest way in is the code; A* kept trying Kyburz's crawl space.
    for (void* k : FindObjectsOfClass("DoorKeypadControl", "", 64)) {
        if (ActorLevel(k) != ActorLevel(p.pawn) || g_used.count(k) || !g_doorCodeByLabel.count(Lower(FullNameProp(k, "Label")))) continue;
        const std::string key = "keypad:" + ObjectName(k);
        if (Blacklisted(key)) continue;
        void* door = nullptr;
        float dd = 700.f;
        for (void* d : FindObjectsOfClass("ShockDoor", "", 512))
            if (ActorLevel(d) == ActorLevel(p.pawn) && GetBoolProp(d, "bLocked") == 1 && Dist(ActorLoc(d), ActorLoc(k)) < dd) {
                dd = Dist(ActorLoc(d), ActorLoc(k));
                door = d;
            }
        if (!door || Dist(ActorLoc(door), ActorLoc(best)) > 2500.f) continue;
        if (g_target.key != key)
            Log("autopilot: target choice: door keypad %s ('%s', code known) for locked %s ('%s') %.0f uu from %s (%s), before the holder",
                ObjectName(k).c_str(), FullNameProp(k, "Label").c_str(), ObjectName(door).c_str(), FullNameProp(door, "Label").c_str(),
                Dist(ActorLoc(door), ActorLoc(best)), ObjectName(best).c_str(), bh->item.c_str());
        t.kind = TKind::Explore;
        t.actor = MakeRef(k);
        t.loc = ActorLoc(k);
        t.usable = true;
        t.name = ObjectName(k) + " (DoorKeypadControl, opens " + ObjectName(door) + " for " + bh->item + ")";
        t.key = key;
        return true;
    }
    const bool alive = IsA(best, "Pawn") && FloatProp(best, "Health", 0.f) > 0.f;
    if (alive) AutoCombatWant(best, 30.f);  // fight it on purpose (Big Daddy included), then loot the body
    t.kind = TKind::Explore;
    t.actor = MakeRef(best);
    t.loc = ActorLoc(best);
    t.name = ObjectName(best) + " (" + ClassName(best) + ", holds story item " + bh->item + " for " + bh->script +
             (alive ? "; alive: fight, then loot)" : ")");
    // Not "loot:": that is optional loot, dropped after one unstuck cycle. On arrival: LootNow, or the
    // use key for a floor pickup.
    t.key = "storyloot:" + ObjectName(best);
    if (g_target.key != t.key) {
        std::string blocked;
        for (auto& h : g_storyHolders)
            if (h.a.Valid() && Blacklisted("storyloot:" + ObjectName(h.a.a))) blocked += (blocked.empty() ? "" : ", ") + ObjectName(h.a.a);
        Log("autopilot: target choice: %s for %s (have %d), %.0f uu%s%s", ObjectName(best).c_str(), bh->item.c_str(), have(bh->cls),
            Dist(ActorLoc(best), p.location), bd < -90000.f ? ", near the quest arrow" : ", nearest",
            blocked.empty() ? "" : ("; set aside (blocked): " + blocked).c_str());
    }
    return true;
}

// Little Sisters (host, objective role): a crying sister (her Big Daddy dead, Gatherer.CanSaveOrPacify
// true) within 2500 uu is a short detour. The autopilot walks up, faces her and presses the key a
// player would (SaveGathererExec / HarvestGathererExec, by AutopilotSisters). sisters.cpp then makes
// it the group's choice and gives the same ADAM to every player.
extern float g_holdStillUntil;
std::map<void*, int> g_sisterVisits;
std::map<void*, float> g_sisterFirstReach;  // first arrival by her (10 s to make the choice)
std::set<void*> g_sisterGiveUp;             // no choice within 10 s: not again on this map
int g_sisterChoices = 0;
float g_sisterScanAt = -1e9f;
std::vector<ActorRef> g_sisterList;
bool SisterChoosable(void* g) {
    const int ps = FunctionParmsSize(g, L"CanSaveOrPacify");
    if (ps < 4 || ps > 16 || FloatProp(g, "Health", 1.f) <= 0.f) return false;
    int off = FunctionParamOffset(g, L"CanSaveOrPacify", "ReturnValue");
    if (off < 0) off = ps - 4;
    uint8_t parms[16] = {};
    return CallFunction(g, L"CanSaveOrPacify", parms, static_cast<size_t>(ps)) && (parms[off] & 1) != 0;
}
bool PickSister(const LocalPlayer& p, Target& t) {
    PERF_SCOPE("ap.PickSister");
    // 2026-12-26: a guest leads too (guest-led runs): any objective copy goes to a choosable sister; sisters.cpp lets
    // the first player decide and gives the ADAM to the chooser only.
    if (g_role != Role::Objective) return false;
    static std::string forMap;
    if (forMap != g_map) {
        forMap = g_map;
        g_sisterVisits.clear();
        g_sisterFirstReach.clear();
        g_sisterGiveUp.clear();
        g_sisterList.clear();
        g_sisterScanAt = -1e9f;
    }
    if (g_now - g_sisterScanAt > 5.f) {
        g_sisterScanAt = g_now;
        g_sisterList.clear();
        void* level = ActorLevel(p.pawn);
        for (void* g : FindObjectsOfClass("Gatherer", "", 32))
            if (ActorLevel(g) == level && IsA(g, "Pawn")) g_sisterList.push_back(MakeRef(g));
    }
    for (auto& r : g_sisterList) {
        if (r.Valid() && Dist(ActorLoc(r.a), p.location) < 1500.f) {  // 2026-12-26: why a near sister is not taken
            static std::map<void*, float> told;
            if (g_now - told[r.a] > 20.f) {
                told[r.a] = g_now;
                Log("autopilot: sister %s at %.0f uu: given up %d, blacklisted %d, decided %d, choosable %d, health %.0f", ObjectName(r.a).c_str(),
                    Dist(ActorLoc(r.a), p.location), (int)g_sisterGiveUp.count(r.a), Blacklisted("sister:" + ObjectName(r.a)),
                    SisterDecided(r.a), SisterChoosable(r.a), FloatProp(r.a, "Health", -1.f));
            }
        }
        if (!r.Valid() || g_sisterGiveUp.count(r.a) || Dist(ActorLoc(r.a), p.location) > 1000.f ||
            Blacklisted("sister:" + ObjectName(r.a)) || SisterDecided(r.a) || !SisterChoosable(r.a))
            continue;
        t.kind = TKind::Explore;
        t.actor = r;
        t.loc = ActorLoc(r.a);
        t.name = ObjectName(r.a) + " (" + ClassName(r.a) + ", Little Sister waiting for a choice)";
        t.key = "sister:" + ObjectName(r.a);
        return true;
    }
    return false;
}

// ---- photo quests ---------------------------------------------------------------------------------
// "Photograph the dead pianist." (TakeFirstPhoto) and the rest of Cohen's chain, research quests: the
// level script waits for MessageObjectPhotographed {ObjectLabel / ObjectClass}. The autopilot finds
// those filters, walks to the subject until it is in view, equips the ResearchCamera, aims at it and
// fires (the real camera shot). Only after 3 real shots that did not count: ShockPlayer.
// OnObjectPhotographed (what the camera calls) as a logged cheat.
bool QuestIsPhoto(const QuestInfo& q) {
    // 2026-12-23: "DeliverPhotos" ("Return to Fontaine Fisheries.") is a walk, not a photo quest: the host kept photographing.
    if (HasI(q.id, "Deliver") || HasI(q.id, "Return")) return false;
    return !q.id.empty() && (HasI(q.title, "Photograph") || HasI(q.id, "Photo") || HasI(q.objective, "Photograph"));
}
struct PhotoState {
    bool active = false;
    ActorRef subject;
    int step = 0;  // 0 equip camera, 1 aim, 2 shot taken: wait for the script
    float at = 0.f, since = 0.f;
    int tries = 0;
    std::string quest, objective, prevWeapon;
    int countBefore = 0;
};
PhotoState g_photo;
std::map<void*, int> g_photoTries;  // real shots per subject
float g_photoScanAt = -1e9f;
std::vector<std::pair<std::string, std::string>> g_photoFilters;  // (ObjectLabel, ObjectClass)
std::string g_photoMap;
std::vector<std::pair<ActorRef, std::string>> g_photoObjs;  // subjects matching a filter, and why
void ScanPhotoFilters(void* level) {
    if (g_photoMap == g_map && g_now - g_photoScanAt < 30.f) return;
    g_photoMap = g_map;
    g_photoScanAt = g_now;
    g_photoFilters.clear();
    g_photoObjs.clear();
    for (void* m : FindObjectsOfClass("MessageObjectPhotographed", "", 400)) {
        const std::string path = ObjectPath(m);
        if (path.rfind(g_map + ".", 0) != 0) continue;  // filters of this level's scripts only
        std::string lab = FullNameProp(m, "ObjectLabel"), cls = GetNameProp(m, "ObjectClass");  // label with its number (Friend#3 = Friend2)
        if (EqI(lab, "None")) lab.clear();
        if (EqI(cls, "None")) cls.clear();
        if (lab.empty() && cls.empty()) continue;
        bool dup = false;
        for (auto& f : g_photoFilters) dup |= f.first == lab && f.second == cls;
        if (!dup) g_photoFilters.push_back({lab, cls});
    }
    // Subjects: actors of this level whose Label is one of the filter labels, or of a filter class.
    std::vector<void*> actors;
    bool wantLabels = false;
    for (auto& f : g_photoFilters) wantLabels |= !f.first.empty();
    if (wantLabels) actors = FindObjectsOfClass("Actor", "", 100000);
    for (auto& f : g_photoFilters) {
        if (!f.first.empty()) {
            for (void* o : actors)
                if (ActorLevel(o) == level)
                    for (auto& l : SplitLabels(FullNameProp(o, "Label")))
                        if (EqI(l, f.first)) g_photoObjs.push_back({MakeRef(o), "label " + f.first});
        } else {
            for (void* o : FindObjectsOfClass(f.second.c_str(), "", 400))
                if (ActorLevel(o) == level) g_photoObjs.push_back({MakeRef(o), "class " + f.second});
        }
    }
    std::string fl;
    for (auto& f : g_photoFilters) fl += (fl.empty() ? "" : ", ") + (f.first.empty() ? "class " + f.second : "label " + f.first);
    Log("autopilot: photo filters on %s: %u [%s] (%u subjects)", g_map.c_str(), static_cast<unsigned>(g_photoFilters.size()), fl.c_str(),
        static_cast<unsigned>(g_photoObjs.size()));
}
int PhotoCount(void* a) {
    int n = -1;
    const int size = FunctionParmsSize(a, L"PhotographedCount");
    if (size == 4 && CallFunction(a, L"PhotographedCount", &n, sizeof(n))) return n;
    return IntProp(a, "PhotoTakenCount", -1);
}
// The subject for the open photo quest: an actor matching a photo filter, nearest the quest arrow (or
// the player), not already shot at 4 times.
void* PickPhotoSubject(const LocalPlayer& p, const QuestInfo& q, std::string& why) {
    ScanPhotoFilters(ActorLevel(p.pawn));
    void* arrow = (!q.arrow.empty() && !EqI(q.arrow, "None")) ? FindActorByName(p, q.arrow) : nullptr;
    const FVector c = arrow ? ActorLoc(arrow) : p.location;
    void* best = nullptr;
    float bestD = 1e30f;
    // 2026-12-23 (2-Fisheries "Photograph 3 spider splicers."): the filters of every enabled photo handler (the Grenadier
    // and MeleeThug ones too) made a grenadier 5,000 uu away the subject. A quest that names its kind takes only that kind.
    const char* kind = HasI(q.title, "spider") ? "Crawler" : HasI(q.title, "Houdini") ? "Houdini" : HasI(q.title, "nitro") ? "Grenadier" : "";
    for (auto& [r, w] : g_photoObjs) {
        void* o = r.a;
        if (!r.Valid() || o == p.pawn || PuppetOwnerOf(o) >= 0 || g_photoTries[o] >= 4 || Blacklisted("photo:" + ObjectName(o))) continue;
        if (*kind && !HasI(ClassName(o), kind)) continue;
        const float d = Dist(ActorLoc(o), c);
        if (d < bestD) {
            bestD = d;
            best = o;
            why = w;
        }
    }
    return best;
}
// Combat loot (the user: loot ammo from bodies so they do not always run dry): fresh corpses and
// pickups on the floor within 600 uu (800 when the guns are low), same zone, small climb. Each copy
// loots for itself; a body the other player emptied first is simply searched out (the game keeps
// one container per body: first come, first served).
// A navigation target must be a real placed actor: never LevelInfo/GameInfo/ReplicationInfo or other
// Info bookkeeping actors, never something at exactly the world origin (16:17:40 5-Hephaestus rule
// incident: LevelInfo0, the level script owner at (0,0,0), was picked as the actor that opens
// ToCoreDoors and the host was teleported there). ZoneInfo (quest arrows by zone) stays allowed.
bool PlacedTarget(void* a) {
    if (!a) return false;
    if (IsA(a, "Info") && !IsA(a, "ZoneInfo")) return false;
    const FVector l = ActorLoc(a);
    if (fabsf(l.X) < 1.f && fabsf(l.Y) < 1.f && fabsf(l.Z) < 1.f) return false;
    return true;
}
// Drinks are not loot (4-Recreation 15:44: Vodka/Whisky pickups ran BloodAlcoholLevel and the
// autopilot stood still for the DecrementBAL script; drinking also blurs and sways the view).
bool IsAlcohol(void* a) {
    const std::string c = ClassName(a);
    // Shift 9: ScotchPickup was missing (17:53 the host took ScotchPickup3 as "loot: ammo low").
    return HasI(c, "Vodka") || HasI(c, "Whisk") || HasI(c, "Beer") || HasI(c, "Wine") || HasI(c, "Champagne") ||
           HasI(c, "Alcohol") || HasI(c, "Liquor") || HasI(c, "Booze") || HasI(c, "Scotch") || HasI(c, "Bourbon") ||
           HasI(c, "Brandy") || HasI(c, "Cognac");
}
// Floor pickups worth a combat-loot detour: ammo (and gun+ammo), money, hypos, ADAM, auto-hack tools. Not food,
// drinks or cigarettes (shift 9: the host dawdled after a load over Twinkies and Scotch "for ammo").
bool IsUsefulLootPickup(void* a) {
    if (IsAlcohol(a)) return false;
    const std::string c = ClassName(a);
    for (const char* k : {"Bullet", "Buck", "Bolt", "Grenade", "Chemical", "Napalm", "Film", "Ionic", "Rocket", "Ammo",
                          "Hypo", "Money", "Credit", "Dollar", "Adam", "AutoHack"})
        if (HasI(c, k)) return true;
    return false;
}
std::vector<ActorRef> g_combatLoot;
ActorRef g_followLoot;  // follower: walking to this loot while the host is near
std::map<void*, int> g_combatLootPicks;
float g_combatLootAt = -1e9f;
void* PickCombatLoot(const LocalPlayer& p, float radius) {
    if (!AutoCombatEnabled() || !p.pawn) return nullptr;
    if (g_now - g_combatLootAt > 1.f) {
        g_combatLootAt = g_now;
        g_combatLoot.clear();
        void* level = ActorLevel(p.pawn);
        for (void* a : FindObjectsOfClass("Pawn", "", 4096))
            if (ActorLevel(a) == level && a != p.pawn && !IsA(a, "ShockPlayer") && PuppetOwnerOf(a) < 0 &&
                FloatProp(a, "Health", 1.f) <= 0.f && GetObjectProp(a, "LootContainer") && !LootSearched(a) &&
                Dist(ActorLoc(a), p.location) < 1200.f)
                g_combatLoot.push_back(MakeRef(a));
        for (void* a : FindObjectsOfClass("DeadBodyContainer", "", 1024))
            if (ActorLevel(a) == level && GetBoolProp(a, "bHidden") != 1 && GetObjectProp(a, "Container") && !LootSearched(a) &&
                Dist(ActorLoc(a), p.location) < 1200.f)
                g_combatLoot.push_back(MakeRef(a));
        for (void* a : FindObjectsOfClass("Pickup", "", 4096))
            if (ActorLevel(a) == level && IsA(a, "Pickup") && GetBoolProp(a, "bHidden") != 1 && GetBoolProp(a, "bDeleteMe") != 1 &&
                IsUsefulLootPickup(a) && Dist(ActorLoc(a), p.location) < 1200.f)
                g_combatLoot.push_back(MakeRef(a));
    }
    void* best = nullptr;
    float bd = radius;
    for (auto& r : g_combatLoot) {
        if (!r.Valid() || g_combatLootPicks[r.a] >= 2 || g_containerSearched.count(r.a) || GetBoolProp(r.a, "bDeleteMe") == 1 ||
            Blacklisted("loot:" + ObjectName(r.a)))
            continue;
        if (IsA(r.a, "Pawn") && LootSearched(r.a)) continue;
        const FVector l = ActorLoc(r.a);
        if (fabsf(l.Z - p.location.Z) > 150.f || ZoneOf(r.a) != ZoneOf(p.pawn)) continue;
        const float d = Dist(l, p.location);
        if (d < bd) {
            bd = d;
            best = r.a;
        }
    }
    return best;
}
bool PickCombatLootTarget(const LocalPlayer& p, Target& t) {
    PERF_SCOPE("ap.PickCombatLootTarget");
    // Cap (shift 9): at most 3 new combat-loot detours per 60 s, so a fresh load does not turn into a tour of
    // every pickup in the room before the route starts.
    static std::deque<float> started;
    while (!started.empty() && g_now - started.front() > 60.f) started.pop_front();
    const bool low = AutoCombatAmmoLow(p);
    void* a = PickCombatLoot(p, AutoCombatNoGunAmmo(p) ? 1200.f : low ? 800.f : 600.f);
    if (!a) return false;
    const bool isNew = g_target.key != "loot:" + ObjectName(a);
    if (isNew && started.size() >= 3 && !AutoCombatNoGunAmmo(p)) return false;  // starved: no cap
    if (isNew) started.push_back(g_now);
    t.kind = TKind::Explore;
    t.actor = MakeRef(a);
    t.loc = ActorLoc(a);
    t.name = ObjectName(a) + " (" + ClassName(a) + (low ? ", loot: ammo low)" : ", loot on the way)");
    t.key = "loot:" + ObjectName(a);
    if (g_target.key != t.key) {
        ++g_combatLootPicks[a];
        Log("autopilot: combat loot: %s, %.0f uu%s", t.name.c_str(), Dist(t.loc, p.location), low ? " (ammo low)" : "");
    }
    return true;
}

// 2026-12-25 (user: escort without cheats): turrets and security cameras by the escort route killed the sister (a
// minigun turret 2.7 min in) or called bots onto her. A real player hacks them before she walks past. During an escort
// the host walks to an unhacked turret / camera within 1800 uu of her (one it can stand by: a nav node within 300 uu,
// on its floor) and hacks it there. The hacking minigame is not played: the machine's own success function runs, as
// for a won minigame (synced as world event "hacked"; logged). One it cannot reach in 45 s is left to the guns.
// Ammo low (half the guns dry): loot within 800 uu, else a vending machine within 1500 uu, before the restock cheat.
// Coordinator 2026-12-25: the real hacking path first. The controller's hack focus is set to the machine and the game's
// own `Hack` exec runs (what the hack key does: OnHackAttempted -> OnStartHacking -> the Hacking screen). On the screen,
// the screen's own buttons: `AutoHack` (an Auto-Hack Tool) or `AttemptCreditsOverride` (buy out with money); the game
// then finishes the hack itself (HackResult -> OnFinishedHacking -> OnHackSucceeded, synced as "hacked"). The pipe
// puzzle is not played. Only if none of that works in ~8 s: the screen is closed and the success function is called
// (logged CHEAT fallback).
struct RealHack {
    void* obj = nullptr;
    ULONGLONG start = 0, stepAt = 0;
    int step = 0;  // 0 Hack sent, 1 AutoHack sent, 2 CreditsOverride sent
    float d = 0.f;
    bool letFail = false;  // `!autopilot hackfail`: the pipe puzzle is left alone until the flow fails it (the game's alarm)
    bool alarmEnd = false;  // `!autopilot hackfail <actor> alarm`: the puzzle ends on an alarm tile (CHEAT stand-in, logged)
} g_rh;
bool HackTurretNow(const LocalPlayer& p, void* obj, float d);
bool RealHackBusy() { return g_rh.obj != nullptr; }
// Turret.CanBeHackedNow for this player: 1 yes, 0 no, -1 not a turret / unknown.
int CanHackNow(const LocalPlayer& p, void* obj) {
    if (!IsA(obj, "Turret")) return -1;
    uint8_t parms[16] = {};
    memcpy(parms, &p.pawn, sizeof(void*));
    const int sz = FunctionParmsSize(obj, L"CanBeHackedNow");
    const int ro = FunctionParamOffset(obj, L"CanBeHackedNow", "ReturnValue");
    if (sz > 0 && sz <= 16 && ro >= 0 && CallFunction(obj, L"CanBeHackedNow", parms, static_cast<size_t>(sz))) return parms[ro] != 0;
    return -1;
}
bool MachineStunned(void* obj) {
    for (const wchar_t* fn : {L"IsShocked", L"IsFrozen"}) {
        uint8_t parms[8] = {};
        const int sz = FunctionParmsSize(obj, fn);
        if (sz > 0 && sz <= 8 && CallFunction(obj, fn, parms, static_cast<size_t>(sz)) && parms[0]) return true;
    }
    return false;
}
bool StartRealHack(const LocalPlayer& p, void* obj, float d) {
    if (g_rh.obj) return true;
    // Turret.CanBeHackedNow: not while it attacks this player, unless it is shocked or frozen (the game's rule; a
    // player shocks it with Electro Bolt first). Logged so the fallback's reason is known.
    {
        uint8_t parms[16] = {};
        memcpy(parms, &p.pawn, sizeof(void*));
        const int sz = FunctionParmsSize(obj, L"CanBeHackedNow");
        const int ro = FunctionParamOffset(obj, L"CanBeHackedNow", "ReturnValue");
        if (sz > 0 && sz <= 16 && ro >= 0 && CallFunction(obj, L"CanBeHackedNow", parms, static_cast<size_t>(sz)))
            Log("autopilot: escort: %s CanBeHackedNow -> %d (shocked/frozen or not attacking this player is needed)", ObjectName(obj).c_str(),
                parms[ro] != 0);
    }
    const bool focus = SetObjectProp(p.controller, "CurrentHackFocus", obj);
    const bool ok = ExecConsole(L"Hack");
    g_rh = RealHack{obj, GetTickCount64(), GetTickCount64(), 0, d};
    Log("autopilot: escort: hacking %s (%s) at %.0f uu the game's way: hack focus %d, 'Hack' exec %d", ObjectName(obj).c_str(),
        ClassName(obj).c_str(), d, focus, ok);
    return true;
}
void EscortHackTick(const LocalPlayer& p) {
    if (!g_rh.obj) return;
    void* obj = g_rh.obj;
    const ULONGLONG now = GetTickCount64();
    const bool hacked = ActorLive(obj) && (GetBoolProp(obj, "bIsHacked") == 1 || WorldHackedSeen(obj));
    const bool screen = NamedMoviePlaying(L"Hacking");
    if (hacked) {
        if (screen) ExecConsole(L"CloseHacking");
        Log("autopilot: escort: hacked %s (%s) the game's way after %.1f s (%s)", ObjectName(obj).c_str(), ClassName(obj).c_str(),
            (now - g_rh.start) / 1000.0, g_rh.step == 0 ? "no screen: auto-hack tonic or instant" : g_rh.step == 1 ? "Auto-Hack Tool" : "credits buyout");
        g_rh = RealHack{};
        return;
    }
    if (!ActorLive(obj)) {
        if (screen) ExecConsole(L"CloseHacking");
        Log("autopilot: escort: %s is gone during the hack", ObjectName(obj).c_str());
        g_rh = RealHack{};
        return;
    }
    if (g_rh.letFail) {
        // Test aid: nobody plays the puzzle; the game fails it when the flow runs out (OnHackFailed: shock, alarm).
        if (screen) {
            // The screen opens on its briefing page: AcceptOrSelect (the left mouse there) presses START HACK, the flow starts.
            if (g_rh.alarmEnd && g_rh.step == 1 && now - g_rh.start > 6000) {
                // The pipe layout is random and nobody plays it: the screen's own ending for "the flow reached an alarm
                // tile" is ShockPlayer.OnFinishedHacking(machine, "Alarm") (shock, alarm, bots). CHEAT stand-in, logged.
                g_rh.step = 2;
                const int size = FunctionParmsSize(p.pawn, L"OnFinishedHacking");
                const int oo = FunctionParamOffset(p.pawn, L"OnFinishedHacking", "HackedObject"),
                          ro = FunctionParamOffset(p.pawn, L"OnFinishedHacking", "HackResult");
                bool ok = false;
                if (size > 0 && size <= 64 && oo >= 0 && ro >= 0) {
                    uint8_t parms[64] = {};
                    memcpy(parms + oo, &obj, 4);
                    static const wchar_t kAlarm[] = L"Alarm";
                    struct FStr { const wchar_t* d; int32_t num, max; } fs{kAlarm, 6, 6};
                    memcpy(parms + ro, &fs, sizeof(fs));
                    ok = CallFunction(p.pawn, L"OnFinishedHacking", parms, static_cast<size_t>(size));
                }
                Log("autopilot: CHEAT hackfail: %s ends on an alarm tile (OnFinishedHacking 'Alarm', test stand-in) -> %d", ObjectName(obj).c_str(), ok);
            }
            if (g_rh.step == 0 && now - g_rh.start > 2500) {
                g_rh.step = 1;
                Log("autopilot: hackfail: hacking screen up for %s: START HACK (AcceptOrSelect) -> %d, then no moves",
                    ObjectName(obj).c_str(), ExecConsole(L"AcceptOrSelect"));
            }
            if (now - g_rh.start > 90000) {
                ExecConsole(L"CloseHacking");
                Log("autopilot: hackfail: %s still on the hacking screen after 90 s: closed", ObjectName(obj).c_str());
                g_rh = RealHack{};
            }
            return;
        }
        if (now - g_rh.start < 4000) return;  // the screen comes up a moment after the Hack exec
        Log("autopilot: hackfail: the hacking screen for %s closed after %.1f s, not hacked (the game failed it)", ObjectName(obj).c_str(),
            (now - g_rh.start) / 1000.0);
        g_rh = RealHack{};
        return;
    }
    if (now - g_rh.stepAt < 2500) return;
    g_rh.stepAt = now;
    if (g_rh.step == 0 && screen) {
        g_rh.step = 1;
        Log("autopilot: escort: hacking screen up for %s: Auto-Hack -> %d", ObjectName(obj).c_str(), ExecConsole(L"AutoHack"));
        return;
    }
    if (g_rh.step == 1 && screen) {
        g_rh.step = 2;
        Log("autopilot: escort: still on the hacking screen (no Auto-Hack Tool?): credits buyout -> %d", ExecConsole(L"AttemptCreditsOverride"));
        return;
    }
    // No screen after the Hack exec, or neither button finished it: the fallback.
    if (screen) ExecConsole(L"CloseHacking");
    Log("autopilot: escort: the game's hack of %s did not finish (step %d, screen %d, %.1f s): CHEAT fallback", ObjectName(obj).c_str(),
        g_rh.step, screen, (now - g_rh.start) / 1000.0);
    void* o = obj;
    const float d = g_rh.d;
    g_rh = RealHack{};
    HackTurretNow(p, o, d);
}
bool HackTurretNow(const LocalPlayer& p, void* obj, float d) {
    uint8_t parms[64] = {};
    memcpy(parms, &p.pawn, sizeof(void*));
    parms[4] = 1;
    for (const wchar_t* fn : {L"SetHacked", L"OnHackSucceeded", L"Hack"}) {
        const int sz = FunctionParmsSize(obj, fn);
        if (sz < 0 || sz > 64) continue;
        if (CallFunction(obj, fn, parms, sizeof(parms))) {
            ExecConsole(L"stopmovie warning");
            ExecConsole(L"ForceUnpause");
            Log("autopilot: CHEAT escort: hacked %s (%s) at %.0f uu before the sister passes (fallback: %ls; hacked now %d)",
                ObjectName(obj).c_str(), ClassName(obj).c_str(), d, fn, GetBoolProp(obj, "bIsHacked"));
            return true;
        }
    }
    Log("autopilot: escort: %s (%s): no hack function ran", ObjectName(obj).c_str(), ClassName(obj).c_str());
    return false;
}
// 2026-12-25 (coordinator): plan the hacks along the whole route of each escort part, by path order, not only the
// machines near her. When an EscortPart script starts executing, its ActionPostMovementGoal for the escorted sister
// gives her destination; the nav path from her to it is the route. Every unhacked turret / camera within 1300 uu of a
// route point (and 450 uu up/down) goes into the plan, ordered by the first route point it covers. The plan is worked
// through first, with no distance limit to her or the host (she waits for her escort).
struct EscortPlan {
    std::string part;
    std::vector<void*> machines;
    float at = -1e9f;
} g_ep;
void* ActorByLabel(const std::string& label) {
    if (label.empty() || label == "None") return nullptr;
    for (void* a : FindObjectsOfClass("Actor", "", 60000))
        if (a && GetNameProp(a, "Label") == label && ActorLive(a)) return a;
    return nullptr;
}
void PlanEscortRoute(const LocalPlayer& p, void* sister) {
    static float scanAt = -1e9f;
    static std::set<void*> seenRun;  // scripts seen executing (a new execution re-plans)
    if (g_now - scanAt < 3.f) return;
    scanAt = g_now;
    void* part = nullptr;
    std::set<void*> runningNow;
    for (void* sc : ScanObjectsOfClass("Script", 20000)) {
        if (GetBoolProp(sc, "bIsExecuting") != 1) continue;
        const std::string l = GetNameProp(sc, "Label");
        if (l.rfind("EscortPart", 0) != 0 && l.rfind("EntryEscort", 0) != 0) continue;
        runningNow.insert(sc);
        if (!seenRun.count(sc)) part = sc;
    }
    seenRun = runningNow;
    if (!part) return;
    const std::string label = GetNameProp(part, "Label");
    void* dest = nullptr;
    for (void* act : ObjArray(part, "Actions")) {
        if (ClassName(act) != "ActionPostMovementGoal") continue;
        const std::string tgt = GetNameProp(act, "Target");
        if (tgt.find("Gatherer") == std::string::npos) continue;
        dest = GetObjectProp(act, "Destination");
        if (!dest) dest = ActorByLabel(GetNameProp(act, "DestinationLabel"));
        if (dest) break;
    }
    if (!dest) {
        Log("autopilot: escort plan: part '%s' started: no movement goal for her with a destination found", label.c_str());
        return;
    }
    if (g_nodes.empty() && !g_graphTried) BuildGraph(p);
    LocalPlayer from = p;
    from.location = ActorLoc(sister);
    Target tt;
    tt.loc = ActorLoc(dest);
    tt.actor = MakeRef(dest);
    std::vector<int> idx;
    std::vector<FVector> route{from.location};
    if (AStar(from, tt, idx))
        for (int i : idx) route.push_back(g_nodes[i].p);
    route.push_back(tt.loc);
    std::vector<std::pair<int, void*>> found;
    for (const char* cls : {"Turret", "SecurityCamera"})
        for (void* a : FindObjectsOfClass(cls, "", 256)) {
            if (!a || !ActorLive(a) || ActorLevel(a) != ActorLevel(p.pawn) || GetBoolProp(a, "bIsHacked") == 1 || WorldHackedSeen(a) ||
                AutoCombatIsPlayersFriend(a) || FloatProp(a, "Health", 1.f) <= 0.f)
                continue;
            const FVector al = ActorLoc(a);
            for (size_t i = 0; i < route.size(); ++i)
                if (Dist2D(al, route[i]) < 1300.f && fabsf(al.Z - route[i].Z) < 450.f) {
                    found.push_back({static_cast<int>(i), a});
                    break;
                }
        }
    std::stable_sort(found.begin(), found.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
    g_ep = EscortPlan{label, {}, g_now};
    std::string list;
    for (auto& f : found) {
        g_ep.machines.push_back(f.second);
        list += (list.empty() ? "" : ", ") + ObjectName(f.second) + "@" + std::to_string(f.first);
    }
    Log("autopilot: escort plan: part '%s' started: her route to %s is %zu points (%s); machines to hack in route order: %s",
        label.c_str(), ObjectName(dest).c_str(), route.size(), idx.empty() ? "no nav path: straight" : "nav path",
        list.empty() ? "none" : list.c_str());
}
bool EscortPrepTarget(const LocalPlayer& p, void* sister, Target& t) {
    // 2026-12-26 (7-Gauntlet, guest-led escort): this ran on the host only. With a guest leading, the host followed
    // that guest (no prep) and the guest leader skipped it, so nobody hacked SpawnedDeck7MaximumSecurityTurret0; its
    // RPGs killed the sister. A guest's hack reaches the host like any other (hack sync), so the leader preps here.
    if (!sister || !AutoCombatEnabled()) return false;
    EscortHackTick(p);
    if (RealHackBusy()) {
        t.kind = TKind::None;
        t.key = "hacking:" + ObjectName(g_rh.obj);
        t.name = "hacking " + ObjectName(g_rh.obj);
        return true;
    }
    // Ammo before anything when no gun has a round; when only low, after the hacks below.
    auto ammoTrip = [&]() -> bool {
        if (AutoCombatAmmoLow(p)) {
            if (void* l = PickCombatLoot(p, 800.f)) {
                t.kind = TKind::Explore;
                t.actor = MakeRef(l);
                t.loc = ActorLoc(l);
                t.name = ObjectName(l) + " (" + ClassName(l) + ", escort: ammo low, loot)";
                t.key = "loot:" + ObjectName(l);
                if (!Blacklisted(t.key)) {
                    if (g_target.key != t.key) Log("autopilot: escort: ammo low: loot %s, %.0f uu", ObjectName(l).c_str(), Dist(t.loc, p.location));
                    return true;
                }
            }
            std::string why;
            if (void* m = VendingPick(p, why)) {
                t.kind = TKind::Explore;
                t.actor = MakeRef(m);
                t.loc = ActorLoc(m);
                t.name = ObjectName(m) + " (escort: ammo low, vending: " + why + ")";
                t.key = "loot:vend:" + ObjectName(m);
                if (!Blacklisted(t.key)) {
                    if (g_target.key != t.key) Log("autopilot: escort: ammo low: buying at %s (%s)", ObjectName(m).c_str(), why.c_str());
                    return true;
                }
            }
            // 17:31 (7-Gauntlet): every bullet gun at 0, El Ammo Bandito ~3000 uu off on another floor; the near picker
            // (1500 uu, same floor) found nothing and the host fought with sticky grenades only. With no bullets left:
            // a trip to the nearest machine by nav path, up to 6000 uu (the resupply trip's picker).
            if (AutoCombatNoBulletAmmo(p)) {
                auto pathLen = [&](void* mm) -> float {
                    Target tt;
                    tt.loc = ActorLoc(mm);
                    tt.actor = MakeRef(mm);
                    std::vector<int> idx;
                    if (!AStar(p, tt, idx) || idx.empty()) return -1.f;
                    FVector prev = p.location;
                    float len = 0.f;
                    for (int i : idx) len += Dist(prev, g_nodes[i].p), prev = g_nodes[i].p;
                    return len + Dist(prev, tt.loc);
                };
                std::string why2;
                if (void* m = VendingPickFar(p, why2, pathLen, 6000.f)) {
                    t.kind = TKind::Explore;
                    t.actor = MakeRef(m);
                    t.loc = ActorLoc(m);
                    t.name = ObjectName(m) + " (escort: no bullets, resupply trip: " + why2 + ")";
                    t.key = "vendtrip:" + ObjectName(m);
                    if (!Blacklisted(t.key)) {
                        if (g_target.key != t.key) Log("autopilot: escort: no bullets left: resupply trip to %s (%s)", ObjectName(m).c_str(), why2.c_str());
                        AutoCombatResupplyTrip();
                        return true;
                    }
                }
            }
        }
        return false;
    };
    if (AutoCombatNoBulletAmmo(p) && ammoTrip()) return true;
    static float scanAt = -1e9f;
    static std::vector<void*> machines;
    if (g_now - scanAt > 3.f) {
        scanAt = g_now;
        machines.clear();
        for (const char* cls : {"Turret", "SecurityCamera"})
            for (void* a : FindObjectsOfClass(cls, "", 256))
                if (a && ActorLive(a) && ActorLevel(a) == ActorLevel(p.pawn) && GetBoolProp(a, "bIsHacked") != 1 && !WorldHackedSeen(a) &&
                    !AutoCombatIsPlayersFriend(a) && FloatProp(a, "Health", 1.f) > 0.f)
                    machines.push_back(a);
    }
    // 17:18-17:20: OutsideAtriumTurret 1730 uu from her: the walk there passed 2000 uu from her / 2200 from the player and
    // the choice flipped back and forth for 2 min until it woke and killed her. A hack under way is kept (until done,
    // set aside or timed out) whatever those distances.
    static void* committed = nullptr;
    if (committed && (g_target.key != "escorthack:" + ObjectName(committed) || !ActorLive(committed) || GetBoolProp(committed, "bIsHacked") == 1))
        committed = nullptr;
    PlanEscortRoute(p, sister);
    // The route plan first (in order, any distance); a machine of the plan counts as planned while unhacked.
    void* planned = nullptr;
    for (void* a : g_ep.machines) {
        if (!ActorLive(a) || GetBoolProp(a, "bIsHacked") == 1 || WorldHackedSeen(a) || FloatProp(a, "Health", 1.f) <= 0.f) continue;
        if (Blacklisted("escorthack:" + ObjectName(a))) continue;
        planned = a;
        break;
    }
    if (!committed && planned) {
        if (std::find(machines.begin(), machines.end(), planned) == machines.end()) machines.push_back(planned);
        committed = planned;
        static void* saidPlan = nullptr;
        if (saidPlan != planned) {
            saidPlan = planned;
            Log("autopilot: escort plan: next by route order: %s (%s), %.0f uu from me, %.0f uu from her", ObjectName(planned).c_str(),
                ClassName(planned).c_str(), Dist(ActorLoc(planned), p.location), Dist(ActorLoc(planned), ActorLoc(sister)));
        }
    }
    if (!committed && Dist(p.location, ActorLoc(sister)) > 2200.f) return ammoTrip();  // with her first
    if (g_nodes.empty() && !g_graphTried) BuildGraph(p);
    static std::map<void*, float> since;
    void* best = nullptr;
    float bestD = 1e30f;
    FVector stand{};
    for (void* a : machines) {
        if (!ActorLive(a) || GetBoolProp(a, "bIsHacked") == 1 || WorldHackedSeen(a)) continue;
        const FVector al = ActorLoc(a);
        if (committed && a != committed) continue;
        if (!committed && Dist(al, ActorLoc(sister)) > 2500.f) continue;
        const std::string key = "escorthack:" + ObjectName(a);
        if (Blacklisted(key)) continue;
        const float d = Dist(al, p.location);
        if (!committed && d > 2000.f) continue;  // 17:10:16: a 4100 uu trip would leave her alone
        // A turret attacking this player cannot be hacked unless it is shocked or frozen (Turret.CanBeHackedNow):
        // Electro Bolt first, from where we stand (within 900 uu, clear line), then the hack while it is stunned.
        const bool hackRange = d < 230.f || (Dist2D(al, p.location) < 200.f && fabsf(al.Z - p.location.Z) < 330.f);
        static void* shockReq = nullptr;
        static float shockReqAt = -1e9f;
        if (AutoCombatShockBusy() || ((hackRange || d < 900.f) && CanHackNow(p, a) == 0)) {
            if (!AutoCombatShockBusy()) {
                shockReq = a;
                shockReqAt = g_now;
                bool shocked = false, frozen = false;
                if (!AutoCombatShock(p, a, "it attacks me: Turret.CanBeHackedNow needs it shocked or frozen")) {
                    // No stun plasmid / EVE: the hack is refused for now; the guns (or a later try) deal with it.
                    if (hackRange) {
                        since.erase(a);
                        StartRealHack(p, a, d);
                        t.kind = TKind::None;
                        t.key = "hacking:" + ObjectName(a);
                        t.name = "hacking " + ObjectName(a);
                        return true;
                    }
                    (void)shocked, (void)frozen;
                    continue;
                }
            }
            committed = a;
            t.kind = TKind::None;
            t.key = "escorthack:" + ObjectName(a);  // keeps the commitment while autocombat shocks it
            t.name = "shocking " + ObjectName(a) + " before the hack";
            return true;
        }
        // Stunned now (by us or anyone): hack it from here before it wakes (the hack focus is set directly).
        if (hackRange || (a == shockReq && g_now - shockReqAt < 25.f && d < 900.f && MachineStunned(a))) {
            if (!hackRange) Log("autopilot: escort: %s is stunned after our shock: hacking it from %.0f uu before it wakes", ObjectName(a).c_str(), d);
            since.erase(a);
            StartRealHack(p, a, d);
            t.kind = TKind::None;
            t.key = "hacking:" + ObjectName(a);
            t.name = "hacking " + ObjectName(a);
            return true;
        }
        // 17:00:34 (OutsideAtriumTurret killed the sister from 1456 uu, never picked): each skip is logged once.
        static std::set<void*> saidSkip;
        const std::vector<int> nn = NearestNodes(al, 1, 450.f, 400.f);
        if (nn.empty() || fabsf(g_nodes[nn[0]].p.Z - al.Z) > 400.f) {
            if (saidSkip.insert(a).second)
                Log("autopilot: escort: %s at %s (%.0f uu from her): no nav node to stand on within 450 uu: left to the guns",
                    ObjectName(a).c_str(), V3(al).c_str(), Dist(al, ActorLoc(sister)));
            if (a == committed) {
                Blacklist(key, 600.f, "no nav node to stand on: left to the guns");
                committed = nullptr;
            }
            continue;
        }
        const FVector np = g_nodes[nn[0]].p;
        if (d < bestD) {
            bestD = d;
            best = a;
            stand = Dist(np, al) < 120.f ? np : al;  // go right up to it (the node may be 300 uu off)
        }
    }
    if (!best) return ammoTrip();
    // The 45 s run only while this hack is the target (17:03: an ammo detour used up both machines' time).
    const std::string bestKey = "escorthack:" + ObjectName(best);
    if (g_target.key != bestKey) since.erase(best);
    static std::map<void*, float> limit;  // 45 s plus 1 s per 150 uu of the straight distance at the start
    committed = best;
    static std::map<void*, float> saidAt;
    if (!since.count(best)) {
        since[best] = g_now;
        limit[best] = 45.f + bestD / 150.f;
        if (g_now - saidAt[best] > 30.f) saidAt[best] = g_now, Log("autopilot: escort: going to hack %s (%s), %.0f uu from me, %.0f uu from %s", ObjectName(best).c_str(), ClassName(best).c_str(),
            bestD, Dist(ActorLoc(best), ActorLoc(sister)), ObjectName(sister).c_str());
    } else if (g_now - since[best] > limit[best]) {
        Blacklist("escorthack:" + ObjectName(best), 600.f, "not reached in time: left to the guns");
        since.erase(best);
        return ammoTrip();
    }
    // 2026-12-26 04:21-04:24 (7-Gauntlet, guest-led): SpawnedDeck7SecurityCameraWall1 on a wall 190 uu up; the nav path to
    // it was 8000 uu for 300 uu straight, and every ammo or fight detour restarted the 45 s clock above, so the leader
    // went back and forth for 3 min while she waited. (1) In clear sight within 700 uu the hack starts from here (the hack
    // focus is set directly, as for a stunned turret). (2) 120 s in all on one machine, detours included, sets it aside.
    static std::map<void*, float> firstAt;
    if (!firstAt.count(best) || g_now - firstAt[best] > 900.f) firstAt[best] = g_now;
    if (bestD < 700.f && TraceClear(p.pawn, FVector{p.location.X, p.location.Y, p.location.Z + FloatProp(p.pawn, "BaseEyeHeight", 60.f)}, ActorLoc(best), best)) {
        Log("autopilot: escort: %s in clear sight at %.0f uu: hacking it from here", ObjectName(best).c_str(), bestD);
        since.erase(best);
        StartRealHack(p, best, bestD);
        t.kind = TKind::None;
        t.key = "hacking:" + ObjectName(best);
        t.name = "hacking " + ObjectName(best);
        return true;
    }
    if (g_now - firstAt[best] > 120.f) {
        Blacklist("escorthack:" + ObjectName(best), 600.f, "120 s on it in all (detours included): left to the guns");
        since.erase(best);
        firstAt.erase(best);
        committed = nullptr;
        return ammoTrip();
    }
    t.kind = TKind::Explore;
    t.actor = MakeRef(best);
    t.loc = stand;
    t.name = "hack " + ObjectName(best) + " (" + ClassName(best) + ") before the escorted sister passes";
    t.key = "escorthack:" + ObjectName(best);
    return true;
}

bool PickPhoto(const LocalPlayer& p, Target& t) {
    PERF_SCOPE("ap.PickPhoto");
    const QuestInfo q = ReadQuest(p);
    if (!QuestIsPhoto(q)) return false;
    std::string why;
    void* s = PickPhotoSubject(p, q, why);
    if (!s) {
        Fail("photo-none:" + q.id, "photo quest '%s' \"%s\": no subject found in the level's photo filters (%u filters)", q.id.c_str(),
             q.title.c_str(), static_cast<unsigned>(g_photoFilters.size()));
        return false;
    }
    t.kind = TKind::Explore;
    t.actor = MakeRef(s);
    t.loc = ActorLoc(s);
    t.name = ObjectName(s) + " (" + ClassName(s) + ", photo subject by " + why + ")";
    t.key = "photo:" + ObjectName(s);
    return true;
}
bool HoldingClass(void* pawn, const char* cls) {
    void* h = GetObjectProp(pawn, "ActiveHoldable");
    return h && ClassName(h) == cls;
}
bool EquipClass(void* pawn, const char* cls) {
    FNameValue n{};
    const std::wstring w(cls, cls + strlen(cls));
    const int size = FunctionParmsSize(pawn, L"EquipHoldableByClassName");
    if (!LookupName(w.c_str(), n) || size < 8 || size > 32) return false;
    uint8_t parms[32] = {};
    memcpy(parms, &n, sizeof(n));
    return CallFunction(pawn, L"EquipHoldableByClassName", parms, static_cast<size_t>(size));
}
void Face(void* pawn, const FVector& from, const FVector& to, bool pitch);
FVector PhotoAim(void* s) {
    FVector a = ActorLoc(s);
    const float h = FloatProp(s, "CollisionHeight", 40.f);
    a.Z += (h > 0.f && h < 200.f) ? h * 0.2f : 0.f;
    return a;
}
FVector EyeOf(const LocalPlayer& p) {
    const CameraView cv = ReadCamera();
    if (cv.valid && Dist(cv.location, p.location) < 200.f) return cv.location;
    return Up(p.location, FloatProp(p.pawn, "BaseEyeHeight", 60.f));
}
void StartPhoto(const LocalPlayer& p, void* s) {
    const QuestInfo q = ReadQuest(p);
    g_photo = PhotoState{};
    g_photo.active = true;
    g_photo.subject = MakeRef(s);
    g_photo.since = g_now;
    g_photo.at = g_now - 10.f;  // equip at once
    g_photo.quest = q.id;
    g_photo.objective = q.objective;
    void* h = GetObjectProp(p.pawn, "ActiveHoldable");
    g_photo.prevWeapon = h ? ClassName(h) : "";
    g_photo.countBefore = PhotoCount(s);
    void* cam = nullptr;
    for (void* hh : ObjArray(p.pawn, "Holdables"))
        if (ClassName(hh) == "ResearchCamera") cam = hh;
    Log("autopilot: photo: %s in view at %.0f uu (quest '%s', photo count %d): taking out the camera (%s, film %d)", ObjectName(s).c_str(),
        Dist(p.location, ActorLoc(s)), q.id.c_str(), g_photo.countBefore, cam ? "held" : "NOT in the inventory",
        cam ? IntProp(cam, "RoundsRemaining", -1) : -1);
}
void EndPhoto(const LocalPlayer& p, const char* why) {
    Log("autopilot: photo: done (%s)", why);
    if (!g_photo.prevWeapon.empty() && g_photo.prevWeapon != "ResearchCamera") EquipClass(p.pawn, g_photo.prevWeapon.c_str());
    else EquipClass(p.pawn, "Pistol");
    g_photo = PhotoState{};
}
// Runs the photo steps; true while it owns the frame.
bool PhotoStep(const LocalPlayer& p) {
    if (!g_photo.active) return false;
    void* s = g_photo.subject.Valid() ? g_photo.subject.a : nullptr;
    const QuestInfo q = ReadQuest(p);
    if (q.id != g_photo.quest || q.objective != g_photo.objective || (s && PhotoCount(s) > g_photo.countBefore && g_photo.countBefore >= 0)) {
        EndPhoto(p, q.id != g_photo.quest || q.objective != g_photo.objective ? "the quest moved on" : "the subject counts the photo");
        Blacklist("photo:" + (s ? ObjectName(s) : std::string("?")), 120.f, "photographed");
        return true;
    }
    if (!s || g_now - g_photo.since > 45.f) {
        EndPhoto(p, s ? "45 s without the quest moving on" : "subject gone");
        return true;
    }
    Face(p.pawn, EyeOf(p), PhotoAim(s), true);
    switch (g_photo.step) {
        case 0:  // camera out
            if (HoldingClass(p.pawn, "ResearchCamera")) {
                g_photo.step = 1;
                g_photo.at = g_now;
            } else if (g_now - g_photo.at > 2.5f) {
                g_photo.at = g_now;
                Log("autopilot: photo: equip ResearchCamera -> %d", EquipClass(p.pawn, "ResearchCamera"));
            }
            break;
        case 1:  // aimed for 0.6 s: press the shutter (the fire key) and release it
            if (g_now - g_photo.at > 0.6f) {
                uint8_t parms[16] = {};
                const int bs = FunctionParmsSize(p.controller, L"BeginFiring"), cs = FunctionParmsSize(p.controller, L"CeaseFiring");
                const bool b = bs >= 0 && bs <= 16 && CallFunction(p.controller, L"BeginFiring", bs ? parms : nullptr, static_cast<size_t>(bs));
                const bool c = cs >= 0 && cs <= 16 && CallFunction(p.controller, L"CeaseFiring", cs ? parms : nullptr, static_cast<size_t>(cs));
                ++g_photo.tries;
                ++g_photoTries[s];
                Log("autopilot: photo: shot %d at %s (%.0f uu, visible %d): BeginFiring %d CeaseFiring %d", g_photo.tries, ObjectName(s).c_str(),
                    Dist(p.location, ActorLoc(s)), Visible(p.pawn, EyeOf(p), PhotoAim(s)), b, c);
                g_photo.step = 2;
                g_photo.at = g_now;
            }
            break;
        case 2:  // wait for the photo to count
            if (g_now - g_photo.at > 4.f) {
                if (g_photo.tries < 3) {
                    g_photo.step = 1;
                    g_photo.at = g_now;
                } else {
                    // CHEAT fallback after 3 real shots: what the camera calls for a subject.
                    const int size = FunctionParmsSize(p.pawn, L"OnObjectPhotographed");
                    bool ok = false;
                    // 2026-12-25 (4-Recreation, SpawnCobb never ran in pass 2): the camera given back by `!loadout giveitem`
                    // had no film (RoundsRemaining 0), so every real shot was empty and this fallback sent Score 0. With film
                    // the same shot scores 59 and Cohen's chain (Friend2PictureResultsScript -> AnyPhotoTaken ->
                    // FirstPhotoTaken) runs. OnObjectPhotographed(theObject, Score): the fallback now sends a real-range
                    // score (60) and logs the film left.
                    void* cam = nullptr;
                    for (void* hh : ObjArray(p.pawn, "Holdables"))
                        if (ClassName(hh) == "ResearchCamera") cam = hh;
                    const int film = cam ? IntProp(cam, "RoundsRemaining", -1) : -1;
                    if (size >= 8 && size <= 64) {
                        uint8_t parms[64] = {};
                        memcpy(parms, &s, sizeof(s));
                        const int32_t score = 60;
                        memcpy(parms + 4, &score, sizeof(score));
                        ok = CallFunction(p.pawn, L"OnObjectPhotographed", parms, static_cast<size_t>(size));
                    }
                    Log("autopilot: photo: CHEAT 3 real camera shots of %s did not count (film left %d%s): OnObjectPhotographed(score 60) -> %d",
                        ObjectName(s).c_str(), film, film == 0 ? ": no film, the shots were empty" : "", ok);
                    g_photo.tries = 99;
                    g_photo.step = 3;
                    g_photo.at = g_now;
                }
            }
            break;
        default:
            if (g_now - g_photo.at > 5.f) EndPhoto(p, "fallback used");
            break;
    }
    return true;
}

bool QuestIsDefend(const QuestInfo& q) {
    return !q.id.empty() && (HasI(q.title, "Hold off") || HasI(q.title, "Survive") || HasI(q.title, "Defend") || HasI(q.id, "Defend") ||
                             HasI(q.id, "Siege"));
}
bool g_escortActive = false;  // ChooseTarget: an escort quest keeps the host by the escorted pawn
Target ChooseTarget(const LocalPlayer& p) {
    PERF_SCOPE("ap.choose");
    Target t;
    // A defend quest with no arrow: the waves come to the players; stay (no tour of the level through
    // gates that only the siege's victory opens).
    if (!g_manual) {
        const QuestInfo dq = ReadQuest(p);
        const bool arrow = !dq.arrow.empty() && !EqI(dq.arrow, "None");
        if (QuestIsDefend(dq) && !arrow) {
            t.kind = TKind::None;
            t.key = "hold:" + dq.id;
            t.name = "hold position: defend quest '" + dq.id + "' (waves are cleared where they come)";
            return t;
        }
    }
    if (g_manual) {
        t.kind = TKind::Manual;
        t.loc = g_manualLoc;
        t.name = "goto " + V3(g_manualLoc);
        t.key = "goto:" + V3(g_manualLoc);
        return t;
    }
    // Shift 19 (coordinator; 7-Science EscortGathererToEnd): during an escort quest whose arrow is the escorted
    // pawn, the host stays with her: walk to her when over 300 uu away, else stand by her. No explore, loot or
    // story detours and no hold for a wedged follower (GPGDoor1 opened for her crawl, stayed open about 40 s, then
    // shut for good with the host on the wrong side). Once she stands still with the host within 1200 uu, the
    // normal choice runs (it takes the exit she waits at).
    // Shift 20 (7-BossFight 04:46:36): Fontaine back in his chair opens a ~12 s drain window; the host went for a
    // supply-ammo story item 2,100 uu away instead. His drain marker comes before anything else.
    // 2026-12-23 (user, 1-Medical: "the bots just walked over an ice block in the hallway instead of melting it"): ice
    // on the route and no Incinerate yet: the level's Incinerate plasmid pickup comes first (the host and the guest
    // each take their own), then the melt (autocombat) clears the ice the real way.
    if (AutoCombatNeedsIncinerate()) {
        static float scanAt = -1e9f;
        static ActorRef pick;
        if (g_now - scanAt > 3.f) {
            scanAt = g_now;
            pick = ActorRef{};
            for (void* a : FindObjectsOfClass("Pickup", "", 20000))
                if (a && ActorLive(a) && ActorLevel(a) == ActorLevel(p.pawn) && GetBoolProp(a, "bHidden") != 1 &&
                    (HasI(FullNameProp(a, "Label"), "Incinerat") || HasI(ClassName(a), "Incinerat")))
                    pick = MakeRef(a);
        }
        if (pick.Valid() && ActorLive(pick.a)) {
            Target s;
            s.kind = TKind::Explore;
            s.actor = pick;
            s.loc = ActorLoc(pick.a);
            s.usable = true;
            s.name = ObjectName(pick.a) + " ('" + FullNameProp(pick.a, "Label") + "': ice blocks the route and there is no Incinerate)";
            s.key = "incinerate:" + ObjectName(pick.a);
            if (!Blacklisted(s.key)) {
                static std::string said;
                if (said != s.key) Log("autopilot: target: %s", s.name.c_str()), said = s.key;
                return s;
            }
        }
    }
    // Shift 39 test aid ("!autopilot atlassafe on"): in the Fontaine fight the objective player holds where it stands:
    // no walk to his drain marker or to him, no drain (staged host hits in 7-BossFight; his death ends the game).
    if (AutoCombatAtlasSafe() && g_role == Role::Objective && FontaineNow(p)) {  // followers follow the held host
        Target h;
        h.kind = TKind::None;
        h.key = "hold:atlassafe";
        h.name = "hold (atlassafe: Fontaine is not approached or drained)";
        return h;
    }
    if (g_role == Role::Objective) {
        Target s;
        // 2026-12-25 (co-op wait takeover, guest): a drain key given up after a 20 s stuck was still returned here; Plan's
        // "set aside" check then dropped it, every frame for the 180 s blacklist (re-planned ~250 times a second, no move).
        if (ReadQuestArrow(p, s) && s.actor.Valid() && IsA(s.actor.a, "Atlas") && s.name.find(" -> drain ") != std::string::npos &&
            !g_arrivedKeys.count(s.key) && !Blacklisted(s.key))
            return s;
        // Coordinator: out of the chair, fight from within 600 uu of his drain marker (each new seat is a short walk);
        // no story-item or explore detours during the fight.
        if (void* f = FontaineNow(p)) {
            void* m = GetObjectProp(f, "PlayerDrainPosition");
            if (m && (GetBoolProp(f, "bInChair") != 1 || (!IsHost() && !WorldHostChairKnown() && Dist(ActorLoc(m), ActorLoc(f)) > 400.f))) {
                Target h;
                if (Dist2D(p.location, ActorLoc(m)) > 600.f) {
                    h.kind = TKind::Explore;
                    h.loc = ActorLoc(m);
                    h.name = "back to Fontaine's drain spot " + ObjectName(m) + " (fight from within 600 uu)";
                    h.key = "atlasstage:" + ObjectName(m);
                } else {
                    h.kind = TKind::None;
                    h.key = "hold:atlasstage";
                    h.name = "hold near Fontaine's drain spot (fighting from here)";
                }
                return h;
            }
        }
    }
    g_escortActive = false;
    if (g_role == Role::Objective && g_routeIdx >= g_route.size()) {
        const QuestInfo eq = ReadQuest(p);
        Target s;
        // Before a summon (the arrow is a Little Sister vent): stock up and hack what watches the vent first.
        if (HasI(eq.id, "Escort") && ReadQuestArrow(p, s) && s.actor.Valid() && IsA(s.actor.a, "GathererVent") &&
            GetBoolProp(s.actor.a, "bPlayerCanSpawn") == 1 && EscortPrepTarget(p, s.actor.a, t)) {
            static float said = -1e9f;
            if (g_now - said > 30.f) said = g_now, Log("autopilot: escort: before the summon at %s: %s first", ObjectName(s.actor.a).c_str(), t.name.c_str());
            return t;
        }
        if (HasI(eq.id, "Escort") && ReadQuestArrow(p, s) && s.actor.Valid() && IsA(s.actor.a, "Pawn")) {
            // 2026-12-26 (7-Gauntlet, guest-led): the arrow names the host's sister (SpawnedPlayerEscortedGatherer1); on this
            // client that name was a dead local copy (label DeadPlayerEscortedGatherer), and the real one is her replica
            // under another name. The guest stood by the corpse for minutes while she waited. Use the replica.
            if (!IsHost()) {
                void* rep = RepFindByHostPath(ObjectPath(s.actor.a));
                if (rep && rep != s.actor.a) {
                    static void* said = nullptr;
                    if (said != rep) said = rep, Log("autopilot: escort: the arrow's %s is the host's sister: following her replica %s here",
                                                     ObjectName(s.actor.a).c_str(), ObjectName(rep).c_str());
                    s.actor = MakeRef(rep);
                    s.loc = ActorLoc(rep);
                }
            }
            g_escortActive = true;
            if (EscortPrepTarget(p, s.actor.a, t)) return t;
            FVector av{};
            const bool still = VecProp(s.actor.a, "Velocity", av) && sqrtf(av.X * av.X + av.Y * av.Y) < 20.f;
            const float d = Dist(p.location, s.loc);
            // 02:22:36: she waited at PathNode63, the host reached her, the arrival use picked ToGauntDoor0 471 uu off
            // and dropped it (out of reach), then the normal choice explored. The exit she waits at is the target.
            void* exitObj = nullptr;
            float ed = 800.f;
            for (void* a : g_exitObjs)
                if (a && ActorLive(a) && TransitionClass(a) && !LeadsBack(a) && Dist(ActorLoc(a), s.loc) < ed) {
                    ed = Dist(ActorLoc(a), s.loc);
                    exitObj = a;
                }
            std::string exitWhy;
            if (still && exitObj && d < 1200.f) {
                if (Blacklisted("escort-exit:" + ObjectName(exitObj))) exitWhy = ObjectName(exitObj) + " set aside (blacklisted)";
            }
            if (!exitWhy.empty()) {
                Fail("escort-exitno:" + g_map + exitWhy, "escort quest '%s': not taking the exit: %s; standing by %s", eq.id.c_str(), exitWhy.c_str(),
                     ObjectName(s.actor.a).c_str());
            } else if (still && exitObj && d < 1200.f) {
                t.kind = TKind::Exit;
                t.actor = MakeRef(exitObj);
                t.loc = ActorLoc(exitObj);
                t.name = ObjectName(exitObj) + " (escort: the exit " + ObjectName(s.actor.a) + " waits at, " + std::to_string(static_cast<int>(ed)) + " uu)";
                t.key = "escort-exit:" + ObjectName(exitObj);
                t.usable = IsUsableObject(exitObj) || FindFunctionObject(exitObj, L"OnUsed");
                t.volume = IsA(exitObj, "Volume");
                Fail("escort-exit:" + g_map, "escort quest '%s': %s waits by %s: taking it", eq.id.c_str(), ObjectName(s.actor.a).c_str(), ObjectName(exitObj).c_str());
                return t;
            }
            {
                // 18:51: the level's escort wait distance is 300 uu (ActionChangePEGWaitDistance); she sets off again
                // under 0.8 x that, so "by her" is within 200 uu (at 300 she stood waiting for an escort 300 uu off).
                if ((d < 200.f && fabsf(p.location.Z - s.loc.Z) < 150.f) || (!exitWhy.empty() && d < 400.f)) {
                    t.kind = TKind::None;
                    t.key = "escort:" + eq.id;
                    t.name = "stay by the escorted " + ObjectName(s.actor.a) + " (" + std::to_string(static_cast<int>(d)) + " uu)";
                    return t;
                }
                s.key = "escort:" + eq.id + ":" + eq.arrow;  // never blacklisted: re-planned while stuck
                // 7-Gauntlet 02:38-02:40: the path's last hop ran straight from FloorPoint345 to her position, through a
                // wall, and the host wedged. Walk to the nav node nearest her (her floor, 400 uu) instead.
                if (g_nodes.empty() && !g_graphTried) BuildGraph(p);
                const std::vector<int> nn = NearestNodes(s.loc, 1, 400.f, 100.f);
                if (!nn.empty()) s.loc = g_nodes[nn[0]].p;
                return s;
            }
        }
    }
    if (g_routeIdx < g_route.size()) {
        t.kind = TKind::Route;
        t.loc = g_route[g_routeIdx];
        t.name = "route #" + std::to_string(g_routeIdx);
        t.key = "route:" + std::to_string(g_routeIdx);
        return t;
    }
    // Shift 15 (22:32, 6-Resi Get1stDoseUpdated): the arrow PathNode0 is 3,630 uu overhead, the nav graph has no
    // way up (FindPathToward 0 nodes) and the host spent its cheat budget on 0 uu tier-4 steps. The way up is the
    // lift (ScriptableMover0, ride button ElevatorButton1 in the car at the bottom, ElevatorButton0 at the top).
    // An arrow over 800 uu up or down with no nav path: go for a lift ride button on this floor whose twin button
    // (another ElevatorButton) is nearer the arrow's height, and ride it (the ride code waits for the others).
    if (g_role == Role::Objective && !g_gatePursuit.Valid()) {
        Target arrow;
        if (ReadGps(p, arrow) || ReadQuestArrow(p, arrow)) {
            const float dz = arrow.loc.Z - p.location.Z;
            static std::string noPathKey;
            static float noPathAt = -1e9f;
            static bool noPath = false;
            const std::string k = g_map + "|" + arrow.key;
            if (fabsf(dz) > 800.f && (k != noPathKey || g_now - noPathAt > 20.f)) {
                noPathKey = k;
                noPathAt = g_now;
                std::vector<int> idx;
                Target tt = arrow;
                noPath = !(AStar(p, tt, idx) && !idx.empty());
                // Shift 15 (22:48, the way back down): A* does find a path, through the lift shaft (two nodes 3,000 uu
                // apart in height, nearly above each other). Walking that edge only works riding the car: same as no path.
                FVector prev = p.location;
                for (size_t i = 0; !noPath && i < idx.size() && i < 12; ++i) {
                    const FVector w = g_nodes[idx[i]].p;
                    if (fabsf(w.Z - prev.Z) > 800.f && Dist2D(w, prev) < 600.f) noPath = true;
                    prev = w;
                }
            }
            if (fabsf(dz) > 800.f && k == noPathKey && noPath) {
                std::vector<void*> btns;
                for (void* b : FindObjectsOfClass("ElevatorButton", "", kLiftButtonScan))
                    if (ClassName(b) == "ElevatorButton" && ActorLevel(b) == ActorLevel(p.pawn)) btns.push_back(b);
                void* best = nullptr;
                float bestD = 1e30f;
                // 2026-12-25 (6-Resi pass 2, 10 min): the host was on a middle floor (z 1447) and the car's ride button
                // at z 454, so no button was within 250 uu of its floor and the lift was never tried. Pass 1 (this
                // floor's buttons) first, then any floor's button: it walks there first (A* to the button).
                for (int pass = 0; pass < 2 && !best; ++pass)
                    for (void* b : btns) {
                        const FVector bl = ActorLoc(b);
                        if (pass == 0 && fabsf(bl.Z - p.location.Z) > 250.f) continue;
                        bool goesThere = false;
                        for (void* o : btns)
                            if (o != b && fabsf(ActorLoc(o).Z - arrow.loc.Z) + 800.f < fabsf(bl.Z - arrow.loc.Z)) goesThere = true;
                        if (!goesThere) continue;
                        const float d = Dist(bl, p.location);
                        if (d < bestD) {
                            bestD = d;
                            best = b;
                        }
                    }
                static std::map<void*, float> pressAt;
                if (best && g_used.count(best) && g_now - pressAt[best] > 25.f) g_used.erase(best);  // the ride did not happen: again
                if (best && !g_used.count(best)) {
                    pressAt[best] = g_now;
                    g_gatePursuit = MakeRef(best);
                    g_gateName = "the lift towards the arrow";
                    Fail("liftto:" + ObjectName(best), "arrow %s is %.0f uu %s with no nav path: riding the lift (%s at %s, %.0f uu)",
                         arrow.name.c_str(), fabsf(dz), dz > 0.f ? "up" : "down", ObjectName(best).c_str(), V3(ActorLoc(best)).c_str(), bestD);
                }
            }
        }
    }
    if (g_gatePursuit.Valid()) {
        void* a = g_gatePursuit.a;
        const std::string key = "gate:" + ObjectName(a);
        if (g_used.count(a) || Blacklisted(key) || !PlacedTarget(a) || (IsA(a, "TriggerVolume") && !TriggerPending(a))) {
            g_gatePursuit = ActorRef{};
        } else {
            t.kind = TKind::Explore;
            t.actor = g_gatePursuit;
            t.loc = ActorLoc(a);
            t.volume = IsA(a, "Volume");
            t.usable = !t.volume && (IsUsableObject(a) || FindFunctionObject(a, L"OnUsed"));
            // A radius trigger: its near edge (on the player's side) is enough, and its centre may be
            // behind the very gate it opens.
            const float reach = t.usable || t.volume ? 0.f : TriggerReach(a);
            if (reach > 150.f) {
                FVector d = Sub(p.location, t.loc);
                d.Z = 0.f;
                const float len = Len2D(d);
                if (len > reach * 0.6f) t.loc = Add(t.loc, Mul(d, reach * 0.6f / len));
            }
            t.name = ObjectName(a) + " (" + ClassName(a) + ", opens " + g_gateName + ")";
            t.key = key;
            return t;
        }
    }
    // Vending (vending.cpp): ammo for a gun at one clip or less, EVE hypo / first aid at 0, a machine within
    // 1500 uu. "loot:" key: optional like combat loot (dropped when stuck, behind a locked gate, after 30 s).
    if (std::string why; void* m = AutoCombatEnabled() ? VendingPick(p, why) : nullptr) {
        Target s;
        s.kind = TKind::Explore;
        s.actor = MakeRef(m);
        s.loc = ActorLoc(m);
        s.name = ObjectName(m) + " (vending: " + why + ")";
        s.key = "loot:vend:" + ObjectName(m);
        if (!Blacklisted(s.key)) return s;
        VendingSkip(m, 900.f, "the autopilot gave up on it");
    }
    // Shift 11 (user: "get item buying in too so they have ammo"): every gun empty -> a resupply trip to the
    // machine with the shortest nav path (any floor, up to 15000 uu) that sells ammo for a carried gun.
    // Not "loot:": kept past 30 s; the starvation CHEAT top-up waits for it.
    if (AutoCombatEnabled() && AutoCombatNoGunAmmo(p)) {
        auto pathLen = [&](void* m) -> float {
            static std::map<void*, std::pair<float, float>> cache;  // machine -> (at, length; -1 = no path)
            auto& c = cache[m];
            if (c.first == 0.f || g_now - c.first > 30.f) {
                Target tt;
                tt.loc = ActorLoc(m);
                tt.actor = MakeRef(m);
                std::vector<int> idx;
                float len = -1.f;
                if (AStar(p, tt, idx) && !idx.empty()) {
                    FVector prev = p.location;
                    len = 0.f;
                    for (int i : idx) {
                        len += Dist(prev, g_nodes[i].p);
                        prev = g_nodes[i].p;
                    }
                    len += Dist(prev, tt.loc);
                }
                c = {g_now, len};
            }
            return c.second;
        };
        std::string why;
        if (void* m = VendingPickFar(p, why, pathLen, 1500.f)) {  // shift 13: detours up to 1500 uu (was 15000)
            Target s;
            s.kind = TKind::Explore;
            s.actor = MakeRef(m);
            s.loc = ActorLoc(m);
            s.name = ObjectName(m) + " (resupply trip: " + why + ")";
            s.key = "vendtrip:" + ObjectName(m);
            if (!Blacklisted(s.key)) {
                AutoCombatResupplyTrip();
                return s;
            }
            VendingSkip(m, 600.f, "the autopilot gave up on the resupply trip");
        }
    }
    {  // Shift 15 (perf): a picker that found nothing waits 2 s (it scans every object: 30-130 ms)
        static float idleUntil = -1e9f;
        if (g_now >= idleUntil) {
            Target s;
            if (PickCombatLootTarget(p, s)) return s;
            idleUntil = g_now + 2.f;
        }
    }
    if (Target s; PickPhoto(p, s)) return s;
    {  // Shift 15 (perf): a picker that found nothing waits 2 s (it scans every object: 30-130 ms)
        static float idleUntil = -1e9f;
        if (g_now >= idleUntil) {
            Target s;
            if (PickSister(p, s)) return s;
            idleUntil = g_now + 2.f;
        }
    }
    {  // Shift 15 (perf): a picker that found nothing waits 2 s (it scans every object: 30-130 ms)
        static float idleUntil = -1e9f;
        if (g_now >= idleUntil) {
            Target s;
            if (PickStoryHolder(p, s, true)) return s;
            idleUntil = g_now + 2.f;
        }
    }
    // 2026-12-25 (6-Resi pass 2, 8 min): the host used SewerWheelSocket1 again and again by the blast door while
    // SewerWheelItem1 (a socket item, so only an explore candidate) lay 1,200 uu off the GPS route. Once a socket
    // has been used, its "<X>Item" still in the level comes before the GPS and the arrow.
    for (auto& r : g_usables) {
        if (!r.Valid() || !g_used.count(r.a)) continue;
        const std::string c = ClassName(r.a);
        if (c.size() <= 6 || c.compare(c.size() - 6, 6, "Socket") != 0) continue;
        const std::string item = c.substr(0, c.size() - 6) + "Item";
        for (auto& q : g_usables) {
            if (!q.Valid() || g_used.count(q.a) || ClassName(q.a) != item || GetBoolProp(q.a, "bHidden") == 1) continue;
            const std::string k = "socketitem:" + ObjectName(q.a);
            if (Blacklisted(k) || g_arrivedKeys.count(k)) continue;
            Target s;
            s.kind = TKind::Explore;
            s.actor = MakeRef(q.a);
            s.loc = ActorLoc(q.a);
            s.usable = true;
            s.name = ObjectName(q.a) + " (" + item + ", for the used " + ObjectName(r.a) + ")";
            s.key = k;
            static std::string said;
            if (said != k) {
                said = k;
                Log("autopilot: socket item first: %s", s.name.c_str());
            }
            return s;
        }
    }
    Target o;
    if (ReadGps(p, o) && !g_arrivedKeys.count(o.key) && !Blacklisted(o.key)) return o;
    o = Target{};
    if (ReadQuestArrow(p, o) && !g_arrivedKeys.count(o.key) && !Blacklisted(o.key)) return o;
    // Shift 11 (user: "they should be following the quest arrow"): at the arrow, the usables around it (within 1200 uu;
    // 900 uu; switches, valves, elevator buttons) come before anything across the level, each once per quest,
    // nearest to the arrow first. 5-Hephaestus RedirectSteam: arrow PathNode167 by the lift, LavaFlowSwitch
    // 650 uu from it; the host had gone 4,700 uu off to CoreLiftSwitch0.
    if (!o.key.empty()) {
        const QuestInfo aq = ReadQuest(p);
        const FVector al = o.loc;
        void* best = nullptr;
        float bd = 1200.f;
        std::set<void*> cand;
        for (auto& r : g_usables)
            if (r.Valid()) cand.insert(r.a);
        for (void* su : g_storyUsable) cand.insert(su);
        for (void* u : cand) {
            if (!ActorLive(u) || GetBoolProp(u, "bHidden") == 1 || !IsUsableObject(u)) continue;
            const std::string k = "arrowuse:" + aq.id + ":" + ObjectName(u);
            if (Blacklisted(k) || g_arrivedKeys.count(k)) continue;
            const std::string c = ClassName(u);
            // 2026-12-25 (5-Hephaestus FindEMPBomb, 20 min): the quest ends when the diary LogEMPIngredientsLog (LogPickup1,
            // 836 uu from arrow PathNode53) has played. Audio diaries by the arrow are arrow uses; other pickups are not.
            if ((IsA(u, "Pickup") && !HasI(c, "LogPickup")) || IsA(u, "VendingStation") || HasI(c, "Container") || HasI(c, "Resurrection") || HasI(c, "Keypad") ||
                (HasI(c, "Gatherer") && !HasI(c, "Gauntlet_Gatherer") && !g_storyDevices.count(u)) || HasI(c, "Door") || HasI(c, "Body"))
                continue;
            const float d = Dist(ActorLoc(u), al);
            if (d < bd) {
                bd = d;
                best = u;
            }
        }
        if (best) {
            Target s;
            s.kind = TKind::Explore;
            s.actor = MakeRef(best);
            s.loc = ActorLoc(best);
            s.usable = true;
            s.name = ObjectName(best) + " (" + ClassName(best) + ", by the quest arrow " + aq.arrow + ")";
            s.key = "arrowuse:" + aq.id + ":" + ObjectName(best);
            static std::string said;
            if (said != s.key) {
                said = s.key;
                Log("autopilot: arrow use: %s, %.0f uu from arrow %s (quest '%s')", s.name.c_str(), bd, aq.arrow.c_str(), aq.id.c_str());
            }
            return s;
        }
    }
    {  // Shift 15 (perf): a picker that found nothing waits 2 s (it scans every object: 30-130 ms)
        static float idleUntil = -1e9f;
        if (g_now >= idleUntil) {
            Target s;
            if (PickSiblingContainer(p, s)) return s;
            idleUntil = g_now + 2.f;
        }
    }
    {  // Shift 15 (perf): a picker that found nothing waits 2 s (it scans every object: 30-130 ms)
        static float idleUntil = -1e9f;
        if (g_now >= idleUntil) {
            Target s;
            if (o.key.empty() && PickLootTarget(p, s)) return s;
            idleUntil = g_now + 2.f;
        }
    }
    {  // Shift 15 (perf): a picker that found nothing waits 2 s (it scans every object: 30-130 ms)
        static float idleUntil = -1e9f;
        if (g_now >= idleUntil) {
            Target s;
            // 2026-12-25 (4-Recreation KillCobb): a far keypad for a crossbow holder kept winning over CobbLookTrigger0.
            if (o.key.empty() && !(g_set.explore && QnameCandOpen()) && PickStoryHolder(p, s, false)) return s;
            idleUntil = g_now + 2.f;
        }
    }
    if (g_set.explore && o.key.empty() && g_now - g_goToAt > 5.f) {
        // The quest done last in this deck (highest story order among completed ones). If it is a
        // "Go to ..." quest whose arrow is in this map, the story just sent the player to that spot.
        g_goToAt = g_now;
        g_goToQuest.clear();
        void* qm = GetObjectProp(p.pawn, "QuestManager");
        int best = -1;
        void* last = nullptr;
        for (void* top : qm ? ObjArray(qm, "TopLevelQuests") : std::vector<void*>{}) {
            if (GetBoolProp(top, "Completed") != 1 || !QuestForMap(top) || QuestOptional(ObjectName(top))) continue;
            const int order = QuestOrder(qm, ObjectName(top));
            if (order > best) {
                best = order;
                last = top;
            }
        }
        if (last) {
            const std::string id = ObjectName(last);
            const std::string arrow = FullNameProp(last, "ArrowActor"), lvl = FullNameProp(last, "ArrowActorLevelLabel");
            void* a = (HasI(id, "GoTo") || StrProp(last, "FriendlyName").rfind("Go to", 0) == 0) && !arrow.empty() && !EqI(arrow, "None") &&
                              (lvl.empty() || EqI(lvl, "None") || EqI(lvl, g_map))
                          ? FindActorByName(p, arrow)
                          : nullptr;
            if (a) {
                g_goToQuest = id;
                g_goToArrow = ActorLoc(a);
            }
        }
        g_goToMap = g_map;
    }
    if (o.key.empty() && !g_goToQuest.empty() && g_goToMap == g_map && g_set.explore) {
        // "Go to the Farmer's Market." points at the spot by the way out (3-Arcadia PlayerStart1) and
        // completes there; the next quests ("Obtain 7 Enzyme Samples.") have no arrow and are for
        // the next level too. Take the exit next to where that quest led, not a tour of this level.
        if (g_now - g_scanAt > 15.f) Scan(p);
        for (auto& c : g_cands) {
            std::string why;
            if (c.kind != 2 || !c.ref.Valid() || Dist(c.p, g_goToArrow) > 3000.f || Blacklisted("explore:" + c.name) ||
                LeadsBack(c.ref.a))
                continue;
            t.kind = TKind::Exit;
            t.actor = c.ref;
            t.loc = c.p;
            t.name = c.name + " (exit where quest '" + g_goToQuest + "' led)";
            t.key = "explore:" + c.name;
            t.usable = IsUsableObject(c.ref.a);
            t.volume = IsA(c.ref.a, "Volume");
            Fail("goto-exit:" + g_map + c.name, "exit %s: quest '%s' led here and is done; the open quest has no arrow", c.name.c_str(),
                 g_goToQuest.c_str());
            return t;
        }
    }
    // "Leave Fort Frolic." (4-Recreation LeaveRec): its arrow is the spot by the bathysphere and is
    // reached at once; the quest completes only by travelling. Take the travel device by the arrow
    // instead of exploring story triggers across the level (15:55-16:00 the host toured the lifts).
    if (g_set.explore) {  // o is set when the arrow was reached already
        const QuestInfo lq = ReadQuest(p);
        const bool leave = lq.title.rfind("Leave ", 0) == 0 || HasI(lq.id, "Leave");
        // Shift 13 (user: "the door to the end of the level is open but it walked away"): "Go to Andrew Ryan's
        // Office." (GoToCentralControl) has its arrow (PathNode66) by the way out, BulkheadExitDoor (its use runs
        // TransitionBulkheadUsed -> TransitionBulkhead, ActionChangeLevel 5-Ryan by the game's state), and is done
        // only by travelling. Once its arrow is reached: the exit nearest the arrow (any exit object, not only a
        // To*Door / bathysphere), before any exploring.
        const bool goTo = lq.title.rfind("Go to ", 0) == 0 || HasI(lq.id, "GoTo") || IsTravelQuest(lq);
        // Shift 16: "Get a second dose of Lot 192." (6-Resi Get2ndDoseAtLab) has its arrow (PathNode233) 942 uu
        // from ToSlumsDoor1: the dose is on the next level. Any quest whose reached arrow lies within 1200 uu
        // of a forward travel exit takes that exit (PROGRESS STALLED 22:58 otherwise: the bot explored).
        const bool byExit = !leave && !goTo && !lq.id.empty();
        void* la = (leave || goTo || byExit) && (lq.arrowLevel.empty() || EqI(lq.arrowLevel, "None") || EqI(lq.arrowLevel, g_map)) ? FindActorByName(p, lq.arrow)
                                                                                                                 : nullptr;
        if (la) {
            if (g_now - g_scanAt > 15.f) Scan(p);
            void* best = nullptr;
            // Shift 17 (6-Slums GoToBathysphere): the arrow PathNode127 is 3,470 uu from BathysphereSwitch0: a travel
            // device (bathysphere) counts up to 4000 uu for Go to/Leave quests.
            // Shift 17 (coordinator): for a quest that is not a travel quest, the arrow must be on the exit (300 uu),
            // so the 7-Science -> 7-Gauntlet exit is never taken before the level's story is done.
            // 2026-12-24 (6-Resi Get2ndDoseAtLab again): the 300 uu rule left ToSlumsDoor1 (942 uu) out and the host walked
            // the level for 15+ min. A reached arrow with the quest unchanged for 2 min widens it to 1200 uu.
            const bool arrived = g_arrivedKeys.count("quest:" + lq.id + ":" + lq.arrow) || g_arrivedKeys.count("gps:" + lq.arrow);
            float bestD = byExit ? (arrived && g_now - g_questSince > 120.f ? 1200.f : 300.f) : 4000.f;
            for (void* a : g_exitObjs) {
                if (!a || (!goTo && !TransitionClass(a)) || LeadsBack(a) || Blacklisted("leave-exit:" + ObjectName(a))) continue;
                if (goTo && !TransitionClass(a) && !IsUsableObject(a) && !IsA(a, "Volume") && !FindFunctionObject(a, L"OnUsed")) continue;
                const float d = Dist(ActorLoc(a), ActorLoc(la));
                if (d > 3000.f && !TransitionClass(a)) continue;
                if (d < bestD) {
                    bestD = d;
                    best = a;
                }
            }
            if (best) {
                t.kind = TKind::Exit;
                t.actor = MakeRef(best);
                t.loc = ActorLoc(best);
                t.name = ObjectName(best) + " (" + ClassName(best) + ", quest '" + lq.id + "': the way out by its arrow)";
                t.key = "leave-exit:" + ObjectName(best);
                t.usable = IsUsableObject(best) || FindFunctionObject(best, L"OnUsed");
                Fail("leave-exit:" + g_map, "quest '%s' (%s): heading for %s, %.0f uu from the arrow", lq.id.c_str(), lq.title.c_str(),
                     t.name.c_str(), bestD);
                return t;
            }
        }
    }
    // No quest open at all (3-Arcadia after "Go to the Metro Station.": the next quest belongs to
    // 4-Recreation): the story here is done; take the nearest travel device that does not lead back
    // (BathysphereSwitch 'TravelSwitch'), instead of touring the level.
    // A gap of a few seconds between two quests is not "no quest" (4-Recreation 13:43:47: none open
    // for ~30 s between GoToFleetHall and TakeFirstPhoto, and the host set off for a bathysphere
    // 5600 uu away): no quest for 30 s first, holding still meanwhile.
    static float noQuestSince = -1.f;
    static std::string noQuestMap;
    // 2026-12-24 (pass 2): after quarswitched on 1-Medical the open quest is 1-Welcome's GettoHigherGround again (no
    // arrow; the same stale quest sent 2-Fisheries back to the metro): a quest of another level with no arrow
    // counts as no quest here, so the way on (the metro) is taken
    const QuestInfo cq = ReadQuest(p);
    bool staleQuest = false;
    if (!cq.id.empty() && (cq.arrow.empty() || EqI(cq.arrow, "None")) && cq.quest) {
        std::string rl;
        bool here = false, any = false;
        for (auto& l : NameArray(cq.quest, "ReleventLevelLabel")) {
            if (l.empty() || EqI(l, "None")) continue;
            any = true;
            rl += (rl.empty() ? "" : ",") + l;
            if (EqI(l, g_map)) here = true;
        }
        staleQuest = any && !here;
        static std::string loggedStale;
        if (staleQuest && loggedStale != g_map + cq.id) {
            loggedStale = g_map + cq.id;
            Log("autopilot: quest '%s' belongs to %s and has no arrow: treated as no quest on %s", cq.id.c_str(), rl.c_str(), g_map.c_str());
        }
    }
    const bool noQuest = cq.id.empty() || staleQuest;
    if (!noQuest || noQuestMap != g_map) noQuestSince = -1.f;
    noQuestMap = g_map;
    if (noQuest && noQuestSince < 0.f) noQuestSince = g_now;
    if (g_set.explore && o.key.empty() && g_pawnAge > 60.f && noQuest && g_now - noQuestSince < 30.f) {
        t.kind = TKind::None;
        t.key = "noquest-wait";
        t.name = "no quest open: waiting up to 30 s for the next one";
        return t;
    }
    if (g_set.explore && o.key.empty() && g_pawnAge > 60.f && noQuest) {
        if (g_now - g_scanAt > 15.f) Scan(p);
        void* best = nullptr;
        float bestD = 1e30f;
        for (void* a : g_exitObjs) {
            if (!a || !TransitionClass(a) || LeadsBack(a) || g_used.count(a) || Blacklisted("noquest-exit:" + ObjectName(a))) continue;
            const float d = Dist(ActorLoc(a), p.location);
            if (d < bestD) {
                bestD = d;
                best = a;
            }
        }
        if (best) {
            t.kind = TKind::Exit;
            t.actor = MakeRef(best);
            t.loc = ActorLoc(best);
            t.name = ObjectName(best) + " (" + ClassName(best) + ", no quest open: the way on)";
            t.key = "noquest-exit:" + ObjectName(best);
            t.usable = IsUsableObject(best) || FindFunctionObject(best, L"OnUsed");
            Fail("noquest-exit:" + g_map, "no quest open on %s: heading for %s", g_map.c_str(), t.name.c_str());
            return t;
        }
    }
    if (g_set.explore) {
        // Right after a level start a story item may still be hidden (the radio in the bathysphere
        // appears when Atlas calls): wait for it rather than wandering off through a closed door.
        if (g_pawnAge < 120.f) {
            if (g_now - g_scanAt > 15.f) Scan(p);
            for (auto& h : g_hiddenStory) {
                if (!h.Valid() || g_used.count(h.a) || Dist(ActorLoc(h.a), p.location) > 500.f) continue;
                if (IsUsableObject(h.a)) {
                    g_scanAt = -1e9f;  // it can be used now: rescan so it becomes a candidate
                    continue;
                }
                t.kind = TKind::None;
                t.key = "wait:" + ObjectName(h.a);
                t.name = "wait for " + ObjectName(h.a) + " (" + ClassName(h.a) + ")";
                return t;
            }
        }
        if (g_now - g_scanAt > 15.f) Scan(p);
        // 2026-12-23 (2-Fisheries FindPassage "Find the submarine bay.", no arrow, ~30 min on side pickups): a travel-like
        // quest with no arrow that made no progress for 90 s heads for the level exit before more exploring.
        {
            Target a0;
            const QuestInfo nq = ReadQuest(p);
            if (!nq.id.empty() && !ReadGps(p, a0) && !ReadQuestArrow(p, a0) && g_now - g_questSince > 90.f &&
                (IsTravelQuest(nq) || nq.title.rfind("Find the ", 0) == 0 || ArrowInOtherLevel(nq)) && PickExplore(p, t, 2)) {
                Fail("travel-exit:" + g_map + nq.id, "quest '%s' (no arrow, %.0f s): exit %s before exploring", nq.id.c_str(),
                     g_now - g_questSince, t.name.c_str());
                return t;
            }
        }
        if (PickExplore(p, t, 0)) return t;
        // Story ice far away (2-Fisheries freezer: the passage to the submarine bay is behind it).
        for (auto& r : g_farIce) {
            const std::string key = "explore:" + ObjectName(r.a);
            if (!r.Valid() || Blacklisted(key) || g_breakHits[r.a] >= 4 || GetBoolProp(r.a, "bHidden") != 0) continue;
            t.kind = TKind::Explore;
            t.actor = r;
            t.loc = ActorLoc(r.a);
            t.name = ObjectName(r.a) + " (" + ClassName(r.a) + ", far story ice)";
            t.key = key;
            return t;
        }
        if (PickExplore(p, t, 2)) return t;
    }
    return Target{};
}

// ---- path planning ---------------------------------------------------------------------------------
void Plan(const LocalPlayer& p, const Target& t, const char* why) {
    PERF_SCOPE("ap.plan");
    ClearPath();
    g_planAt = g_now;
    g_pathGoal = t.loc;
    if (!g_graphTried) BuildGraph(p);
    // Gates that have opened since they were penalized: the way through them is open again.
    for (auto it = g_gatePen.begin(); it != g_gatePen.end();) {
        // 2026-12-25 (4-Recreation FrozenTunnelDoor3): a sealed door (penalized for locked + bOpenable 0) that a script
        // unlocked stays shut until walked into, so "open" never came and A* found no way to Cobb for 300 s+. Unlocked
        // is enough for a walk-up door.
        bool lockedNow = true;
        const bool unlocked = IsA(it->first, "ShockDoor") && CallBoolFn(it->first, L"IsLocked", lockedNow) && !lockedNow &&
                              GetBoolProp(it->first, "bOpenable") == 0;
        if (GateClosed(it->first) && !unlocked) {
            ++it;
            continue;
        }
        for (int n : it->second)
            if (g_nodePenalty.count(n)) g_nodePenalty[n] = std::max(0.f, g_nodePenalty[n] - 1e6f);
        Log("autopilot: gate %s is %s now: the route may pass it again", ObjectName(it->first).c_str(), unlocked ? "unlocked" : "open");
        it = g_gatePen.erase(it);
    }
    // 1. The game's own GPS route.
    if (t.kind == TKind::Gps) {
        auto list = ObjArray(p.pawn, "GPSPathList");
        int idx = IntProp(p.pawn, "GPSCurrentPathNodeIndex", 0);
        if (idx < 0 || idx >= static_cast<int>(list.size())) idx = 0;
        // The game's route ignores doors only a script opens (3-Arcadia backHallTunnelDoor, bOpenable
        // 0): when it crosses a node next to a gate found locked, plan our own way (A*) instead.
        bool viaGate = false;
        for (size_t i = idx; i < list.size() && !viaGate; ++i) {
            auto it = g_nodeIdx.find(list[i]);
            viaGate = it != g_nodeIdx.end() && g_nodePenalty.count(it->second) && g_nodePenalty[it->second] >= 1e6f;
        }
        if (viaGate) Fail("gps-gate:" + g_map + t.key, "GPS route to %s crosses a locked gate: using A* instead", t.name.c_str());
        if (!viaGate && !list.empty() && Dist(ActorLoc(list[idx]), p.location) < 2500.f) {
            for (size_t i = idx; i < list.size(); ++i) {
                g_path.push_back(ActorLoc(list[i]));
                auto it = g_nodeIdx.find(list[i]);
                g_pathNodes.push_back(it == g_nodeIdx.end() ? -1 : it->second);
            }
            g_pathSrc = "gps";
        }
    }
    // 2. A* over the reachspec graph. After 2 stuck re-plans on the same target, the engine's own
    // FindPathToward goes first (the user: "can it not find full paths?"); both are logged.
    static std::string stuckKey;
    static int stuckPlans = 0;
    if (strstr(why, "stuck")) {
        if (stuckKey == t.key) ++stuckPlans;
        else {
            stuckKey = t.key;
            stuckPlans = 1;
        }
    }
    const bool engineFirst = g_set.enginePath && stuckKey == t.key && stuckPlans >= 2 && (stuckPlans % 2 == 0);
    if (g_path.empty() && engineFirst) {
        void* goal = t.actor.Valid() ? t.actor.a : nullptr;
        if (!goal) {
            auto nearN = NearestNodes(t.loc, 1, 3000.f, 100000.f);
            if (!nearN.empty()) goal = g_nodes[nearN[0]].ref.a;
        }
        std::vector<void*> route;
        const bool ok = EnginePath(p, goal, route);
        Log("autopilot: stuck %d times on %s: engine FindPathToward -> %d (%u nodes)", stuckPlans, t.name.c_str(), ok, static_cast<unsigned>(route.size()));
        // 2026-12-24 (pass 2): a loot or explore target the engine finds no way to after 6 stuck re-plans is left
        // alone for 5 min (1-Medical MachineGunAndStandardBulletPickup0 pulled the host back to one wall 30+ times)
        if (!ok && stuckPlans >= 6 && (t.kind == TKind::Explore || t.key.rfind("storyloot:", 0) == 0 || t.key.rfind("loot:", 0) == 0)) {
            Blacklist(t.key, 300.f, "stuck 6 times, no engine path");
            if (t.actor.Valid()) {
                Blacklist("storyloot:" + ObjectName(t.actor.a), 300.f, "stuck 6 times, no engine path");
                Blacklist("explore:" + ObjectName(t.actor.a), 300.f, "stuck 6 times, no engine path");
            }
        }
        // PvP test 2026-12-22 (Guest3 at (-28135, 3031) for 2+ min: no A* route, FindPathToward 0 nodes, "stuck 16
        // times on PvP hunt"): a match spawn the nav graph does not reach. Ask the arena for another spawn.
        static float relocAt = -1e9f;
        if (t.key == "hunt" && !ok && stuckPlans >= 6 && g_now - relocAt > 30.f) {
            relocAt = g_now;
            ArenaReportStuck("autopilot: PvP hunt has no route from here");
        }
        if (ok)
            for (void* a : route) {
                g_path.push_back(ActorLoc(a));
                auto it = g_nodeIdx.find(a);
                g_pathNodes.push_back(it == g_nodeIdx.end() ? -1 : it->second);
            }
        if (!g_path.empty()) g_pathSrc = "engine";
    }
    if (g_path.empty()) {
        std::vector<int> nodes;
        if (AStar(p, t, nodes)) {
            for (int i : nodes) {
                g_path.push_back(g_nodes[i].p);
                g_pathNodes.push_back(i);
            }
            g_pathSrc = "astar";
        }
    }
    // 3. The engine's pathfinding.
    if (g_path.empty()) {
        void* goal = t.actor.Valid() ? t.actor.a : nullptr;
        if (!goal) {
            auto nearN = NearestNodes(t.loc, 1, 3000.f, 100000.f);
            if (!nearN.empty()) goal = g_nodes[nearN[0]].ref.a;
        }
        std::vector<void*> route;
        if (EnginePath(p, goal, route)) {
            for (void* a : route) {
                g_path.push_back(ActorLoc(a));
                auto it = g_nodeIdx.find(a);
                g_pathNodes.push_back(it == g_nodeIdx.end() ? -1 : it->second);
            }
            g_pathSrc = "engine";
        }
    }
    if (g_path.empty()) g_pathSrc = "direct";
    g_path.push_back(t.loc);
    g_pathNodes.push_back(-1);
    FVector prev = p.location;
    for (auto& w : g_path) {
        g_pathLen += Dist(prev, w);
        prev = w;
    }
    Log("autopilot: path (%s) %s: %u waypoints, %.0f uu, straight %.0f uu -> %s", g_pathSrc.c_str(), why,
        static_cast<unsigned>(g_path.size()), g_pathLen, Dist(p.location, t.loc), t.name.c_str());
    // Shift 10 (19:47, user "bots are stuck"): IonicPickup3 is 2,400 uu above the core pit; with no nav path the
    // "direct" line pulled the host into hops and ghosts until it fell into the pit. A story part with no A* path
    // is set aside and another one chosen.
    if (g_pathSrc == "direct" && Dist(p.location, t.loc) > 600.f &&
        (t.key.rfind("storyloot:", 0) == 0 || t.key.rfind("partuse:", 0) == 0 || t.key.rfind("keypad:", 0) == 0))
        Blacklist(t.key, 180.f, "no nav path (A* found none): another part first");
    // Shift 13 (user, 5-Ryan 21:09: "walking into a wall": LogPickup0 by a 1-waypoint "direct" path, 4,401 uu): no
    // straight line over 300 uu to anything but the GPS / quest arrow, the host (follow) or a manual goto.
    // A route file waypoint is hand-placed like a goto (0-Lighthouse: the swim and the steps have no nav nodes).
    else if (g_pathSrc == "direct" && Dist(p.location, t.loc) > 300.f && t.kind != TKind::Gps && t.kind != TKind::Follow &&
             t.kind != TKind::Manual && t.kind != TKind::Route && t.key.rfind("quest:", 0) != 0) {
        // 2026-12-25 (4-Recreation KillCobb, 3 relaunches): CobbLookTrigger0's seeing node (3112,3548,-413) has no A*
        // route from the rest of the level even with FrozenTunnelDoor3 unlocked; pass 1 got there by a manual goto.
        // An arrowless quest's own view trigger with no route: once per trigger, a logged move (onto the nav node) to
        // the node (unstick rule), and LookAtViewTriggers fires it the real way (no story fire).
        static std::set<void*> moved;
        void* vt = t.actor.Valid() ? t.actor.a : nullptr;
        if (IsHost() && vt && IsA(vt, "InPlayerViewTrigger") && g_qnameCands.count(vt) && moved.insert(vt).second) {
            const FVector from = p.location;
            const bool ok = ApMove(p.pawn, Up(t.loc, 40.f), true);
            Log("autopilot: CHEAT PARITY GAP: quest-name view trigger %s ('%s') has no nav route: moved %s -> %s (%.0f uu) -> %d",
                ObjectName(vt).c_str(), FullNameProp(vt, "Label").c_str(), V3(from).c_str(), V3(t.loc).c_str(), Dist(from, t.loc), ok);
            if (ok) return;
        }
        Blacklist(t.key, 300.f, "no nav path (A* found none), over 300 uu straight: not walked into a wall");
    }
}

// ---- movement --------------------------------------------------------------------------------------
int32_t YawTo(const FVector& from, const FVector& to) {
    return static_cast<int32_t>(atan2f(to.Y - from.Y, to.X - from.X) * kR2U) & 0xFFFF;
}
// Smooth turning (the user: the view snapped): from the controller's current rotation towards the
// wanted one by exponential easing (10/s), capped at 360 deg/s. g_faceSnap: instant (camtest).
float g_faceDt = 0.016f;
void* g_facePc = nullptr;
bool g_faceSnap = false;
void Face(void* pawn, const FVector& from, const FVector& to, bool pitch) {
    FRotator r{0, YawTo(from, to), 0};
    if (pitch) {
        const float d2 = Dist2D(from, to);
        r.Pitch = static_cast<int32_t>(atan2f(to.Z - from.Z, d2 > 1.f ? d2 : 1.f) * kR2U) & 0xFFFF;
    }
    FRotator cur{};
    const int off = g_facePc && !g_faceSnap ? FindPropertyOffset(g_facePc, "Rotation") : -1;
    if (off >= 0 && Rd(U(g_facePc) + off, cur)) {
        auto delta = [](int32_t want, int32_t have) {
            int32_t dd = (want - have) & 0xFFFF;
            if (dd >= 32768) dd -= 65536;
            return dd;
        };
        const float dt = g_faceDt > 0.1f ? 0.1f : g_faceDt;
        const float cap = 65536.f * dt;  // 360 deg/s
        const float k = std::min(1.f, 10.f * dt);
        auto ease = [&](int32_t d) {
            float st = static_cast<float>(d) * k;
            if (fabsf(st) < 30.f) st = static_cast<float>(d) < 0 ? std::max(static_cast<float>(d), -30.f) : std::min(static_cast<float>(d), 30.f);
            return static_cast<int32_t>(std::max(-cap, std::min(cap, st)));
        };
        const int32_t curPitch = pitch ? cur.Pitch : 0;
        r.Yaw = (cur.Yaw + ease(delta(r.Yaw, cur.Yaw))) & 0xFFFF;
        r.Pitch = pitch ? (curPitch + ease(delta(r.Pitch, curPitch))) & 0xFFFF : (cur.Pitch + ease(delta(0, cur.Pitch))) & 0xFFFF;
    }
    SetActorRotation(pawn, FRotator{0, r.Yaw, 0});
    SetViewRotation(r);
}

// Collision-checked step (with small step-ups for stairs).
// 2026-12-23 (user: "they're stuck under the map"; 1-Medical 21:02:37 a tier-4 step went 360 uu to a waypoint at
// Z 7904 and the host ended at Z 7576 under the floor; the guest's leash followed it there). Every CHEAT move is
// checked 1.2 s later: below the target by over 150 uu, or still falling, means back to where it started.
struct TpCheck {
    bool on = false;
    FVector from{}, to{};
    float at = 0.f;
    const char* what = "";
} g_tpCheck;
// 2026-12-23 (2-Fisheries): a hard-stuck jump onto a ledge waypoint slid off, was reverted, and 60 s later the same jump
// was chosen again (a loop). Reverted landing spots are skipped by later jumps on this map.
std::vector<FVector> g_badJumps;
std::string g_badJumpsMap;
void NoteCheatMove(const FVector& from, const FVector& to, const char* what) {
    if (Dist(from, to) < 20.f) return;
    g_tpCheck = TpCheck{true, from, to, 0.f, what};
}
// Stress test (2026-12-24, players spread over a map): "!autopilot noteleport on" (logged) turns off every
// autopilot teleport (leash, unstuck steps and ghosts, hard-stuck and quest-stall jumps, follow jumps). Safety moves
// (out of the world, undoing a bad step) stay.
bool g_noTeleport = false;
bool ApMove(void* actor, const FVector& loc, bool noCheck) {
    if (g_noTeleport) {
        static float lastLog = -1e9f;
        if (g_now - lastLog > 10.f) {
            lastLog = g_now;
            Log("autopilot: teleport to %s refused (noteleport on)", V3(loc).c_str());
        }
        return false;
    }
    return MoveActorTo(actor, loc, noCheck);
}
bool StepMove(void* pawn, const FVector& from, const FVector& to) {
    bool ok = ApMove(pawn, to, false);
    if (!ok) ok = ApMove(pawn, Up(to, 24.f), false);
    if (!ok) ok = ApMove(pawn, Up(to, 48.f), false);
    if (ok) NoteCheatMove(from, to, "step");
    return ok;
}

// Input injection: the player controller's PlayerWalking/... ProcessMove(DeltaTime, newAccel, ...) is
// a script call on an actor, so the shared ProcessRemoteFunction hook sees it with its evaluated
// parameters; overwriting newAccel there is exactly "holding the forward key" (real walking physics,
// GroundSpeed, stairs, touches). The function differs per controller state, so every ProcessMove the
// controller resolves to is hooked as it shows up. Velocity writing is the fallback until it fires.
void* g_localPc = nullptr;
bool g_wantAccel = false;
FVector g_accel{};
float g_pmSeenAt = -1e9f;
int g_pmHits = 0;
std::map<void*, int> g_pmFuncs;  // hooked ProcessMove UFunction -> newAccel offset (-1 = unknown)

float g_runGs = 1.f;  // GroundSpeed multiplier written while steering (!autopilot runspeed)
// 2026-12-25 (coordinator: the guest's ~73 Arcadia leash teleports): a follower more than 350 uu behind the host on
// its trail walks 1.2x as fast until it is back within 250 uu (logged CHEAT once per catch-up), instead of a teleport.
float g_catchup = 1.f;
float g_steerLen = 0.f;     // distance to the point Steer aims at this frame
bool g_steerWalk = false;   // Steer saw PHYS_Walking this frame (speed only on the ground)
bool g_steerCrouch = false;
bool g_steerStairs = false;  // shift 13: near stairs / a ramp: 150 uu/s, no corner cutting
bool OnProcessMove(void* self, void* func, void* parms) {
    if (!g_on || self != g_localPc || !parms) return false;
    auto it = g_pmFuncs.find(func);
    if (it == g_pmFuncs.end() || it->second < 0) return false;
    g_pmSeenAt = g_now;
    if (!g_wantAccel) return false;
    if (Wr(U(parms) + it->second, g_accel)) ++g_pmHits;
    // Run speed (14:55, the user: a real key press made the bot run at full speed). Every frame
    // GamepadPlayerInput.PlayerInput sets Pawn.GroundSpeed = MovementSpeed * (default.GroundSpeed +
    // GroundSpeedBonus), with MovementSpeed 1.0 only while a move key gives aForward/aStrafe; with no
    // key it is the stick map at 0 input = 0.45. Our walking comes from newAccel, so the pawns walked at
    // 0.45 (~120 uu/s). ProcessMove runs after PlayerInput and before physics: set the key value here
    // (default GroundSpeed is 1.0 on ShockPlayer; 0.45 = 0.45 x 1.0 was read with no bonus).
    {
        static int offGs = -2, offBonus = -2;
        void* pawn = GetObjectProp(self, "Pawn");
        if (pawn) {
            if (offGs == -2) {
                offGs = FindPropertyOffset(pawn, "GroundSpeed");
                offBonus = FindPropertyOffset(pawn, "GroundSpeedBonus");
            }
            float bonus = 0.f;
            if (offBonus >= 0) Rd(U(pawn) + offBonus, bonus);
            if (!(bonus > -0.9f && bonus < 5.f)) bonus = 0.f;
            if (offGs >= 0) Wr(U(pawn) + offGs, g_runGs * g_catchup * (1.f + bonus));
        }
    }
    // Speed (the user: "the bots walk at crouch speed", ~121 uu/s against ~450 for a human): the move
    // axes stayed 0. A held MoveForward key gives aBaseY +1200 (DefUser.ini); the game's speed seems
    // to follow the axis, not newAccel. Hold the axis as the key does (scale: AutopilotMoveAxis).
    static int offBaseY = -2, offFwd = -2;
    if (offBaseY == -2) {
        offBaseY = FindPropertyOffset(self, "aBaseY");
        offFwd = FindPropertyOffset(self, "aForward");
    }
    const float axis = g_set.moveAxis;
    if (axis > 0.f) {
        if (offBaseY >= 0) Wr(U(self) + offBaseY, axis);
        if (offFwd >= 0) Wr(U(self) + offFwd, axis);
    }
    // Speed experiment (!autopilot velset <uu/s>): GroundSpeed, AccelRate, WalkingPct, CrouchedPct and the
    // class default all left the walk at ~125 uu/s (shift 7 measurements), so the cap is not in those
    // properties. Write the horizontal velocity here, before physics, to see whether physics keeps it.
    if (g_velSet > 0.f && g_steerWalk) {
        static int offVel = -2;
        void* pawn = GetObjectProp(self, "Pawn");
        if (pawn) {
            if (offVel == -2) offVel = FindPropertyOffset(pawn, "Velocity");
            const float al = sqrtf(g_accel.X * g_accel.X + g_accel.Y * g_accel.Y);
            if (offVel >= 0 && al > 1.f) {
                FVector v{};
                // Slow down near the point steered at (no overshoot / circling), half speed crouched,
                // never below the game's own ~125.
                float sp = std::min(g_velSet, std::max(125.f, g_steerLen * 2.5f));
                if (g_now < g_fleeRunUntil) sp = std::max(sp, std::min(450.f, std::max(125.f, g_steerLen * 2.5f)));  // user rule 22:14: run
                if (g_steerCrouch) sp = std::min(sp, 125.f);
                if (g_steerStairs) sp = std::min(sp, 150.f);
                if (Rd(U(pawn) + offVel, v)) {
                    v.X = g_accel.X / al * sp;
                    v.Y = g_accel.Y / al * sp;
                    Wr(U(pawn) + offVel, v);
                }
            }
        }
    }
    return false;
}

void HookProcessMove(const LocalPlayer& p) {
    g_localPc = p.controller;
    if (!EnsureScriptHook()) return;
    void* f = FindFunctionObject(p.controller, L"ProcessMove");
    if (!f || g_pmFuncs.count(f)) return;
    int off = FunctionParamOffset(p.controller, L"ProcessMove", "newAccel");
    if (off < 0) off = FunctionParamOffset(p.controller, L"ProcessMove", "NewAccel");
    g_pmFuncs[f] = off;
    if (off >= 0) HookScriptFunction(f, &OnProcessMove);
    Log("autopilot: input injection on %s.ProcessMove %p (newAccel at +%d)%s", ObjectPath(f).c_str(), f, off,
        off < 0 ? ": parameter not found, velocity steering only" : "");
}

// Horde spread metric (user: before/after): every 1 s, the distances between all players on this map; every 30 s and at a
// mode change: average pair distance and the share of pair samples within 200 uu.
void HordeSpreadMetric(const LocalPlayer& p) {
    PERF_SCOPE("ap.spread");
    static float at = -1e9f, logAt = -1e9f;
    static double sum = 0.0;
    static int pairs = 0, close = 0;
    if (g_now - at < 1.f) return;
    at = g_now;
    std::vector<FVector> pts{p.location};
    for (auto& [id, b] : PuppetBodies())
        if (b && FloatProp(b, "Health", 0.f) > 0.f) pts.push_back(ActorLoc(b));
    for (size_t i = 0; i < pts.size(); ++i)
        for (size_t j = i + 1; j < pts.size(); ++j) {
            const float d = Dist(pts[i], pts[j]);
            sum += d;
            ++pairs;
            if (d < 200.f) ++close;
        }
    if (g_now - logAt > 30.f && pairs) {
        logAt = g_now;
        Log("autopilot: horde spread: %u players, avg pair distance %.0f uu, pairs within 200 uu %.0f%% (%d samples)",
            static_cast<unsigned>(pts.size()), sum / pairs, 100.0 * close / pairs, pairs);
        sum = 0.0, pairs = close = 0;
    }
}
void Steer(const LocalPlayer& p, const FVector& to, float dt);
// PvP separation (user: "stacking on top of each other"): another pawn (player body, bot, Splicer) within 150 uu
// (2D, 120 uu in height): step straight away from it this frame. True when it steered.
bool SeparationStep(const LocalPlayer& p, float dt) {
    PERF_SCOPE("ap.sep");
    static float scanAt = -1.f;
    static FVector push{};
    static bool pushing = false;
    if (g_now - scanAt > 0.2f) {
        scanAt = g_now;
        pushing = false;
        float best = 1e12f;
        const bool horde = PvpModesHordeActive();
        for (auto& [d, a] : FindNearestActors("Pawn", p.location, 8)) {
            if (!a || a == p.pawn || GetBoolProp(a, "bDeleteMe") == 1 || FloatProp(a, "Health", 0.f) <= 0.f) continue;
            const FVector l = ActorLoc(a);
            const float dx = p.location.X - l.X, dy = p.location.Y - l.Y;
            // Horde: a teammate (player body) within 350 uu also pushes (both sides run this: symmetric).
            const float r = horde && PuppetOwnerOf(a) >= 0 ? 350.f : 150.f;
            if (fabsf(p.location.Z - l.Z) > 120.f || dx * dx + dy * dy >= r * r || dx * dx + dy * dy >= best) continue;
            best = dx * dx + dy * dy;
            const float len = (std::max)(1.f, sqrtf(best));
            push = FVector{p.location.X + dx / len * 250.f, p.location.Y + dy / len * 250.f, p.location.Z};
            pushing = true;
        }
        if (pushing) {
            static float said = -1e9f;
            if (g_now - said > 10.f) {
                said = g_now;
                Log("autopilot: PvP separation: another pawn within %.0f uu: stepping away", sqrtf(best));
            }
        }
    }
    if (pushing) Steer(p, push, dt);
    return pushing;
}
void Steer(const LocalPlayer& p, const FVector& to, float dt) {
    FVector d = Sub(to, p.location);
    d.Z = 0.f;
    const float len = Len2D(d);
    if (len < 1.f) return;
    const FVector dir = Mul(d, 1.f / len);
    // Look ahead ~250 uu along the path (corners are rounded instead of snapping at each waypoint).
    // Shift 13: not at stairs (the waypoint is 40+ uu above/below the pawn or the one before it, within 300 uu):
    // aim at the waypoint itself and slow to 150 uu/s, so the narrow entrance is not cut or overshot.
    FVector look = to;
    const bool onPath = !g_path.empty() && g_wp < g_path.size() && Dist2D(to, g_path[g_wp]) < 1.f;
    g_steerStairs = onPath && len < 300.f &&
                    (fabsf(to.Z - p.location.Z) > 40.f || (g_wp > 0 && fabsf(to.Z - g_path[g_wp - 1].Z) > 40.f) ||
                     (g_wp + 1 < g_path.size() && fabsf(g_path[g_wp + 1].Z - to.Z) > 40.f));
    if (onPath && !g_steerStairs) {
        float left = 250.f;
        FVector a = p.location;
        for (size_t i = g_wp; i < g_path.size(); ++i) {
            const float seg = Dist2D(a, g_path[i]);
            if (seg >= left) {
                look = Add(a, Mul(Sub(g_path[i], a), left / std::max(seg, 1.f)));
                break;
            }
            left -= seg;
            a = look = g_path[i];
        }
    }
    Face(p.pawn, p.location, look, false);
    float speed = FloatProp(p.pawn, "GroundSpeed", 450.f);
    if (!(speed > 100.f && speed < 2000.f)) speed = 450.f;
    if (g_crouchLeft > 0.f) speed *= 0.5f;
    if (g_steerStairs) speed = std::min(speed, 150.f);
    if (g_set.move == 1 || p.physics == kPhysFlying) {
        float step = speed * dt;
        if (step > len) step = len;
        if (step > 60.f) step = 60.f;
        StepMove(p.pawn, p.location, Add(p.location, Mul(dir, step)));
        return;
    }
    if (p.physics != kPhysWalking && p.physics != kPhysSwimming && p.physics != kPhysFalling) return;
    float accel = FloatProp(p.pawn, "AccelRate", 2048.f);
    if (!(accel > 1.f && accel < 100000.f)) accel = 2048.f;
    g_accel = Mul(dir, accel);
    g_wantAccel = true;
    g_steerLen = len;
    g_steerWalk = p.physics == kPhysWalking;
    g_steerCrouch = g_crouchLeft > 0.f || GetBoolProp(p.pawn, "bIsCrouched") == 1;
    if (g_now - g_pmSeenAt < 0.5f) {
        static bool said = false;
        if (!said) Log("autopilot: steering by input injection (ProcessMove newAccel)");
        said = true;
        return;  // the controller's own move code does the rest
    }
    {
        static bool said = false;
        if (!said) Log("autopilot: ProcessMove not seen; steering by writing Pawn.Velocity");
        said = true;
    }
    FVector v{};
    VecProp(p.pawn, "Velocity", v);
    const float air = p.physics == kPhysFalling ? 0.5f : 1.f;  // keep some air control without flinging
    v.X = dir.X * speed * air + v.X * (1.f - air);
    v.Y = dir.Y * speed * air + v.Y * (1.f - air);
    if (!SetVecProp(p.pawn, "Velocity", v)) Fail("vel", "Pawn.Velocity not writable: use AutopilotMove=step");
    SetVecProp(p.pawn, "Acceleration", g_accel);
}

// Moves along the remaining path in small collision-checked increments (each one a FarMoveActor, so
// trigger volumes along the way are passed through). Returns the distance covered.
void* GateNear(const FVector& at, float r);
void* DoorishNearSegment(const FVector& a, const FVector& b, float r, bool collisionChecked);
float StepAlongPath(const LocalPlayer& p, float total, bool noCheck) {
    FVector cur = p.location;
    float moved = 0.f;
    while (moved < total && g_wp < g_path.size()) {
        FVector goal = g_path[g_wp];
        goal.Z = goal.Z + 10.f;
        FVector d = Sub(goal, cur);
        const float len = Len(d);
        if (len < 30.f) {
            ++g_wp;
            continue;
        }
        // Shift 10: never over `total` (18:59:32 a tier-4 step logged 437 uu with 400 asked: the last 40-uu
        // step went past it), in path length or in displacement from the start.
        const float step = std::min(len < 40.f ? len : 40.f, total - moved);
        if (step < 1.f) break;
        const FVector next = Add(cur, Mul(d, step / len));
        if (Dist(next, p.location) > total) break;
        if (GateNear(next, 300.f) || DoorishNearSegment(cur, next, 300.f, false)) break;  // Shift 12: no CHEAT step near a door
        const bool ok = noCheck ? ApMove(p.pawn, next, true) : StepMove(p.pawn, cur, next);
        if (!ok) break;
        cur = ActorLoc(p.pawn);
        moved += step;
        if (Dist(cur, p.location) > total - 5.f) break;
    }
    return moved;
}

void StartGhost(const LocalPlayer& p) {
    if (g_noTeleport) return;
    // Shift 21 (coordinator): every ghost/teleport is logged as CHEAT, followers' tier-5 ghosts included.
    Log("autopilot: unstuck tier 5: CHEAT ghost through the blocker for 3 s (plain geometry: no closed door towards %s)",
        g_wp < g_path.size() ? V3(g_path[g_wp]).c_str() : "-");
    if (ExecConsole(L"ghost")) {
        g_ghosting = true;
        g_ghostLeft = 3.f;
        g_ghostBudget = 400.f;  // shift 9: the 400 uu cheat rule
        g_ghostMoved = 0.f;
        g_ghostFrom = p.location;
    } else {
        Fail("ghost", "console 'ghost' failed: tier skipped");
    }
    (void)p;
}
void EndGhost(void* pawn) {
    if (!g_ghosting) return;
    g_ghosting = false;
    g_ghostLeft = 0.f;
    bool flew = g_flying;
    g_flying = false;
    // PvP test 2026-12-22 (round 2, 09:51:19): the arena put the host on its match-start spawn while a tier-5 ghost
    // ran; 1 ms later the ghost ended "with no floor" and moved the host back to where the hop began, 160 uu from
    // another player's spawn (killed as the countdown ended). A ghost hop cannot leave its budget by 1000 uu: if the
    // pawn is that far away, the game or the arena moved it (spawn, respawn, load): leave it where it is.
    if (pawn && !flew && Dist(ActorLoc(pawn), g_ghostFrom) > g_ghostBudget + 1000.f) {
        Log("autopilot: ghost ended %.0f uu from where it began: moved by the game/arena meanwhile (spawn?), not moved back",
            Dist(ActorLoc(pawn), g_ghostFrom));
        g_ghostFrom = ActorLoc(pawn);  // no cheat distance is charged for it either
        flew = true;                   // skip the landing snap and the pit check
    }
    if (pawn && !flew) {
        FVector at = ActorLoc(pawn);
        // Land on the nearest nav point so walking resumes on a floor (not inside geometry).
        FVector ref = at;
        ref.Z = g_ghostFrom.Z;  // the floor the hop started on, not a node 200+ uu below
        // Shift 10 (19:06:02, 451 uu with a 400 budget): the landing snap counts against the budget: only a node
        // within 150 uu of here and inside the budget from where the ghost began; else stay put.
        for (int ni : NearestNodes(ref, 6, 150.f, 100.f)) {
            const FVector land = Up(g_nodes[ni].p, 30.f);
            if (Dist(land, g_ghostFrom) > g_ghostBudget - 20.f) continue;
            MoveActorTo(pawn, land, true);
            break;
        }
    }
    // Shift 10 (19:47:42): a tier-5 ghost ended over the core pit (no floor under it) and the host fell ~1,300 uu
    // into it. No floor within 250 uu below the end: back to where the ghost began.
    if (pawn && !flew) {
        const FVector here = ActorLoc(pawn);
        FVector below = here;
        below.Z -= 250.f;
        // Trace may be unusable this session (19:46 self-check NOT usable): a nav node within 300 uu and 250 uu
        // of height stands in for the floor.
        if (TraceClear(pawn, here, below) || NearestNodes(here, 1, 300.f, 250.f).empty()) {
            MoveActorTo(pawn, g_ghostFrom, true);
            Log("autopilot: CHEAT ghost ended at %s with no floor (trace or nav node) within 250 uu below: back to %s (no drop into a pit)", V3(here).c_str(),
                V3(g_ghostFrom).c_str());
        }
    }
    ExecConsole(L"walk");
    const FVector at = pawn ? ActorLoc(pawn) : FVector{};
    const float disp = Dist(at, g_ghostFrom);
    CheatSpent(disp);
    Log("autopilot: CHEAT ghost over, walking again at %s (%.0f uu from where it began, budget %.0f)%s", V3(at).c_str(), disp, g_ghostBudget,
        disp > 400.f ? " RULE WARNING: over the 400 uu cheat limit" : "");
}

// ---- interaction -------------------------------------------------------------------------------------
bool CanBeUsedNow(void* obj) {
    const int size = FunctionParmsSize(obj, L"CanBeUsedNow");
    const int oRet = FunctionParamOffset(obj, L"CanBeUsedNow", "ReturnValue");
    if (size <= 0 || size > 64 || oRet < 0) return true;  // unknown: try anyway
    uint8_t parms[64] = {};
    if (!CallFunction(obj, L"CanBeUsedNow", parms, sizeof(parms))) return true;
    return (parms[oRet] & 1) != 0;
}
// The metro switch opens "Select a destination", which stops level time. Used on purpose (quest arrow
// next to it), pick the destination the screen highlights; else close the screen.
float g_metroAt = -1.f;
// Called once level time has stopped after a metro switch use: the screen is up by then (it is
// shown by a level script, ActionShowBathysphereUI, a few seconds after the use; closing it after
// a fixed 3 s came too early in 2-Fisheries and the level stood still).
void HandleMetroScreen(const LocalPlayer& p) {
    if (g_metroAt < 0.f) return;
    // 2026-12-24 (pass 2, 1-Medical): the switch's script (ToFisheries) first runs CampaignGathererPrompt (a popup
    // that stops level time) and only then unlocks 2-Fisheries and shows the metro screen. Answered at that
    // first stop, the exec found no unlocked entry and travelled to 'None' (blocked). While a script that shows
    // the metro screen is still running, wait for the next stop.
    if (g_now - g_metroAt < 60.f)
        for (void* sc : FindObjectsOfClass("Script", "", 20000)) {
            if (!sc || GetBoolProp(sc, "bIsExecuting") != 1 || ObjectPath(sc).find(g_map) != 0) continue;
            for (void* act : ObjArray(sc, "Actions"))
                if (act && ClassName(act) == "ActionShowBathysphereUI") {
                    Log("autopilot: metro screen: %s ('%s') is still running (a prompt first): answering at the next stop",
                        ObjectName(sc).c_str(), FullNameProp(sc, "Label").c_str());
                    return;
                }
        }
    g_metroAt = -1.f;
    Target arrow;
    // Only the player leading (objective role); a follower's screen is closed, the host's travel
    // takes it along.
    // Shift 17: 4000 uu (6-Slums GoToBathysphere: arrow PathNode127 3,470 uu from BathysphereSwitch0).
    const bool travel = g_role == Role::Objective && (!ReadQuestArrow(p, arrow) || Dist(arrow.loc, p.location) < 4000.f);
    // SelectBathysphereDestination(name MapName): called without one it travelled to 'None' and
    // the game died. The destination is the next campaign map reached by metro from here.
    static const std::pair<const char*, const char*> kNext[] = {
        {"1-Medical", "2-Fisheries"}, {"3-Arcadia", "3-Market"}, {"3-Market", "3-Arcadia"},
        {"4-Recreation", "5-Hephaestus"}, {"6-Resi", "6-Slums"}, {"6-Slums", "7-Science"}};
    const char* dest = nullptr;
    for (auto& n : kNext)
        if (EqI(g_map, n.first)) dest = n.second;
    // 3-Arcadia leads on to 4-Recreation once the Lazarus Vector is circulated (UseMPR done). The
    // visit count alone failed after a restart in Arcadia (13:32: 3-Market chosen -> travel to 'None').
    bool lazarusDone = false;
    if (void* qm = GetObjectProp(p.pawn, "QuestManager"))
        for (void* top : ObjArray(qm, "TopLevelQuests"))
            if (EqI(ObjectName(top), "UseMPR") && GetBoolProp(top, "Completed") == 1) lazarusDone = true;
    if (travel && dest && EqI(g_map, "3-Arcadia") && (g_arcadiaVisits > 1 || lazarusDone)) dest = "4-Recreation";
    if (travel && dest) {
        // The exec with the map name, as the screen's SelectBathysphereDestination event does
        // ("SelectBathysphereDestination 2-Fisheries" -> ServerTravel('2-Fisheries#PlayerStart1?TRAVEL')).
        // Called through ProcessEvent with an FName or an index it travelled to 'None'.
        std::wstring cmd = L"SelectBathysphereDestination ";
        cmd.append(dest, dest + strlen(dest));
        const bool ok = ExecConsole(cmd.c_str());
        Log("autopilot: metro screen: SelectBathysphereDestination %s -> %d", dest, ok);
    } else {
        if (travel) Log("autopilot: metro screen: no known destination from %s", g_map.c_str());
        const bool a = ExecConsole(L"stopmovie bathysphere"), b = ExecConsole(L"unhidemovie hud");
        Log("autopilot: metro screen opened away from the quest arrow: closed (%d/%d)", a, b);
    }
}

// Shift 39 test aid ("!autopilot metro <map>", and a console/cmdfile "SelectBathysphereDestination <map>"): the exec
// looks <map> up in ShockPlayer.BathysphereManager's UnlockedDestinations, which the level script's
// UnlockBathysphereDestination fills (and sets BathysphereManager) just before ActionShowBathysphereUI. Typed without
// that screen, the manager was None or the entry locked, so it travelled to 'None' (blocked). Here the manager is
// fetched the way the script does (GetBathysphereManager('BioshockBathyspheres')); an unlocked entry then runs the
// game's own exec; a locked one travels to the entry's URL (MapName#StartLocationLabel?TRAVEL), logged CHEAT.
struct BathyEntry { std::string map, start; };
struct BathyRaw { FNameValue map[64], start[64]; int n = 0; int unlocked[64]; int un = 0; };
bool ReadBathyRaw(void* mgr, int dOff, int uOff, BathyRaw& r) {
    __try {
        const uintptr_t b = reinterpret_cast<uintptr_t>(mgr);
        const uint8_t* d = *reinterpret_cast<uint8_t* const*>(b + dOff);
        const int dn = *reinterpret_cast<const int*>(b + dOff + 4);
        constexpr int kStride = 28;  // BathysphereEntry: str Title (12), name MapName (8), name StartLocationLabel (8)
        for (int i = 0; d && i < dn && i < 64; ++i, ++r.n) {
            r.map[i] = *reinterpret_cast<const FNameValue*>(d + i * kStride + 12);
            r.start[i] = *reinterpret_cast<const FNameValue*>(d + i * kStride + 20);
        }
        const int* u = *reinterpret_cast<int* const*>(b + uOff);
        const int un = *reinterpret_cast<const int*>(b + uOff + 4);
        for (int i = 0; u && i < un && i < 64; ++i, ++r.un) r.unlocked[i] = u[i];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}
bool ReadBathyEntries(void* mgr, std::vector<BathyEntry>& all, std::vector<int>& unlocked) {
    const int dOff = FindPropertyOffset(mgr, "Destinations"), uOff = FindPropertyOffset(mgr, "UnlockedDestinations");
    if (dOff < 0 || uOff < 0) return false;
    static BathyRaw r;
    r = BathyRaw{};
    if (!ReadBathyRaw(mgr, dOff, uOff, r)) return false;
    for (int i = 0; i < r.n; ++i) all.push_back({NameEntryText(r.map[i]), NameEntryText(r.start[i])});
    unlocked.assign(r.unlocked, r.unlocked + r.un);
    return true;
}
void MetroTravel(const LocalPlayer& p, const char* dest) {
    if (!p.pawn || !dest || !*dest) return;
    void* mgr = GetObjectProp(p.pawn, "BathysphereManager");
    if (!mgr) {
        FNameValue n{};
        const int sz = FunctionParmsSize(p.pawn, L"GetBathysphereManager");
        if (LookupName(L"BioshockBathyspheres", n) && sz == 12) {
            uint8_t parms[12] = {};
            memcpy(parms, &n, sizeof(n));
            CallFunction(p.pawn, L"GetBathysphereManager", parms, sizeof(parms));
            memcpy(&mgr, parms + 8, sizeof(mgr));
            if (mgr) SetObjectProp(p.pawn, "BathysphereManager", mgr);
        }
        Log("autopilot: metro: BathysphereManager was None: GetBathysphereManager('BioshockBathyspheres') -> %s",
            mgr ? ObjectName(mgr).c_str() : "None");
    }
    std::vector<BathyEntry> all;
    std::vector<int> unlocked;
    if (!mgr || !ReadBathyEntries(mgr, all, unlocked)) {
        Log("autopilot: metro %s: no bathysphere manager here: not travelled", dest);
        return;
    }
    int idx = -1;
    std::string list;
    for (size_t i = 0; i < all.size(); ++i) {
        list += " " + all[i].map;
        if (EqI(all[i].map, dest)) idx = static_cast<int>(i);
    }
    if (idx < 0) {
        Log("autopilot: metro %s: no such destination (%d entries:%s): not travelled", dest, static_cast<int>(all.size()), list.c_str());
        return;
    }
    const bool open = std::find(unlocked.begin(), unlocked.end(), idx) != unlocked.end();
    if (open) {
        std::wstring cmd = L"SelectBathysphereDestination ";
        cmd.append(dest, dest + strlen(dest));
        const bool ok = ExecConsole(cmd.c_str());
        Log("autopilot: metro %s: unlocked (entry %d): the game's SelectBathysphereDestination -> %d", dest, idx, ok);
        return;
    }
    std::string url = all[idx].map;
    if (!all[idx].start.empty() && !EqI(all[idx].start, "None")) url += "#" + all[idx].start;
    url += "?TRAVEL";
    ExecConsole(L"stopmovie Bathysphere");
    const std::wstring cmd = L"servertravel " + std::wstring(url.begin(), url.end());
    const bool ok = ExecConsole(cmd.c_str());
    Log("autopilot: CHEAT metro %s (test aid): entry %d is not unlocked here (%d unlocked): servertravel %s -> %d", dest, idx,
        static_cast<int>(unlocked.size()), url.c_str(), ok);
}

// Keypad safes (KeypadContainer: 3-Arcadia LangfordSafe, quest FindMPRFormula). Using one opens a
// Flash keypad; the keypad sends MessageKeypadContainerUsed(Keycode, ContainerLabel) and a level
// script compares the code (an ActionIf BooleanStatement whose rhs is the code). The player learns the
// code from a note or a diary in the level; the autopilot reads it from that script and sends the
// same message the keypad sends (Allocate on the script's own filter object, so the class and
// outer match), so the level script runs exactly as after typing it (and is replicated as usual).
std::map<void*, std::string> g_keypadCode;   // keypad container -> its code
std::map<void*, void*> g_keypadFilter;       // keypad container -> a script filter of its class
bool SetPropTextAP(void* obj, const char* name, const std::string& value) {
    if (FunctionParmsSize(obj, L"SetPropertyText") != 24) return false;
    std::wstring n(name, name + strlen(name)), v(value.begin(), value.end());
    struct FStr { const wchar_t* d; int32_t num, max; };
    struct { FStr name, value; } parms{{n.c_str(), static_cast<int32_t>(n.size() + 1), static_cast<int32_t>(n.size() + 1)},
                                       {v.c_str(), static_cast<int32_t>(v.size() + 1), static_cast<int32_t>(v.size() + 1)}};
    return CallFunction(obj, L"SetPropertyText", &parms, sizeof(parms));
}
struct KeypadLoot { ActorRef safe; float since = 0.f, unlockedAt = -1.f; };
std::vector<KeypadLoot> g_keypadLoot;
std::set<void*> g_keypadLooted;
std::vector<void*> g_keypadOpenCand;  // opened safes not looted yet: walk there
void ScanDoorKeypads();
void ScanKeypads(const std::vector<void*>& all, void* level) {
    static std::string doorMap;
    if (doorMap != g_map) {
        doorMap = g_map;
        ScanDoorKeypads();
    }
    static void* lastLevel = nullptr;
    if (level != lastLevel) {
        lastLevel = level;
        g_keypadLoot.clear();
        g_keypadLooted.clear();
    }
    g_keypadCode.clear();
    g_keypadOpenCand.clear();
    g_keypadFilter.clear();
    std::map<std::string, std::pair<std::string, void*>> byLabel;  // container label -> code, filter
    for (void* f : FindObjectsOfClass("MessageKeypadContainerUsed", "", 256)) {
        const std::string label = Lower(FullNameProp(f, "ContainerLabel"));
        const std::string fpath = ObjectPath(f);
        const size_t dot = fpath.rfind('.');
        if (label.empty() || label == "none" || dot == std::string::npos) continue;
        const std::string script = fpath.substr(0, dot) + ".";
        if (fpath.find(g_map) != 0) continue;
        for (void* b : FindObjectsOfClass("BooleanStatement", "", 4000)) {
            const std::string bp = ObjectPath(b);
            if (bp.compare(0, script.size(), script) != 0) continue;
            const std::string rhs = StrProp(b, "rhs");
            if (rhs.size() < 3 || rhs.size() > 8 || rhs.find_first_not_of("0123456789") != std::string::npos) continue;
            byLabel[label] = {rhs, f};
            break;
        }
    }
    for (void* a : all) {
        if (ActorLevel(a) != level || !IsA(a, "KeypadContainer")) continue;
        auto it = byLabel.find(Lower(FullNameProp(a, "Label")));
        if (it == byLabel.end()) continue;
        if (GetBoolProp(a, "isUnlocked") == 1) {
            // Opened before (a reload after the code): loot it once if that has not happened here.
            if (!g_keypadLooted.count(a)) {
                bool queued = false;
                for (auto& k : g_keypadLoot) queued |= k.safe.a == a;
                if (!queued) g_keypadLoot.push_back({MakeRef(a), g_now, g_now - 5.f});
                g_keypadOpenCand.push_back(a);
            }
            continue;
        }
        g_keypadCode[a] = it->second.first;
        g_keypadFilter[a] = it->second.second;
        Fail("keypad:" + ObjectPath(a), "keypad %s ('%s') locked; code %s known from its level script", ObjectName(a).c_str(),
             FullNameProp(a, "Label").c_str(), it->second.first.c_str());
    }
}
// Door keypads (DoorKeypadControl, "ENTER CODE"; 3-Market closet 'ClosetKeypadControl'). The
// ComboLock screen sends the typed code through DoorKeypadControl.KeypadUsed; a level script
// (scriptMessageClass MessageDoorKeypadUsed) compares it with a BooleanStatement whose rhs is the
// code, and answers with ActionDoorKeypadUsed(DoorKeypadControlLabel, Success). The player knows the
// code from a note in the level; the autopilot reads it from that script and calls KeypadUsed with it.
// Without a known code a door keypad is never used: its screen stops level time and holds the player.
std::map<std::string, std::string> g_doorCodeByLabel;  // keypad label (lower) -> code
void ScanDoorKeypads() {
    g_doorCodeByLabel.clear();
    for (void* s : FindObjectsOfClass("Script", "", 8000)) {
        void* mc = GetObjectProp(s, "scriptMessageClass");
        if (!mc || ObjectName(mc) != "MessageDoorKeypadUsed" || ObjectPath(s).find(g_map) != 0) continue;
        std::string label;
        // Shift 15 (6-Resi FontaineKeypadScript): the ActionDoorKeypadUsed sits inside an ActionIf branch.
        std::function<void(const std::vector<void*>&, int)> findLabel = [&](const std::vector<void*>& acts, int depth) {
            for (void* act : acts) {
                if (!act || !label.empty()) continue;
                if (ClassName(act) == "ActionDoorKeypadUsed") label = Lower(FullNameProp(act, "DoorKeypadControlLabel"));
                else if (depth < 3 && IsA(act, "ActionIf"))
                    for (const char* arr : {"trueActions", "falseActions"}) findLabel(ObjArray(act, arr), depth + 1);
            }
        };
        findLabel(ObjArray(s, "Actions"), 0);
        if (label.empty() || label == "none") continue;
        const std::string prefix = ObjectPath(s) + ".";
        for (void* b : FindObjectsOfClass("BooleanStatement", "", 8000)) {
            if (ObjectPath(b).compare(0, prefix.size(), prefix) != 0) continue;
            const std::string rhs = StrProp(b, "rhs");
            if (rhs.size() < 3 || rhs.size() > 8 || rhs.find_first_not_of("0123456789") != std::string::npos) continue;
            g_doorCodeByLabel[label] = rhs;
            Log("autopilot: door keypad '%s': code %s known from its level script %s", label.c_str(), rhs.c_str(), ObjectName(s).c_str());
            break;
        }
    }
}
bool EnterDoorCode(void* keypad) {
    const auto it = g_doorCodeByLabel.find(Lower(FullNameProp(keypad, "Label")));
    const std::string params = DescribeParams(keypad, L"KeypadUsed");
    if (it == g_doorCodeByLabel.end()) {
        Log("autopilot: door keypad %s ('%s'): no code known; not using it (KeypadUsed:%s)", ObjectName(keypad).c_str(),
            FullNameProp(keypad, "Label").c_str(), params.c_str());
        return false;
    }
    // What the keypad screen does on 'SelectedValue' (DoorKeypadControl.OnMovieEvent): dispatchMessage(
    // MessageDoorKeypadUsed.Allocate(self).construct(Keycode, Label)). The level script checks the code and runs
    // ActionDoorKeypadUsed -> KeypadUsed(true) -> TheDoor.unlock(). (KeypadUsed itself takes only Success.)
    {
        void* proto = nullptr;
        int nObj = 0, psz = -1;
        for (void* m : FindObjectsOfClass("MessageDoorKeypadUsed", "", 16)) {
            ++nObj;
            const int z = FunctionParmsSize(m, L"Allocate");
            if (z >= 8 && z <= 0x40) {
                proto = m;
                psz = z;
                break;
            }
        }
        // 19:41: no MessageDoorKeypadUsed object exists (scripts listen by scriptMessageClass). Allocate is called
        // on the class (class<MessageDoorKeypadUsed>.Allocate): use the class default object (UClass Defaults image,
        // whose Class field at +0x30 is the class), as scaling.cpp reads class defaults.
        if (!proto)
            for (void* c : FindObjectsOfClass("Class", "MessageDoorKeypadUsed", 8)) {
                if (ObjectName(c) != "MessageDoorKeypadUsed") continue;
                for (int o = 0x34; o < 0x600 && !proto; o += 4) {
                    uintptr_t d = 0, dc = 0;
                    if (Rd(U(c) + o, d) && d && d != U(c) && Rd(d + 0x30, dc) && dc == U(c)) {
                        void* cdo = reinterpret_cast<void*>(d);
                        const int z = FunctionParmsSize(cdo, L"Allocate");
                        if (z >= 8 && z <= 0x40) {
                            proto = cdo;
                            psz = z;
                        }
                    }
                }
            }
        bool sent = false, allocOk = false, setK = false, setL = false;
        void* msg = nullptr;
        if (proto && FunctionParmsSize(keypad, L"dispatchMessage") == 4) {
            uint8_t parms[0x40] = {};
            *reinterpret_cast<void**>(parms + 0) = keypad;
            int ro = FunctionParamOffset(proto, L"Allocate", "ReturnValue");
            if (ro < 0) ro = psz - 4;
            if (psz == 0x20) ro = 0x1C;  // Object.Allocate(Context, Outer, n, Flags, Template) as containers.cpp
            allocOk = CallFunction(proto, L"Allocate", parms, static_cast<size_t>(psz));
            if (allocOk && ro >= 0 && ro + 4 <= psz) msg = *reinterpret_cast<void**>(parms + ro);
            if (msg && IsA(msg, "MessageDoorKeypadUsed")) {
                setK = SetPropTextAP(msg, "Keycode", it->second);
                setL = SetPropTextAP(msg, "DoorLabel", FullNameProp(keypad, "Label"));
                if (setK && setL) sent = CallFunction(keypad, L"dispatchMessage", &msg, sizeof(msg));
            }
        }
        Log("autopilot: door keypad %s ('%s'): typed code %s (MessageDoorKeypadUsed, as the keypad screen sends it) -> %d "
            "[%d msg objects, proto %s, Allocate parms %d ok %d, msg %s, Keycode %d DoorLabel %d, msg Keycode '%s' DoorLabel '%s']",
            ObjectName(keypad).c_str(), FullNameProp(keypad, "Label").c_str(), it->second.c_str(), sent, nObj,
            proto ? (ObjectName(proto) + "@" + ClassName(proto)).c_str() : "none", psz, allocOk, msg ? ClassName(msg).c_str() : "none", setK, setL,
            msg ? StrProp(msg, "Keycode").c_str() : "", msg ? FullNameProp(msg, "DoorLabel").c_str() : "");
        if (sent) return true;
    }
    const int size = FunctionParmsSize(keypad, L"KeypadUsed");
    int off = -1;
    for (const char* n : {"Code", "Keycode", "KeyCode", "EnteredCode", "Combination", "theCode", "InCode", "Number"})
        if ((off = FunctionParamOffset(keypad, L"KeypadUsed", n)) >= 0) break;
    if (off < 0 && size == 12) off = 0;  // one FString parameter
    bool ok = false;
    if (off >= 0 && size >= off + 12 && size <= 64) {
        std::wstring w(it->second.begin(), it->second.end());
        struct FStr { const wchar_t* d; int32_t num, max; } fs{w.c_str(), static_cast<int32_t>(w.size() + 1), static_cast<int32_t>(w.size() + 1)};
        uint8_t parms[64] = {};
        memcpy(parms + off, &fs, sizeof(fs));
        ok = CallFunction(keypad, L"KeypadUsed", parms, static_cast<size_t>(size));
    }
    Log("autopilot: door keypad %s ('%s'): entered code %s (from its level script) -> %d (KeypadUsed:%s)", ObjectName(keypad).c_str(),
        FullNameProp(keypad, "Label").c_str(), it->second.c_str(), ok, params.c_str());
    return ok;
}

bool EnterKeypadCode(void* keypad) {
    auto it = g_keypadCode.find(keypad);
    if (it == g_keypadCode.end()) return false;
    void* proto = g_keypadFilter[keypad];
    const std::string code = it->second;
    bool ok = false;
    if (proto && FunctionParmsSize(proto, L"Allocate") == 0x20 && FunctionParmsSize(keypad, L"dispatchMessage") == 4) {
        uint8_t parms[0x20] = {};
        *reinterpret_cast<void**>(parms + 0) = keypad;
        void* msg = nullptr;
        if (CallFunction(proto, L"Allocate", parms, sizeof(parms))) msg = *reinterpret_cast<void**>(parms + 0x1C);
        if (msg && IsA(msg, "MessageKeypadContainerUsed") && SetPropTextAP(msg, "Keycode", code) &&
            SetPropTextAP(msg, "ContainerLabel", FullNameProp(keypad, "Label")))
            ok = CallFunction(keypad, L"dispatchMessage", &msg, sizeof(msg));
    }
    Log("autopilot: keypad %s ('%s'): entered code %s (from its level script) -> %d, isUnlocked %d", ObjectName(keypad).c_str(),
        FullNameProp(keypad, "Label").c_str(), code.c_str(), ok, GetBoolProp(keypad, "isUnlocked"));
    g_keypadCode.erase(keypad);
    return ok;
}

// After the code: the safe opens (script animation, then KeypadUsed(true) sets isUnlocked); take
// what is in it the way the loot screen does (open, TakeAll, close), from up to 400 uu.
void KeypadLootTick(const LocalPlayer& p) {
    for (size_t i = 0; i < g_keypadLoot.size();) {
        KeypadLoot& k = g_keypadLoot[i];
        bool done = !k.safe.Valid() || g_now - k.since > 120.f;
        if (!done && GetBoolProp(k.safe.a, "isUnlocked") == 1) {
            if (k.unlockedAt < 0.f) k.unlockedAt = g_now;
            if (g_now - k.unlockedAt > 2.f && Dist(p.location, ActorLoc(k.safe.a)) < 400.f) {
                void* safe = k.safe.a;
                std::string how;
                LootNow(p, safe, how);
                Log("autopilot: keypad safe %s open: looted (%s)", ObjectName(safe).c_str(), how.c_str());
                g_storyActAt = g_now - 0.5f;
                g_keypadLooted.insert(safe);
                done = true;
            }
        }
        if (done) g_keypadLoot.erase(g_keypadLoot.begin() + i);
        else ++i;
    }
}

// Door-like usables (toggle on use, state not readable): our uses counted; odd = open (they start closed).
std::map<void*, int> g_doorishUses;
bool DoorishOpen(void* d) {
    auto it = g_doorishUses.find(d);
    return it != g_doorishUses.end() && (it->second & 1);
}
// 2026-12-23 (1-Welcome LoungeDoorControl): a door control that a level script watches for a state change
// (MessageReactiveActorAcquiredState: Shocked) does nothing on use; the player must hit it with Electro Bolt.
// The autopilot cannot aim plasmids, so after using such an actor it applies the plasmid's damage to it, and
// only with a plasmid the player really holds (PlasmidManager.AvailablePlasmids). Logged; no console cheat.
// 2026-12-23 (1-Welcome tunnel): the Electro Bolt fight starts only after the player has looked at the "scrape" view
// triggers (ScrapeA1..B2 count Global_WelcomeElectroIntroCount); the autopilot looks where it walks, so it never saw
// them, the fight never came, and the tunnel exit door (opened by a splicer after that fight) stayed locked. An
// enabled InPlayerViewTrigger that fires when seen (TriggerWhenNotSeen 0), within its distance (at most 2000 uu)
// and in line of sight, counts as looked at: TriggerMessage, as the engine calls it (story.cpp syncs it). Logged.
// Not-seen triggers (TriggerWhenNotSeen 1) are left to the engine.
void LookAtViewTriggers(const LocalPlayer& p) {
    static float at = -1e9f;
    if (!p.pawn || g_now - at < 0.5f) return;
    at = g_now;
    const FVector eye = EyeOf(p);
    for (void* t : FindObjectsOfClass("InPlayerViewTrigger", "", 400)) {
        if (ActorLevel(t) != ActorLevel(p.pawn) || GetBoolProp(t, "enabled") != 1 || GetBoolProp(t, "TriggerWhenNotSeen") == 1) continue;
        const FVector l = ActorLoc(t);
        const float reach = std::min(2000.f, FloatProp(t, "MinimumDistance", 1500.f) > 0.f ? FloatProp(t, "MinimumDistance", 1500.f) : 1500.f);
        const float d = Dist(eye, l);
        if (d > reach || !Visible(p.pawn, eye, l)) continue;
        const bool ok = CallFunction(t, L"TriggerMessage");
        SetBoolProp(t, "enabled", false);
        Log("autopilot: view trigger %s ('%s') in sight at %.0f uu: looked at it (TriggerMessage) -> %d", ObjectName(t).c_str(),
            FullNameProp(t, "Label").c_str(), d, ok);
    }
}
std::set<void*> g_stateWaiting;  // used without the plasmid it needs: pursued again once the player holds one
bool HoldsStatePlasmid(const LocalPlayer& p) {
    void* pm = p.pawn ? GetObjectProp(p.pawn, "PlasmidManager") : nullptr;
    if (pm)
        for (const std::string& h : NameArray(pm, "AvailablePlasmids"))
            if (HasI(h, "ElectricBolt") || HasI(h, "Incineration")) return true;
    return false;
}
void PlasmidStateUnlock(const LocalPlayer& p, void* obj) {
    if (!obj || !p.pawn || !IsA(obj, "ReactiveActor") || IsA(obj, "Pickup") || IsA(obj, "Pawn")) return;
    const std::string lab = Lower(FullNameProp(obj, "Label"));
    if (lab.empty() || lab == "none") return;
    std::string script;
    for (void* sc : FindObjectsOfClass("Script", "", 4000)) {
        if (!HasI(ObjectName(GetObjectProp(sc, "scriptMessageClass")), "AcquiredState")) continue;
        for (auto& l : SplitLabels(StrProp(sc, "TriggeredBy")))
            if (Lower(l) == lab) script = FullNameProp(sc, "Label");
        if (!script.empty()) break;
    }
    if (script.empty()) return;
    void* pm = GetObjectProp(p.pawn, "PlasmidManager");
    const std::vector<std::string> held = pm ? NameArray(pm, "AvailablePlasmids") : std::vector<std::string>{};
    static const struct { const char* family; const char* set; } kStates[] = {
        {"ElectricBolt", "ElectricBoltStimuliSet"}, {"Incineration", "IncinerationStimuliSet"}};
    for (const auto& st : kStates)
        for (const std::string& h : held)
            if (HasI(h, st.family)) {
                Log("autopilot: %s ('%s') waits for a state change (script %s): hit it with %s: %s", ObjectName(obj).c_str(), lab.c_str(),
                    script.c_str(), h.c_str(), DamageActor(p, obj, st.set, 1.f).c_str());
                g_stateWaiting.erase(obj);
                return;
            }
    Log("autopilot: %s ('%s') waits for a state change (script %s), but this player holds no Electro Bolt or Incinerate yet",
        ObjectName(obj).c_str(), lab.c_str(), script.c_str());
    g_stateWaiting.insert(obj);
}
void StartUse(void* obj, const char* why) {
    if (!obj || g_use.active) return;
    if (HasI(ClassName(obj), "ElevatorButton")) {
        static float dbgAt = -1e9f;
        if (g_now - dbgAt > 10.f) {
            dbgAt = g_now;
            Log("autopilot: StartUse diag: %s (%s) host %d role %d", ObjectName(obj).c_str(), why, IsHost(), static_cast<int>(g_role));
        }
    }
    if (HasI(ClassName(obj), "Door") && !IsA(obj, "ShockDoor")) {
        // 18:40:23: tier 6 used Hyd_WoodenCrawlSpaceDoor1 again 14 s after opening it, which toggles it shut.
        if (DoorishOpen(obj) && strcmp(why, "unstuck") == 0) {
            Log("autopilot: not using %s (%s): open (%d uses), a use would close it", ObjectName(obj).c_str(), why, g_doorishUses[obj]);
            return;
        }
        ++g_doorishUses[obj];
        Log("autopilot: door-like %s use #%d: now %s", ObjectName(obj).c_str(), g_doorishUses[obj], DoorishOpen(obj) ? "open" : "closed");
    }
    if (IsA(obj, "DoorKeypadControl")) {  // never open its screen; enter the known code or leave it
        g_used.insert(obj);
        if (g_role == Role::Objective) EnterDoorCode(obj);
        g_storyActAt = g_now;
        return;
    }
    if (HasI(ClassName(obj), "BathysphereSwitch")) g_metroAt = g_now;
    // The ride button inside a lift (ElevatorButton, not the call buttons): the host waits until every
    // player in this level is in the car with it (within 220 uu of the button), at most 60 s; the
    // follower walks in after it. 14:37: the guest stood outside while the host fought the doors.
    if (IsHost() && g_role == Role::Objective && HasI(ClassName(obj), "ElevatorButton") && !HasI(ClassName(obj), "Call")) {
        static std::map<void*, float> waitSince;
        if (!waitSince.count(obj)) waitSince[obj] = g_now;
        std::string out;
        for (const PlayerState& r : RemotePlayers())
            if (r.map == g_map && Dist(r.location, ActorLoc(obj)) > 220.f)
                out += (out.empty() ? "" : ", ") + r.name + " " + std::to_string(static_cast<int>(Dist(r.location, ActorLoc(obj)))) + " uu";
        {
            static float dbgAt = -1e9f;
            if (g_now - dbgAt > 10.f) {
                dbgAt = g_now;
                Log("autopilot: lift gate diag: %s out '%s' waited %.1f s role %d", ObjectName(obj).c_str(), out.c_str(), g_now - waitSince[obj],
                    static_cast<int>(g_role));
            }
        }
        if (!out.empty() && g_now - waitSince[obj] < 60.f) {
            Fail("liftwait:" + ObjectName(obj), "lift %s: waiting for %s to board before the ride", ObjectName(obj).c_str(), out.c_str());
            g_storyActAt = g_now;  // hold still in the car
            return;
        }
        if (!out.empty()) Log("autopilot: lift %s: riding after 60 s without %s (follow teleport brings them)", ObjectName(obj).c_str(), out.c_str());
        waitSince.erase(obj);
    }
    g_use.obj = MakeRef(obj);
    g_use.t = 0.f;
    g_use.active = true;
    g_use.why = why;
}
void UseStep(const LocalPlayer& p, float dt) {
    g_use.t += dt;
    if (!g_use.obj.Valid()) {
        Fail("useinvalid:" + g_use.why, "use (%s) dropped: its object is no longer valid (deleted or class changed)", g_use.why.c_str());
        g_use.active = false;
        return;
    }
    void* obj = g_use.obj.a;
    if (g_use.t > 3.f) {  // diagnostic (2026-12-24 lift ride): a use that never completes
        Fail("usestall:" + ObjectName(obj), "use of %s (%s) still pending after 3 s at %.0f uu (focus %s)", ObjectName(obj).c_str(),
             g_use.why.c_str(), Dist(p.location, ActorLoc(obj)), ObjectName(GetObjectProp(p.controller, "CurrentUseFocus")).c_str());
    }
    if (Dist(p.location, ActorLoc(obj)) > g_set.useRadius + 150.f) {  // moved away meanwhile (a follow teleport)
        Log("autopilot: use of %s dropped: now %.0f uu away", ObjectName(obj).c_str(), Dist(p.location, ActorLoc(obj)));
        g_use.active = false;
        return;
    }
    const FVector eye = Up(p.location, FloatProp(p.pawn, "EyeHeight", 60.f));
    Face(p.pawn, eye, ActorLoc(obj), true);
    if (g_use.t < 0.25f) return;
    if (AutoCombatAtlasSafe() && IsA(obj, "Atlas")) {  // Shift 39 test aid: Fontaine is never drained
        Log("autopilot: use of %s refused: atlassafe is on", ObjectName(obj).c_str());
        g_used.insert(obj);
        g_use.active = false;
        return;
    }
    if (g_keypadCode.count(obj)) {
        const bool ok = g_role == Role::Objective && EnterKeypadCode(obj);
        g_used.insert(obj);
        if (ok) {
            g_settle = 6.f;
            g_storyActAt = g_now - 0.5f;
            g_keypadLoot.push_back({MakeRef(obj), g_now, -1.f});
        }
        g_use.active = false;
        return;
    }
    if (std::find(g_keypadOpenCand.begin(), g_keypadOpenCand.end(), obj) != g_keypadOpenCand.end()) {
        g_used.insert(obj);  // an opened safe: KeypadLootTick takes its contents (no loot screen left open)
        g_use.active = false;
        return;
    }
    void* focus = GetObjectProp(p.controller, "CurrentUseFocus");
    const char* how = nullptr;
    bool ok = false;
    if (focus == obj) {
        how = "Use()";
        ok = CallFunction(p.controller, L"Use");
    } else if (g_use.t >= 0.8f) {
        if (!CanBeUsedNow(obj)) {
            how = "skipped (CanBeUsedNow=false)";
        } else {
            how = "DispatchOnUsedEvents";
            ok = CallFunction(p.controller, L"DispatchOnUsedEvents", &obj, sizeof(obj));
        }
    }
    if (!how) return;
    if (ok || ++g_useFails[obj] >= 6) g_used.insert(obj);
    if (!ok) g_useFailAt[obj] = g_now;
    ++g_uses;
    if (ok && g_role == Role::Objective && (IsStoryItem(obj) || g_use.why == "explore" || g_use.why == "gps" || g_use.why == "quest"))
        g_settle = 3.f;
    if (ok) g_storyActAt = g_now - 0.5f;
    Log("autopilot: use %s (%s) at %.0f uu [%s] via %s -> %d", ObjectPath(obj).c_str(), ClassName(obj).c_str(),
        Dist(p.location, ActorLoc(obj)), g_use.why.c_str(), how, ok);
    if (g_role == Role::Objective) PlasmidStateUnlock(p, obj);
    // Shift 20: the Fontaine drain lasts Atlas.AdamDrainDuration (4 s) with the needle in him; moving or drawing a
    // gun breaks it off. Hold still and hold fire for it (+ margin).
    if (ok && IsA(obj, "Atlas")) {
        const float hold = FloatProp(obj, "AdamDrainDuration", 4.f) + 4.f;
        g_drainHoldUntil = g_now + hold;
        AutoCombatDrainHold(hold);
    }
    g_use.active = false;
}
// Nearest usable within `radius` (unused ones only unless `any`).
void* NearbyUsable(const LocalPlayer& p, float radius, bool any) {
    // Shift 13: Scan walks every object (100-150 ms HITCH lines every 15-20 s); a follower only needs usables
    // by the way: every 60 s.
    if (g_now - g_scanAt > (g_role == Role::Follow ? 60.f : 15.f)) Scan(p);
    void* best = nullptr;
    float bestD = radius;
    for (auto& r : g_usables) {
        if (!r.Valid() || (!any && g_used.count(r.a))) continue;
        const FVector l = ActorLoc(r.a);
        if (fabsf(l.Z - p.location.Z) > 140.f) continue;
        const float d = Dist(l, p.location);
        if (d >= bestD) continue;
        if (!g_set.usePickups && IsA(r.a, "Pickup") && !IsStoryItem(r.a)) continue;
        if (IsA(r.a, "Pickup") && !IsStoryItem(r.a) && IsAlcohol(r.a)) continue;
        if (g_useFailAt.count(r.a) && g_now - g_useFailAt[r.a] < 20.f) continue;
        // In passing only pickups and story usables (not every sink, toilet and radio on the way).
        if (!any && !IsA(r.a, "Pickup") && !g_storyUsable.count(r.a)) continue;
        if (GetBoolProp(r.a, "bHidden") == 1) continue;
        // Next to a quest arrow: not the prop that refuses use (3-Arcadia MachineProgressBar) when
        // the device beside it (MistingMachine) takes it.
        if (any && !CanBeUsedNow(r.a)) continue;
        if (LeadsBack(r.a)) continue;
        // Exits (metro switches, transition bulkheads) are never used in passing: only as the chosen
        // target, or next to a reached quest arrow. A follower never takes one: the leader's travel
        // takes everyone.
        if ((!any || g_role == Role::Follow) && (g_exitObjs.count(r.a) || TransitionClass(r.a))) continue;
        bestD = d;
        best = r.a;
    }
    return best;
}

// ---- survival --------------------------------------------------------------------------------------
// AI pawns (not players, not remote player bodies) alive within r of c.
std::vector<void*> HostilesNear(const LocalPlayer& p, const FVector& c, float r) {
    std::vector<void*> out;
    for (void* a : FindObjectsOfClass("Pawn", "", 100000)) {
        if (a == p.pawn || ActorLevel(a) != ActorLevel(p.pawn) || IsA(a, "ShockPlayer") || PuppetOwnerOf(a) >= 0) continue;
        if (GetBoolProp(a, "bDeleteMe") == 1 || FloatProp(a, "Health", 0.f) <= 0.f || Dist(ActorLoc(a), c) > r) continue;
        if (AutoCombatAtlasSafe() && IsA(a, "Atlas")) continue;  // atlassafe: never a stall kill (his death ends the game)
        out.push_back(a);
    }
    return out;
}

// A quest that has not moved for 3 minutes ("Get the key from Steinman"): the autopilot does not
// fight, so it kills the AI within 3000 uu of the quest arrow (host only: the host runs the enemies
// and their deaths reach the other players).
float g_questKillAt = -1e9f;  // g_questSince is declared above PickExplore
bool g_stallKillsOff = false;  // `!autopilot stallkills off` (test aid: staged fights against a spawned enemy)
// 2026-12-23 (1-Medical DormantBot: BotDoorsScript opens the security-bot hatch on MessagePlayerFinishedHacking from
// 'DormantBot'; the autopilot does not play the hacking minigame and sat at the hatch). Host, quest unchanged 60 s: an
// enabled script waiting for MessagePlayerFinishedHacking whose hackable is within 1500 uu is completed. The object is
// hacked through its own success function (OnHackSucceeded(pawn), Hack, SetHacked; synced as world event "hacked"),
// then the script runs with that message (StoryFireScript; broadcast like any host run). Logged CHEAT; the game's
// "hack successful" card is closed.
float g_controlBackAt = -1e9f;  // last "control is back" (a scripted scene ended)
// Post-teleport landing check (above) and out-of-world detector: falling for over 3 s, or below the zone's KillZ, or
// over 150 uu under the last good spot with no nav node within 300 uu / 120 uu of height, snaps back to the last good
// spot (walking, a nav node near, updated every second). Logged CHEAT.
void WorldSafety(const LocalPlayer& p) {
    if (!p.pawn) return;
    // 2026-12-25 (1-Welcome, guest-led): the Electro Bolt overdose ends with the player dropped off the gallery; the
    // fall right after control came back was taken for "out of the world" and the objective guest was put back upstairs,
    // stuck there. No falling rescue for 12 s after a scripted scene gives control back.
    static FVector lastGood{};
    static bool haveGood = false;
    static std::string goodMap;
    static float goodAt = -1e9f, fallSince = -1.f;
    if (goodMap != g_map) haveGood = false, goodMap = g_map, fallSince = -1.f, g_tpCheck.on = false;
    if (g_now - g_controlBackAt < 2.f) haveGood = false;  // the scene moved us: learn the good spot again
    if (g_tpCheck.on) {
        if (g_tpCheck.at == 0.f) g_tpCheck.at = g_now;
        if (g_now - g_tpCheck.at > 1.2f) {
            g_tpCheck.on = false;
            const FVector here = p.location;
            // 2026-12-23 (2-Fisheries): a ledge jump that slid down to a walkable floor nearer the goal is progress,
            // not a bad landing (the revert put the host back in the dead end twice).
            const bool closer = p.physics == kPhysWalking && g_target.kind != TKind::None &&
                                Dist(here, g_target.loc) < Dist(g_tpCheck.from, g_target.loc) - 300.f;
            if (closer && here.Z < g_tpCheck.to.Z - 150.f)
                Log("autopilot: %s landed %.0f uu under the target but walking and %.0f uu nearer %s: kept", g_tpCheck.what,
                    g_tpCheck.to.Z - here.Z, Dist(g_tpCheck.from, g_target.loc) - Dist(here, g_target.loc), g_target.name.c_str());
            else if (here.Z < g_tpCheck.to.Z - 150.f || (p.physics == kPhysFalling && here.Z < g_tpCheck.to.Z - 60.f)) {
                MoveActorTo(p.pawn, g_tpCheck.from, true);
                if (g_badJumpsMap != g_map) g_badJumps.clear(), g_badJumpsMap = g_map;
                g_badJumps.push_back(g_tpCheck.to);
                Log("autopilot: CHEAT %s landed badly: target %s, now %s (physics %d): back to %s", g_tpCheck.what, V3(g_tpCheck.to).c_str(),
                    V3(here).c_str(), p.physics, V3(g_tpCheck.from).c_str());
                return;
            }
        }
    }
    if (p.physics == kPhysFalling) {
        if (fallSince < 0.f) fallSince = g_now;
    } else {
        fallSince = -1.f;
    }
    float killZ = -1e9f;
    {
        void* zi = nullptr;
        const int off = FindPropertyOffset(p.pawn, "Region");
        if (off >= 0) zi = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(p.pawn) + off);  // PointRegion.Zone
        if (zi && IsA(zi, "ZoneInfo")) killZ = FloatProp(zi, "KillZ", -1e9f);
    }
    // 2026-12-26 (0-Lighthouse, guest-led New Game): the stairs down to the bathysphere have no nav node, so the objective
    // guest walking the route file down was "under the floor" and put back at the water start. A hand-placed route
    // waypoint near the player counts as a known floor too.
    const bool nodeNear = !NearestNodes(p.location, 1, 300.f, 120.f).empty() || NearRoutePoint(p.location);
    const bool falling3 = fallSince >= 0.f && g_now - fallSince > 3.f && g_now - g_controlBackAt > 12.f;
    const bool belowKill = killZ > -1e8f && p.location.Z < killZ + 50.f;
    // 2026-12-25 (6-Resi 06:28 and 6-Slums 07:02, pass 2): a lift car going down passes 3,000 uu of shaft with no nav
    // node, so the rider "sank" and was put back at the top mid-ride, twice per map. Standing on a mover is never sunk.
    void* base = GetObjectProp(p.pawn, "Base");
    const bool onMover = base && (IsA(base, "Mover") || HasI(ClassName(base), "Mover"));
    const bool sunk = haveGood && !onMover && p.physics == kPhysWalking && !nodeNear && p.location.Z < lastGood.Z - 150.f &&
                      g_now - goodAt > 3.f;
    if (haveGood && (falling3 || belowKill || sunk)) {
        static float sunkSince = -1.f;
        if (sunk && !falling3 && !belowKill) {
            if (sunkSince < 0.f) sunkSince = g_now;
            if (g_now - sunkSince < 4.f) return;
        }
        sunkSince = -1.f;
        // 2026-12-26 (3-Market, after a test goto into a ledge): the last good spot was itself the spot the player kept
        // falling from, so it was put back there every 3 s for over a minute. A second rescue to the same spot within 15 s
        // goes to the nearest nav node instead.
        static FVector lastTo{};
        static float lastToAt = -100.f;
        FVector to = lastGood;
        if (g_now - lastToAt < 15.f && Dist(lastTo, lastGood) < 50.f) {
            const std::vector<int> n = NearestNodes(lastGood, 1, 2500.f, 400.f);
            if (!n.empty()) {
                to = Up(g_nodes[n[0]].p, 20.f);
                lastGood = to;
                Log("autopilot: the last good spot failed twice: the nearest nav node %s instead", V3(to).c_str());
            }
        }
        lastTo = to;
        lastToAt = g_now;
        MoveActorTo(p.pawn, to, true);
        Log("autopilot: CHEAT out of the world (%s) at %s: back to the last good spot %s", falling3 ? "falling over 3 s"
                                                                                           : belowKill ? "below KillZ"
                                                                                                       : "under the floor, no nav node near",
            V3(p.location).c_str(), V3(lastGood).c_str());
        fallSince = -1.f;
        return;
    }
    if (p.physics == kPhysWalking && nodeNear && g_now - goodAt > 1.f) {
        lastGood = p.location;
        haveGood = true;
        goodAt = g_now;
    }
}

bool HasIceWord(const std::string& t);
// 2026-12-24: the photo-handler fallback fired 4-Recreation IronyScript (ActionAwardAchievement 'Irony') and so may have
// unlocked a real Steam achievement. A cheat never runs a script that awards an achievement (directly or through a script
// it calls by label is not followed: the direct actions are checked).
bool CheatFireScript(void* sc, const char* msgClass, const std::vector<std::pair<std::string, std::string>>& props) {
    for (void* act : ObjArray(sc, "Actions"))
        if (HasI(ClassName(act), "Achievement")) {
            Log("autopilot: CHEAT refused: %s ('%s') has %s (would award a real achievement)", ObjectName(sc).c_str(),
                FullNameProp(sc, "Label").c_str(), ClassName(act).c_str());
            return false;
        }
    return StoryFireScript(sc, msgClass, props);
}
// 2026-12-24 (3-Market GatherChloroUpdateA "Obtain 7 Chlorophyll Solution.", 4/7 for 6+ min, no chlorophyll loaded in the
// Market, the host fixed on a crawl-space door). Host, an "Obtain N <item>" quest unchanged for 240 s with no holder of
// that item loaded (480 s if there are holders): one item of the class the quest's received-inventory script waits for
// is given through GiveItemClass every 60 s (the game's own inventory message runs the scripts; synced). Logged CHEAT.
void ItemQuestGive(const LocalPlayer& p) {
    static float lastAt = -1e9f;
    if (!IsHost() || !p.pawn || g_now - lastAt < 60.f) return;
    const QuestInfo q = ReadQuest(p);
    int n = 0;
    char noun[64] = {};
    if (q.id.empty() || sscanf_s(q.title.c_str(), "Obtain %d %63[A-Za-z]", &n, noun, (unsigned)sizeof(noun)) != 2 || !noun[0]) return;
    void* cls = nullptr;
    std::string script;
    for (void* sc : FindObjectsOfClass("Script", "", 8000)) {
        if (ObjectPath(sc).find(g_map) != 0 || GetBoolProp(sc, "enabled") != 1) continue;
        void* f = GetObjectProp(sc, "messageFilter");
        if (!f || !IsA(f, "MessageReceivedInventory")) continue;
        void* c = GetObjectProp(f, "ActualClass");
        if (c && HasI(ObjectName(c), noun)) {
            cls = c;
            script = ObjectName(sc) + " '" + FullNameProp(sc, "Label") + "'";
            break;
        }
    }
    if (!cls || FunctionParmsSize(p.pawn, L"GiveItemClass") != 8) return;
    // The clock restarts on a new quest and on every item gained (the quest counts up while items are found).
    static std::string seenKey;
    static int seenHave = -1;
    static float since = 0.f;
    const auto inv = PlayerInventoryCounts(p.pawn);
    auto iv = inv.find(cls);
    const int have = iv == inv.end() ? 0 : iv->second;
    const std::string key = g_map + "|" + q.id;
    if (key != seenKey || (have > seenHave && g_now - lastAt > 10.f)) seenKey = key, seenHave = have, since = g_now;  // not our own give
    seenHave = have;
    const float stalled = g_now - since;
    if (stalled < 240.f) return;
    int holders = 0;
    for (auto& h : g_storyHolders)
        if (h.cls == cls && h.a.Valid()) ++holders;
    if (holders && stalled < 480.f) return;
    lastAt = g_now;
    uint8_t gp[8] = {};
    const int32_t one = 1;
    memcpy(gp, &one, 4);
    memcpy(gp + 4, &cls, 4);
    const bool ok = CallFunction(p.pawn, L"GiveItemClass", gp, sizeof(gp));
    Log("autopilot: CHEAT PARITY GAP: quest '%s' (\"%s\") unchanged %.0f s, %d holder(s) of %s loaded: gave 1 via GiveItemClass for %s -> %d",
        q.id.c_str(), q.title.c_str(), stalled, holders, ObjectName(cls).c_str(), script.c_str(), ok);
}
void HackGatedScripts(const LocalPlayer& p) {
    // 25 s (was 60 s): at 1-Medical the bot hatch cheat and a 63 s hard-stuck teleport both fired at the hatch;
    // opening the hatch first makes the teleport unneeded
    if (!IsHost() || g_now - g_questSince < 25.f) return;
    static float at = -1e9f;
    if (g_now - at < 5.f) return;
    at = g_now;
    static std::set<void*> done;
    static std::string doneMap;
    if (doneMap != g_map) done.clear(), doneMap = g_map;
    for (void* s : FindObjectsOfClass("Script", "", 20000)) {
        if (!s || done.count(s) || ObjectPath(s).find(g_map) != 0 || GetBoolProp(s, "enabled") != 1) continue;
        void* f = GetObjectProp(s, "messageFilter");
        void* mc = GetObjectProp(s, "scriptMessageClass");
        const bool hackMsg = (f && IsA(f, "MessagePlayerFinishedHacking")) || (mc && EqI(ObjectName(mc), "MessagePlayerFinishedHacking"));
        if (!hackMsg) continue;
        const std::string by = StrProp(s, "TriggeredBy");
        if (by.empty()) continue;
        const bool early = g_now - g_questSince < 60.f;
        {
            // only a script that opens or unlocks a door (the bot hatch), not side hacks (21:05:
            // TrainingHackTurretDisable, HackedTurretPatrollerSpawn; 21:40 2-Fisheries turret ambush)
            bool opens = false;
            for (void* act : ObjArray(s, "Actions"))
                if (act && (ClassName(act) == "ActionUnlockDoor" || ClassName(act) == "ActionOpenDoor" ||
                            HasI(GetNameProp(act, "Target"), "Door") || HasI(GetNameProp(act, "TargetLabel"), "Door")))
                    opens = true;  // BotDoorsScript: ControlScriptedSequence + DestroyActor 'Door_DoorOnBot'
            if (!opens) continue;
        }
        void* obj = nullptr;
        float bd = early ? 600.f : 1500.f;  // before 60 s only a hackable right beside the player
        for (void* a : FindObjectsOfClass("Actor", "", 200000))
            if (a && ActorLevel(a) == ActorLevel(p.pawn) && EqI(FullNameProp(a, "Label"), by) && Dist(ActorLoc(a), p.location) < bd)
                bd = Dist(ActorLoc(a), p.location), obj = a;
        if (!obj) continue;
        {
            // and only by the player (800 uu) or the route still to walk (600 uu): not a side stash door
            bool onWay = bd < 800.f;
            for (size_t i = g_wp; !onWay && i < g_path.size(); ++i) onWay = Dist(ActorLoc(obj), g_path[i]) < 600.f;
            if (!onWay) continue;
        }
        done.insert(s);
        bool hacked = false;
        uint8_t parms[64] = {};
        memcpy(parms, &p.pawn, sizeof(void*));
        parms[4] = 1;
        for (const wchar_t* fn : {L"OnHackSucceeded", L"Hack", L"SetHacked"}) {
            const int sz = FunctionParmsSize(obj, fn);
            if (sz < 0 || sz > 64) continue;
            if ((hacked = CallFunction(obj, fn, parms, sizeof(parms)))) {
                Log("autopilot: CHEAT hack-gated script %s ('%s'): hacked %s ('%s', %.0f uu) with %ls", ObjectName(s).c_str(),
                    FullNameProp(s, "Label").c_str(), ObjectName(obj).c_str(), by.c_str(), bd, fn);
                break;
            }
        }
        ExecConsole(L"stopmovie warning");
        ExecConsole(L"ForceUnpause");
        const bool ok = CheatFireScript(s, "MessagePlayerFinishedHacking", {{"ActorLabel", by}, {"actorClass", ClassName(obj)}});
        Log("autopilot: CHEAT hack-gated script %s ('%s') run with MessagePlayerFinishedHacking from '%s' (hacked %d) -> %d",
            ObjectName(s).c_str(), FullNameProp(s, "Label").c_str(), by.c_str(), hacked, ok);
        return;
    }
}
void QuestStallKill(const LocalPlayer& p) {
    if (g_stallKillsOff) return;
    if (g_role != Role::Objective || !IsHost()) return;
    const QuestInfo q = ReadQuest(p);
    static std::string seenMap;
    if (q.id != g_questSeen || seenMap != g_map) {  // a new level restarts the clock too
        g_questSeen = q.id;
        seenMap = g_map;
        g_questSince = g_now;
        return;
    }
    // Shift 17 (coordinator): a quest made of parts (7-Science BecomeAProtector: GetHelmet, GetBodysuit, GetBoots..):
    // log which are done and which are missing, on every change.
    {
        static std::string last;
        static float at = -1e9f;
        if (g_now - at > 5.f) {
            at = g_now;
            void* qm = GetObjectProp(p.pawn, "QuestManager");
            void* aq = qm ? GetObjectProp(qm, "ActiveQuest") : nullptr;
            std::string done, missing;
            for (void* c : ObjArray(aq, "Children")) {
                if (GetBoolProp(c, "Hidden") == 1 && GetBoolProp(c, "Completed") != 1) continue;
                std::string& s = GetBoolProp(c, "Completed") == 1 ? done : missing;
                s += (s.empty() ? "" : ", ") + ObjectName(c);
            }
            const std::string line = done + "|" + missing;
            if (aq && (!done.empty() || !missing.empty()) && line != last) {
                last = line;
                Log("autopilot: quest parts of '%s': done %s, missing %s", ObjectName(aq).c_str(), done.empty() ? "-" : done.c_str(),
                    missing.empty() ? "-" : missing.c_str());
            }
        }
    }
    // A defend quest ("Hold off Ryan's forces.": waves until SiegeVictory unlocks OfficeTunnelDoor)
    // ends only when its attackers die: with notarget they never fight, so clear them sooner.
    const bool defend = QuestIsDefend(q);
    // With autopilot combat the players fight the attackers themselves first.
    const float defendWait = AutoCombatEnabled() ? 150.f : 30.f;
    // With combat on, 300 s (the players fight first), and only enemies combat is not damaging.
    const float stallWait = AutoCombatEnabled() ? 300.f : 180.f;
    // 2026-12-24: the story-blocker and photo fallbacks below run after 110 s (unstick within about 2 minutes; the
    // 1-Medical debris gate waited 307 s), the kills after them keep stallWait
    const float earlyWait = defend ? defendWait : (std::min)(stallWait, 110.f);
    if (q.id.empty() || g_now - g_questSince < earlyWait || g_now - g_questKillAt < (defend ? 6.f : 20.f)) return;
    // A loot hunt ("Obtain 7 Chlorophyll Solution.") that still has loot to search is not stuck:
    // killing everything around (Big Daddies, cameras) every 20 s is no help there.
    if (QuestWantsLoot(q) && g_target.key.rfind("loot:", 0) == 0) return;
    void* arrow = (!q.arrow.empty() && !EqI(q.arrow, "None")) ? FindActorByName(p, q.arrow) : nullptr;
    const FVector c = arrow ? ActorLoc(arrow) : p.location;
    // Shift 16 (6-Slums 23:07-23:28: ~40 console kills, mostly alarm security bots, while the host was lost
    // elsewhere): "near its arrow" means the player is near it too (within 2000 uu), and only fighters within
    // 1500 uu of the player count as blockers.
    if (arrow && Dist(p.location, c) > 2000.f) return;
    // Shift 17 (coordinator; 7-Science BecomeAProtector, no arrow: 40+ console kills around the host while it walked
    // to suit parts): an arrowless quest with a story/explore target in hand is not stuck, it is travelling.
    if (!arrow && g_target.actor.Valid() && (g_target.kind == TKind::Explore || g_target.key.rfind("storyloot:", 0) == 0)) {
        static std::string said;
        if (said != g_target.key) {
            said = g_target.key;
            Log("autopilot: quest '%s' (no arrow) has a target (%s): no stall kills", q.id.c_str(), g_target.name.c_str());
        }
        return;
    }
    // Shift 19 (7-Gauntlet 02:34-02:41): during the Proving Grounds escort the stall rule console-killed about 35
    // ambushers, turrets and security bots (the escort's own fights). At 02:40:53 the console-killed
    // SpawnedDeck7MediumSecurityBot28 exploded and killed the sister. No stall kills on an escort quest: the bots fight.
    if (HasI(q.id, "Escort")) {
        static std::string said;
        if (said != q.id + g_map) {
            said = q.id + g_map;
            Log("autopilot: escort quest '%s': no stall kills (the players fight the escort's attackers)", q.id.c_str());
        }
        return;
    }
    g_questKillAt = g_now;
    g_arrivedKeys.clear();  // go back to the arrow afterwards (the boss drops what the quest wants)
    // "Photograph 3 spider splicers." (ResearchSplicers): killing does not help; take the photos
    // (ShockPlayer.OnObjectPhotographed, what the camera calls) of the splicers of that kind.
    if (HasI(q.title, "Photograph") || HasI(q.id, "Research")) {
        // The real camera goes first (photo handler): the scripted photo below is a cheat, only for
        // when no subject is left to shoot for real (4-Recreation 13:48:57 TakeFirstPhoto was done here).
        {
            std::string why;
            if (g_photo.active || PickPhotoSubject(p, q, why)) return;
        }
        Log("autopilot: CHEAT quest '%s' stuck and no photo subject left for the real camera: scripted photos", q.id.c_str());
        static std::set<void*> shot;
        const char* kind = HasI(q.title, "spider") ? "Crawler" : HasI(q.title, "Houdini") ? "Houdini" : "";
        const int size = FunctionParmsSize(p.pawn, L"OnObjectPhotographed");
        int n = 0;
        for (void* a : FindObjectsOfClass("Pawn", "", 100000)) {
            if (n >= 3 || a == p.pawn || ActorLevel(a) != ActorLevel(p.pawn) || IsA(a, "ShockPlayer") || PuppetOwnerOf(a) >= 0) continue;
            if (shot.count(a) || (*kind && !HasI(ClassName(a), kind))) continue;
            if (size < 4 || size > 64) break;
            uint8_t parms[64] = {};
            memcpy(parms, &a, sizeof(a));
            const bool ok = CallFunction(p.pawn, L"OnObjectPhotographed", parms, static_cast<size_t>(size));
            shot.insert(a);
            ++n;
            Log("autopilot: quest '%s' stuck: photographed %s (%s, health %.0f) -> %d (parms %d)", q.id.c_str(), ObjectName(a).c_str(),
                ClassName(a).c_str(), FloatProp(a, "Health", 0.f), ok, size);
        }
        if (n) return;
        // No subject of that kind loaded (2-Fisheries 22:0x: no spider splicer existed yet): the enabled photo handler
        // scripts of that kind get their success event, one per stall (logged CHEAT; the guest replays them).
        static std::set<void*> fired;
        for (void* sc : FindObjectsOfClass("Script", "", 20000)) {
            if (!sc || fired.count(sc) || ObjectPath(sc).find(g_map) != 0 || GetBoolProp(sc, "enabled") != 1) continue;
            void* f = GetObjectProp(sc, "messageFilter");
            void* mc = GetObjectProp(sc, "scriptMessageClass");
            if (!((f && IsA(f, "MessageObjectPhotographed")) || (mc && EqI(ObjectName(mc), "MessageObjectPhotographed")))) continue;
            const std::string lab = FullNameProp(sc, "Label");
            if (*kind && !HasI(lab, kind)) continue;
            // Only quest/research handlers (not IronyScript and other side scripts).
            if (!HasI(lab, "Quest") && !HasI(lab, "Research") && !HasI(lab, "Picture")) continue;
            fired.insert(sc);
            const bool ok = CheatFireScript(sc, "MessageObjectPhotographed", {});
            Log("autopilot: CHEAT PARITY GAP: quest '%s' stuck, no %s subject loaded: ran photo handler %s ('%s') -> %d", q.id.c_str(),
                *kind ? kind : "photo", ObjectName(sc).c_str(), lab.c_str(), ok);
            if (ok) return;
        }
    }
    // 2026-12-23 (1-Medical ReturnToSteinmanDebris, "Clear the debris with enemy grenades"): the kill below took the
    // TelekinesisGrenadier, the enemy whose grenades the gate needs. A quest stuck at a story blocker that reacts to
    // damage (a script waiting for MessageRAReacted from a Debris / Blockage / Ice / Barrier actor) gets that
    // script's success event instead: the script runs with the message (broadcast; the guest replays it). Logged CHEAT
    // and PARITY GAP (the mechanic itself, e.g. catching a grenade with Telekinesis, was not played).
    {
        for (void* sc : FindObjectsOfClass("Script", "", 20000)) {
            if (!sc || ObjectPath(sc).find(g_map) != 0 || GetBoolProp(sc, "enabled") != 1 || GetBoolProp(sc, "bIsExecuting") == 1) continue;
            void* f = GetObjectProp(sc, "messageFilter");
            void* mc = GetObjectProp(sc, "scriptMessageClass");
            if (!((f && IsA(f, "MessageRAReacted")) || (mc && EqI(ObjectName(mc), "MessageRAReacted")))) continue;
            const std::string by = StrProp(sc, "TriggeredBy");
            static std::set<void*> fired;
            if (fired.count(sc)) continue;
            if (by.empty() || !(HasI(by, "Debris") || HasI(by, "Blockage") || HasIceWord(by) || HasI(by, "Barrier"))) continue;
            void* blk = nullptr;
            for (void* a : FindObjectsOfClass("ReactiveActor", "", 100000))
                if (a && ActorLevel(a) == ActorLevel(p.pawn) && EqI(FullNameProp(a, "Label"), by) && GetBoolProp(a, "bHidden") != 1 &&
                    Dist(ActorLoc(a), p.location) < 4000.f)
                    blk = a;
            if (!blk) continue;
            // 2026-12-24 (pass 2, 2-Fisheries): with the 110 s wait this fired for every side ice block within
            // 4000 uu (caches, a frozen machine gun), one per 20 s. Only a blocker by the player (800 uu) or by the
            // route still to walk (600 uu of a waypoint) or by the quest arrow (1500 uu) is the gate.
            {
                const FVector bl = ActorLoc(blk);
                bool onWay = Dist(bl, p.location) < 800.f;
                for (size_t i = g_wp; !onWay && i < g_path.size(); ++i) onWay = Dist(bl, g_path[i]) < 600.f;
                Target ar;
                if (!onWay && (ReadGps(p, ar) || ReadQuestArrow(p, ar))) onWay = Dist(bl, ar.loc) < 1500.f;
                if (!onWay) continue;
            }
            fired.insert(sc);
            const bool ok = CheatFireScript(sc, "MessageRAReacted", {{"RA", by}});
            Log("autopilot: CHEAT PARITY GAP: quest '%s' stuck %.0f s at story blocker %s ('%s', %.0f uu): ran %s ('%s') with its "
                "success event (MessageRAReacted) -> %d",
                q.id.c_str(), g_now - g_questSince, ObjectName(blk).c_str(), by.c_str(), Dist(ActorLoc(blk), p.location),
                ObjectName(sc).c_str(), FullNameProp(sc, "Label").c_str(), ok);
            if (ok) return;
        }
    }
    if (!defend && g_now - g_questSince < stallWait) return;
    // No arrow: only what is around the player (14:27 KillCobb: hall walkers and a cigar-store turret
    // far from Cobb were killed every 20 s for nothing).
    for (void* a : HostilesNear(p, c, arrow ? 3000.f : 1500.f)) {
        // 2026-12-23: story-gate enemies are spared (their attacks are the gate's mechanic): a Telekinesis grenadier, or
        // a grenadier while the quest is about grenades.
        {
            const std::string lab = FullNameProp(a, "Label");
            if (HasI(lab, "Telekinesis") || ((HasI(q.title, "grenade") || HasI(q.id, "Debris")) && HasI(ClassName(a), "Grenadier"))) {
                static std::set<void*> told;
                if (told.insert(a).second)
                    Log("autopilot: quest '%s' stuck: spared %s ('%s', %s): a story-gate enemy", q.id.c_str(), ObjectName(a).c_str(),
                        lab.c_str(), ClassName(a).c_str());
                continue;
            }
        }
        // Fighters only: never story NPCs (4-Recreation 13:43: 'Friend2', a SpawnedScriptedAI, was killed
        // here), Little Sisters or security cameras.
        if (!(IsA(a, "Aggressor") || IsA(a, "Protector") || IsA(a, "SecurityBot") || IsA(a, "Turret"))) continue;
        if (Dist(ActorLoc(a), p.location) > 1500.f) continue;  // shift 16: blockers are near the player
        if (AutoCombatEnabled() && AutoCombatDamaging(a, 30.f)) continue;  // combat is beating this one
        const bool ok = CombatKillPawn(a, "StandardBulletStimuliSet");
        Log("autopilot: CHEAT quest '%s' stuck for %.0f s near its %s: console-killed %s ('%s', %s, combat could not damage it) -> %d",
            q.id.c_str(), g_now - g_questSince, arrow ? "arrow" : "player", ObjectName(a).c_str(), FullNameProp(a, "Label").c_str(),
            ClassName(a).c_str(), ok);
    }
}

// The Warning movie ("Press Any Key To Close" popups: new slot, ...) closes itself with
// `stopmovie warning` + `ForceUnpause` (WarningPC.swf); a test copy has nobody to press the key.
void CloseWarningPopup(const char* why) {
    if (StoryEndGameActive()) return;  // shift 20: never during the ending movie / credits
    const bool a = ExecConsole(L"stopmovie warning"), b = ExecConsole(L"ForceUnpause");
    Log("autopilot: closing popups (%s): stopmovie warning %d, ForceUnpause %d", why, a, b);
}

// ShockPlayer.NumUnlockedTrackSlots / UnlockTrackSlot(byte Track): returns the int result (or 0
// for a void function), -1 when the call is not possible.
int TrackSlots(void* pawn, const wchar_t* fn, uint8_t track) {
    const int size = pawn ? FunctionParmsSize(pawn, fn) : -1;
    if (size < 1 || size > 16) return -1;
    uint8_t parms[16] = {};
    parms[0] = track;
    if (!CallFunction(pawn, fn, parms, static_cast<size_t>(size))) return -1;
    const int ro = FunctionParamOffset(pawn, fn, "ReturnValue");
    return ro >= 0 && ro + 4 <= size ? *reinterpret_cast<int*>(parms + ro) : 0;
}

bool g_testGod = false;  // `!autopilot testgod on|off`: god mode kept on in PvP/Horde (test cheat, logged)
// 2026-12-25 (coordinator): the escort cheats (bCannotDie + the 75% top-up below) are off by default, to see whether the
// escorted sister survives with both players fighting. `!autopilot escortcheat on|off` (logged). While off, a
// bCannotDie this cheat left in a save is cleared again.
bool g_escortCheat = false;
void Survive(const LocalPlayer& p) {
    if (IsHost() && !g_escortCheat && PvpModesLoadoutMode() <= 0) {
        static float clearAt = -1e9f;
        if (g_now - clearAt > 2.f) {
            clearAt = g_now;
            for (void* g : FindObjectsOfClass("SpawnedPlayerEscortedGatherer", "", 8))
                if (ActorLevel(g) == ActorLevel(p.pawn) && GetBoolProp(g, "bDeleteMe") != 1 && GetBoolProp(g, "bCannotDie") == 1) {
                    const bool ok = SetBoolProp(g, "bCannotDie", false);
                    Log("autopilot: escort cheat off: %s had bCannotDie (from an earlier test run or a save): cleared -> %d", ObjectName(g).c_str(), ok);
                }
        }
    }
    // 2026-12-24 (7-Gauntlet): bCannotDie did not stop a Deck7 RPG turret (out of the host's sight, another floor) from
    // killing the escorted sister. With campaign god mode, the host also tops her health up every frame below 75%.
    if (IsHost() && g_set.god && g_escortCheat && PvpModesLoadoutMode() <= 0) {
        static void* sis = nullptr;
        static float findAt = -1e9f;
        if (g_now - findAt > 1.f) {
            findAt = g_now;
            sis = nullptr;
            for (void* g : FindObjectsOfClass("SpawnedPlayerEscortedGatherer", "", 8))
                if (ActorLevel(g) == ActorLevel(p.pawn) && GetBoolProp(g, "bDeleteMe") != 1) sis = g;
        }
        if (sis) {
            const float hp = FloatProp(sis, "Health", -1.f), mx = FloatProp(sis, "MaxHealth", -1.f);
            if (hp > 0.f && mx > 0.f && hp < mx * 0.75f) {
                SetFloatPropAp(sis, "Health", mx);
                static int healed = 0;
                if (++healed % 20 == 1)
                    Log("autopilot: CHEAT escort: %s at %.0f/%.0f hp: topped up (god-mode test run; heal %d)", ObjectName(sis).c_str(), hp,
                        mx, healed);
            }
        }
    }
    // 7-BossFight 11:08:21 (host died with god mode on): each drain knockback runs Scripting.ActionSetPlayerInvincibility,
    // whose execute is a plain `GetLocalPlayerController().bGodMode = bInvincible` (true for the flight, false at the
    // landing). The false write cleared the test god mode; the 5 s check below put it back after the host had died 1 s
    // after landing. Campaign test god mode is now re-set the same frame it is cleared.
    if (g_set.god && PvpModesLoadoutMode() <= 0 && p.controller && GetBoolProp(p.controller, "bGodMode") == 0) {
        const bool ok = SetBoolProp(p.controller, "bGodMode", true);
        static float said = -1e9f;
        static int n = 0;
        ++n;
        if (g_now - said > 10.f) {
            said = g_now;
            Log("autopilot: god mode was cleared (scripted ActionSetPlayerInvincibility?): set back -> %d (%d time(s))", ok, n);
        }
    }
    if (g_now - g_surviveAt >= 5.f) {
        g_surviveAt = g_now;
        // User (2026-12-22): god mode was approved for the campaign autopilot, not for PvP. While a PvP/Horde mode
        // runs (any round state but idle), players must take real damage: the autopilot turns god mode off instead.
        const bool pvpLive = PvpModesLoadoutMode() > 0;
        if (pvpLive && g_testGod) {
            // User 2026-12-22 ("Horde testing might need to be cheaty"): test copies keep god mode to test the flow.
            if (GetBoolProp(p.controller, "bGodMode") == 0) {
                const bool ok = ExecConsole(L"god");
                Log("autopilot: CHEAT testgod: god mode on in a PvP mode ('god' %d), now %d", ok, GetBoolProp(p.controller, "bGodMode"));
            }
        } else if (pvpLive) {
            if (GetBoolProp(p.controller, "bGodMode") == 1) {
                const bool ok = ExecConsole(L"god");  // toggles
                Log("autopilot: PvP mode live: god mode off ('god' %d), now %d", ok, GetBoolProp(p.controller, "bGodMode"));
            }
        } else if (g_set.god) {
            const int god = GetBoolProp(p.controller, "bGodMode");
            if (god == 0) {
                const bool ok = ExecConsole(L"god");
                Log("autopilot: god mode was off -> 'god' (%d), now %d", ok, GetBoolProp(p.controller, "bGodMode"));
            } else if (god < 0) {
                Fail("god", "Controller.bGodMode not readable: god mode not managed");
            }
            // 2026-12-24 (7-Gauntlet): the escorted sister died three times while the god-mode bots fought around her;
            // each death sends the run back to a vent for a new one (a 5 s heal was too slow: 800 hp went within it). Test
            // cheat with campaign god mode: the host sets her ShockAI.bCannotDie (what ActionSetAIVulnerability sets).
            // Logged once per sister.
            if (IsHost() && g_escortCheat)
                for (void* g : FindObjectsOfClass("SpawnedPlayerEscortedGatherer", "", 8)) {
                    if (ActorLevel(g) != ActorLevel(p.pawn) || GetBoolProp(g, "bDeleteMe") == 1 || GetBoolProp(g, "bCannotDie") != 0)
                        continue;
                    const bool ok = SetBoolProp(g, "bCannotDie", true);
                    Log("autopilot: CHEAT escort: %s (%.0f hp): bCannotDie set -> %d (god-mode test run)", ObjectName(g).c_str(),
                        FloatProp(g, "Health", -1.f), ok);
                }
        }
        // Plasmid/tonic slots: with every slot of a track taken, a new plasmid opens the PlasmiNow
        // "replace which one?" screen and pauses the game (both copies sat paused on the Telekinesis
        // pickup in 1-Medical; the autopilot cannot answer it). A test cheat like buying slots at a
        // Gatherer's Garden: UnlockTrackSlot (what the TestUnlockTrackSlot exec does) up to 6 slots
        // in every track (whatever the enum order: 0..4).
        bool unlocked = false;
        // Tracks 1-4 only (1 = active plasmids, 2-4 tonics; see loadout.cpp). PvP test 2026-12-22: UnlockTrackSlot on
        // track 0 faults in the engine (exe+0x1d17e9 reading 0x40, caught by SEH; 24 times in 12 logs, at every new pawn).
        for (uint8_t track = 1; track < 5; ++track) {
            // One free slot per track is enough; every unlock queues its own popup.
            const int n = TrackSlots(p.pawn, L"NumUnlockedTrackSlots", track);
            const int e = TrackSlots(p.pawn, L"NumEquippedPlasmids", track);
            if (n < 0 || e < 0 || e < n || n >= 6) continue;
            TrackSlots(p.pawn, L"UnlockTrackSlot", track);
            Log("autopilot: plasmid track %u: %d equipped, %d unlocked slots -> %d (a new plasmid must not ask what to replace)",
                track, e, n, TrackSlots(p.pawn, L"NumUnlockedTrackSlots", track));
            unlocked = true;
        }
        // Each unlock shows the "NEW PLASMID SLOT UNLOCKED! Press any key" popup (Warning movie),
        // which pauses the game. Its own close runs these two console commands.
        if (unlocked) CloseWarningPopup("slot unlocks");
    }
    if (!g_set.noTarget && AutoCombatEnabled() && g_visionAt < -1e8f) {
        g_visionAt = g_now;
        Log("autopilot: combat on: 'EnableVision' -> %d (enemies see the players; god mode stays on)", ExecConsole(L"EnableVision"));
    }
    if (g_set.noTarget && g_now - g_visionAt >= 20.f) {
        const bool first = g_visionAt < 0.f;
        g_visionAt = g_now;
        const bool ok = ExecConsole(L"DisableVision");
        if (first) Log("autopilot: no-target: 'DisableVision' (AI stop seeing players) -> %d; repeated every 20 s", ok);
    }
}

// ---- gates: doors the autopilot must open the honest way -------------------------------------------
// Rule (from the user): never teleport or ghost through a closed or locked door, bulkhead or gate to
// skip the objective that opens it. Before every teleport/ghost tier the segment ahead is tested
// against the level's doors; a closed one is treated as a gate: unlocked -> open it like a player
// walking up to it would; locked -> go after what unlocks it (the level script with an
// ActionUnlockDoor/ActionOpenDoor for its label, and what triggers that script). Ghost and teleport
// remain only for plain geometry snags.
std::vector<ActorRef> g_gates;                                   // ShockDoors + gate-like movers of this level
std::map<std::string, std::vector<void*>> g_doorUnlockers;      // door label -> scripts that unlock/open it
std::map<std::string, std::vector<void*>> g_execBy;             // script label -> scripts that run it
std::map<std::string, std::vector<void*>> g_actorsByLabel;      // label -> non-script actors
void CollectDoorActions(void* script, const std::vector<void*>& acts, int depth) {
    if (depth > 4) return;
    for (void* act : acts) {
        if (!act) continue;
        const std::string cls = ClassName(act);
        if (HasI(cls, "ActionUnlockDoor") || HasI(cls, "ActionOpenDoor") || HasI(cls, "ActionSetDoorBrokenState")) {
            const std::string door = Lower(FullNameProp(act, "DoorLabel"));
            if (!door.empty()) g_doorUnlockers[door].push_back(script);
        } else if (IsA(act, "ActionIf")) {
            for (const char* arr : {"trueActions", "falseActions"}) CollectDoorActions(script, ObjArray(act, arr), depth + 1);
        } else if (HasI(cls, "ExecuteScript")) {
            const std::string t = Lower(FullNameProp(act, "targetScript"));
            if (!t.empty()) g_execBy[t].push_back(script);
        }
    }
}
void ScanGates(const std::vector<void*>& all, void* level, const std::map<std::string, void*>& scriptByLabel) {
    g_gates.clear();
    g_doorUnlockers.clear();
    g_execBy.clear();
    g_actorsByLabel.clear();
    for (auto& sc : scriptByLabel) CollectDoorActions(sc.second, ObjArray(sc.second, "Actions"), 0);
    for (void* a : all) {
        if (ActorLevel(a) != level || IsA(a, "Script")) continue;
        const std::string l = LowerLabelOf(a);
        if (!l.empty() && l != "none") g_actorsByLabel[l].push_back(a);
        if (IsA(a, "ShockDoor")) {
            g_gates.push_back(MakeRef(a));
            continue;
        }
        if (!IsA(a, "Mover")) continue;  // the class text only for movers (perf)
        const std::string cls = ClassName(a);
        if (HasI(cls, "Gate") || HasI(cls, "Door") || HasI(cls, "Bulkhead") || HasI(l, "gate")) g_gates.push_back(MakeRef(a));
    }
    PenalizeSealedDoors();
}
// Shift 18 (7-Science 01:21: A* routed the host through ScienceDoors33, locked, bOpenable 0, 'Med_DoorSTUCK', for
// 2 min; BulkheadDoors1 the same at 00:39-01:07): a closed, locked ShockDoor with bOpenable 0 is a wall from the scan
// on, without touching it first. Same node penalty as a gate found locked; lifted when it opens (the g_gatePen loop).
void PenalizeSealedDoors() {
    if (g_nodes.empty()) return;
    for (auto& r : g_gates) {
        void* g = r.Valid() ? r.a : nullptr;
        if (!g || !IsA(g, "ShockDoor") || g_gatePen.count(g) || GetBoolProp(g, "bOpenable") != 0) continue;
        bool locked = false, open = true;
        if (!CallBoolFn(g, L"IsLocked", locked) || !locked || !CallBoolFn(g, L"IsOpen", open) || open) continue;
        auto& pen = g_gatePen[g];
        const FVector gl = ActorLoc(g);
        for (size_t i = 0; i < g_nodes.size(); ++i)
            if (Dist(g_nodes[i].p, gl) < 300.f) {
                g_nodePenalty[static_cast<int>(i)] += 1e6f;
                pen.push_back(static_cast<int>(i));
            }
        Log("autopilot: sealed door %s ('%s', locked, bOpenable 0) at %s: a wall for A* (%u nodes) until it opens", ObjectName(g).c_str(),
            FullNameProp(g, "Label").c_str(), V3(gl).c_str(), static_cast<unsigned>(pen.size()));
    }
}
bool CallBoolFn(void* o, const wchar_t* fn, bool& out) {
    const int size = FunctionParmsSize(o, fn);
    const int ro = FunctionParamOffset(o, fn, "ReturnValue");
    if (size <= 0 || size > 16 || ro < 0) return false;
    uint8_t parms[16] = {};
    if (!CallFunction(o, fn, parms, sizeof(parms))) return false;
    out = (parms[ro] & 1) != 0;
    return true;
}
bool GateClosed(void* g) {
    // Note: a door held half-shut by a body in the doorway (3-Arcadia backHallTunnelDoor,
    // PawnsInsideDoor) has bDoorOpen 1 but blocks the way; IsOpen (false) is what counts.
    bool open = false;
    if (IsA(g, "ShockDoor") && CallBoolFn(g, L"IsOpen", open)) return !open;
    return GetBoolProp(g, "bCollideActors") == 1 && GetBoolProp(g, "bBlockActors") == 1;
}
bool GateLocked(void* g) {
    bool locked = false;
    if (IsA(g, "ShockDoor")) {
        // As ShockDoor.Touch decides: a walk-up opens it unless it is locked, a button door, without
        // power or broken. (bOpenable is not read there; 3-Arcadia's ScienceDoors2 and 3-Market's
        // apiaryDoor have bOpenable 0 and open on touch.)
        if (CallBoolFn(g, L"IsLocked", locked) && locked) return true;
        if (GetBoolProp(g, "bBroken") == 1 || GetBoolProp(g, "bButtonDoor") == 1) return true;
        bool power = true;
        if (CallBoolFn(g, L"HasPower", power) && !power) return true;
        return false;
    }
    return true;  // a gate mover: only scripts open it
}
// A closed door/gate whose position is within its radius (+64) of the segment a->b.
// Any door or gate (open or not) within `r` uu of `at` (and 260 uu in height): no ghost or teleport
// step starts next to one, so a hop cannot slip past a door sideways or through the floor (3-Arcadia
// 12:34: a ghost beside backHallTunnelDoor ended 555 uu away on the floor below, past the door).
void* GateNear(const FVector& at, float r) {
    for (auto& g : g_gates)
        if (g.Valid() && Dist2D(ActorLoc(g.a), at) < r && fabsf(ActorLoc(g.a).Z - at.Z) < 260.f) return g.a;
    return nullptr;
}
// Shift 9 rule incident (18:31:26, 5-Hephaestus): a 292 uu ghost flight went through Hyd_WoodenCrawlSpaceDoor1,
// a closed crawl-space hatch that opens on use. It is a ReactiveActor, not a ShockDoor, so the gate checks never
// saw it. Door-like actors (any class with "Door" in its name, plus closed gates) within r uu of the line a->b
// block every ghost hop and flight; for the non-ShockDoor ones the open state is unknown, so they always count.
std::vector<ActorRef> g_doorish;
std::string g_doorishMap;
// Crawl manoeuvre (user, 18:55: "the host teleported rather than crouch"): near a crawl space no CHEAT step;
// crouch and walk the path at crouch speed for up to 8 s, up to 3 times per hatch, then re-path.
float g_crawlLeft = 0.f;
std::map<void*, int> g_crawlTries;
// collisionChecked: a collision-checked step (tier 4/7) may pass a hatch we opened; ghosting never does.
// 2026-12-23 (user: 1-Medical "the bots just walked over an ice block in the hallway instead of melting it"): the host's
// tier-5 ghost went through IceBlockage ("plain geometry: no closed door") and the guest's follow leash put it on the
// host's trail beyond. A story blocker still standing (a visible ReactiveActor named / labelled / classed Ice, Blockage,
// Debris or Barrier, with health left) counts like a door for every CHEAT move and the leash: gates are played (melt
// with Incinerate, break with the wrench), not skipped.
// "Ice" as its own word in a label/name ("IceBlockage", "Ice_Wall", "TWIICE"), never inside one ("Office", "Device").
bool HasIceWord(const std::string& t) {
    for (size_t i = t.find("Ice"); i != std::string::npos; i = t.find("Ice", i + 1))
        if (i + 3 >= t.size() || !islower(static_cast<unsigned char>(t[i + 3]))) return true;
    return t.find("ICE") != std::string::npos;
}
std::vector<ActorRef> g_blockers;
std::string g_blockersMap;
void* StoryBlockerNearSegment(const FVector& a, const FVector& b, float r) {
    if (g_blockersMap != g_map) {
        g_blockersMap = g_map;
        g_blockers.clear();
        for (void* o : FindObjectsOfClass("ReactiveActor", "", 100000)) {
            if (IsA(o, "Pawn")) continue;
            const std::string t = ObjectName(o) + " " + FullNameProp(o, "Label") + " " + ClassName(o);
            if (HasIceWord(t) || HasI(t, "Blockage") || HasI(t, "Debris") || HasI(t, "Barrier")) g_blockers.push_back(MakeRef(o));
        }
        Log("autopilot: %u story blockers (ice, blockage, debris, barrier) on %s: no CHEAT move or leash across them",
            static_cast<unsigned>(g_blockers.size()), g_map.c_str());
    }
    const FVector ab = Sub(b, a);
    const float len2 = ab.X * ab.X + ab.Y * ab.Y;
    for (auto& o : g_blockers) {
        if (!o.Valid() || !ActorLive(o.a) || GetBoolProp(o.a, "bHidden") == 1) continue;
        if (FindPropertyOffset(o.a, "Health") >= 0 && FloatProp(o.a, "Health", 1.f) <= 0.f) continue;
        const FVector g = ActorLoc(o.a);
        float t = len2 > 1.f ? ((g.X - a.X) * ab.X + (g.Y - a.Y) * ab.Y) / len2 : 0.f;
        t = std::max(0.f, std::min(1.f, t));
        const FVector c{a.X + ab.X * t, a.Y + ab.Y * t, a.Z + ab.Z * t};
        if (Dist2D(c, g) < r && fabsf(c.Z - g.Z) < 300.f) return o.a;
    }
    return nullptr;
}
void* DoorishNearSegment(const FVector& a, const FVector& b, float r, bool collisionChecked = false) {
    if (r > 0.f)
        if (void* blk = StoryBlockerNearSegment(a, b, r)) return blk;
    if (g_doorishMap != g_map) {
        g_doorishMap = g_map;
        g_doorish.clear();
        g_doorishUses.clear();
        for (void* o : FindObjectsOfClass("ReactiveActor", "", 100000))
            if (HasI(ClassName(o), "Door") && !IsA(o, "ShockDoor")) g_doorish.push_back(MakeRef(o));
        Log("autopilot: %u door-like usables (not ShockDoor) on %s count as doors for ghost checks", static_cast<unsigned>(g_doorish.size()), g_map.c_str());
    }
    auto nearSeg = [&](const FVector& g) {
        const FVector ab = Sub(b, a);
        const float len2 = ab.X * ab.X + ab.Y * ab.Y;
        float t = len2 > 1.f ? ((g.X - a.X) * ab.X + (g.Y - a.Y) * ab.Y) / len2 : 0.f;
        t = std::max(0.f, std::min(1.f, t));
        const FVector c{a.X + ab.X * t, a.Y + ab.Y * t, a.Z + ab.Z * t};
        return Dist2D(c, g) < r && fabsf(c.Z - g.Z) < 260.f;
    };
    for (auto& d : g_doorish)
        if (d.Valid() && ActorLive(d.a) && !(collisionChecked && DoorishOpen(d.a)) && nearSeg(ActorLoc(d.a))) return d.a;
    for (auto& g : g_gates)
        if (g.Valid() && GateClosed(g.a) && nearSeg(ActorLoc(g.a))) return g.a;
    return nullptr;
}
// Shift 12 (20:52:08, host 44824): a tier-4 step started 70 uu from the open EngineeringDoors1 and went 400 uu
// through its doorway ("a door is within 300 uu, not crossed"). The rule is no CHEAT move within 300 uu of any
// door-like actor, open or closed: a door near the start or end of the move, or along the line, refuses it.
void* DoorBlocksCheatMove(const FVector& from, const FVector& to) {
    if (void* g = GateNear(from, 300.f)) return g;
    if (void* g = GateNear(to, 300.f)) return g;
    return DoorishNearSegment(from, to, 300.f);
}
void* CrawlSpaceNear(const FVector& at, float r) {
    DoorishNearSegment(at, at, 0.f);  // fills g_doorish for this map
    for (auto& d : g_doorish)
        if (d.Valid() && HasI(ClassName(d.a), "CrawlSpace") && Dist2D(ActorLoc(d.a), at) < r && fabsf(ActorLoc(d.a).Z - at.Z) < 260.f) return d.a;
    return nullptr;
}
// A closed, locked gate within r uu (2D, 400 uu in height). No ghost hop or flight starts near one:
// 16:36:13 a tier-5 ghost went 589 uu through the wall beside the locked ToCoreDoors (EngineeringDoors9),
// past it into the core, without crossing the door's own plane. That skipped the door's unlock chain.
void* LockedGateNear(const FVector& at, float r) {
    for (auto& g : g_gates)
        if (g.Valid() && Dist2D(ActorLoc(g.a), at) < r && fabsf(ActorLoc(g.a).Z - at.Z) < 400.f && GateClosed(g.a) && GateLocked(g.a))
            return g.a;
    return nullptr;
}
void* GateOnSegment(const FVector& a, const FVector& b) {
    void* best = nullptr;
    float bestT = 2.f;
    const FVector ab = Sub(b, a);
    const float len2 = ab.X * ab.X + ab.Y * ab.Y;
    for (auto& r : g_gates) {
        if (!r.Valid()) continue;
        const FVector g = ActorLoc(r.a);
        float t = len2 > 1.f ? ((g.X - a.X) * ab.X + (g.Y - a.Y) * ab.Y) / len2 : 0.f;
        t = std::max(0.f, std::min(1.f, t));
        const FVector c{a.X + ab.X * t, a.Y + ab.Y * t, a.Z + ab.Z * t};
        const float rad = std::max(64.f, std::min(400.f, FloatProp(r.a, "CollisionRadius", 96.f))) + 64.f;
        if (Dist2D(c, g) > rad || fabsf(c.Z - g.Z) > 260.f) continue;
        if (!GateClosed(r.a)) continue;
        // Only a move that crosses the door's plane (its facing axis from Rotation.Yaw) passes it.
        // 14:42 4-Recreation: the host was held below the walkway beside ElevatorDoor2 (facing -Y)
        // although its path ran parallel to the door, 200 uu in front of it.
        {
            FRotator rot{};
            const int ro = FindPropertyOffset(r.a, "Rotation");
            if (ro >= 0 && Rd(U(r.a) + ro, rot)) {
                const float yaw = static_cast<float>(rot.Yaw & 0xFFFF) * 3.14159265f / 32768.f;
                const float nx = cosf(yaw), ny = sinf(yaw);
                const float sa = (a.X - g.X) * nx + (a.Y - g.Y) * ny, sb = (b.X - g.X) * nx + (b.Y - g.Y) * ny;
                if ((sa > 8.f && sb > 8.f) || (sa < -8.f && sb < -8.f)) continue;  // stays on one side
                const float t0 = fabsf(sa - sb) > 1e-3f ? sa / (sa - sb) : 0.f;
                const float cx = a.X + ab.X * t0, cy = a.Y + ab.Y * t0;
                if (fabsf((cx - g.X) * -ny + (cy - g.Y) * nx) > rad) continue;  // crosses the plane beside the door
            }
        }
        if (t < bestT) {
            bestT = t;
            best = r.a;
        }
    }
    return best;
}
// What unlocks a door: actors (switches, volumes, pickups...) that trigger a script that unlocks or
// opens it, directly or through scripts that run it.
std::vector<void*> GateUnlockers(void* door, std::string& scripts) {
    std::vector<void*> out;
    std::set<void*> seen;
    std::vector<void*> todo = g_doorUnlockers[Lower(FullNameProp(door, "Label"))];
    for (size_t i = 0; i < todo.size() && i < 24; ++i) {
        void* sc = todo[i];
        if (!seen.insert(sc).second) continue;
        const std::string lab = FullNameProp(sc, "Label");
        scripts += (scripts.empty() ? "" : ",") + lab;
        for (auto& l : SplitLabels(StrProp(sc, "TriggeredBy")))
            for (void* a : g_actorsByLabel[Lower(l)]) out.push_back(a);
        for (void* up : g_execBy[Lower(lab)]) todo.push_back(up);
    }
    return out;
}
ActorRef g_gatePursuit;    // what the autopilot goes for to open a gate (overrides exploration)
std::string g_gateName;
std::map<void*, float> g_gateLogged;
bool HandleGate(const LocalPlayer& p, const FVector& from, const FVector& to, const char* tier);
// The path ahead (up to `range` uu, the reach of a ghost or teleport step) crosses a closed door.
bool HandleGateAhead(const LocalPlayer& p, float range, const char* tier) {
    FVector a = p.location;
    float left = range;
    for (size_t i = g_wp; i < g_path.size() && left > 0.f; ++i) {
        if (HandleGate(p, a, g_path[i], tier)) return true;
        left -= Dist(a, g_path[i]);
        a = g_path[i];
    }
    return g_path.empty() && HandleGate(p, a, g_target.loc, tier);
}
// Called before a teleport/ghost step from `from` towards `to`. True: a closed door is in the way and
// was handled (no teleport/ghost may happen).
bool HandleGate(const LocalPlayer& p, const FVector& from, const FVector& to, const char* tier) {
    void* g = GateOnSegment(from, to);
    if (!g) return false;
    const std::string name = ObjectName(g) + " ('" + FullNameProp(g, "Label") + "', " + ClassName(g) + ")";
    // Doors touched without opening (3-Arcadia backHallTunnelDoor: touched every 3 s for minutes,
    // each touch reset the unstuck tier): after 3 touches the door counts as locked.
    static std::map<void*, int> touches;
    static std::string touchMap;
    if (touchMap != g_map) {
        touchMap = g_map;
        touches.clear();
    }
    // Shift 18 (7-Science BulkheadDoors1, bOpenable 0, touched 3x on every pass): a door with bOpenable 0 that
    // stays closed after one touch counts as locked at once (3-Arcadia's bOpenable 0 doors opened on the first).
    const int maxTouch = IsA(g, "ShockDoor") && GetBoolProp(g, "bOpenable") == 0 ? 1 : 3;
    if (!GateLocked(g) && touches[g] < maxTouch) {
        // Unlocked but closed: a player walking up opens it. Touch it with the pawn (what the
        // proximity open does); doors.cpp shares the open with the other copies.
        void* pawn = p.pawn;
        const bool ok = FunctionParmsSize(g, L"Touch") == 4 && CallFunction(g, L"Touch", &pawn, sizeof(pawn));
        ++touches[g];
        Log("autopilot: gate %s closed but unlocked (%s): no %s; touched it to open -> %d (touch %d)", name.c_str(), tier, tier, ok,
            touches[g]);
        Penalize("gate");
        return true;
    }
    if (!GateLocked(g) && touches[g] == maxTouch) {
        ++touches[g];
        Log("autopilot: gate %s stayed closed after %d touch(es): treating it as locked", name.c_str(), maxTouch);
    }
    std::string scripts;
    std::vector<void*> unl = GateUnlockers(g, scripts);
    void* best = nullptr;
    float bestD = 1e30f;
    // Elevator buttons can be pressed again (14:36 4-Recreation: the lower call button had been used
    // once, so the autopilot went for the upper one, 400 uu overhead, from below the closed lift door).
    // Same floor first: height counts three times.
    static std::map<void*, float> liftPressAt;
    for (void* a : unl) {
        if (!a || GetBoolProp(a, "bDeleteMe") == 1) continue;
        const bool lift = HasI(ClassName(a), "ElevatorCallButton") || HasI(ClassName(a), "ElevatorButton");
        if (g_used.count(a) && g_stateWaiting.count(a) && HoldsStatePlasmid(p)) {
            g_used.erase(a);  // used before the plasmid it needs was picked up: again, now with it
            Log("autopilot: %s: the player now holds a plasmid for it: going back to it", ObjectName(a).c_str());
        }
        if (g_used.count(a)) {
            if (!lift || g_now - liftPressAt[a] < 25.f) continue;
        }
        if (IsA(a, "TriggerVolume") && !TriggerPending(a)) continue;
        if (!PlacedTarget(a)) continue;  // 16:17 rule incident: LevelInfo0 at (0,0,0) as an unlocker
        const float d = Dist(ActorLoc(a), p.location) + 2.f * fabsf(ActorLoc(a).Z - p.location.Z);
        if (d < bestD) {
            bestD = d;
            best = a;
        }
    }
    // Shift 15 (6-Resi 22:36, WelcomeDoors1 'FontaineDoors'): no script unlocker, but a door keypad next to it whose
    // code the level script knows (FontaineKeypad, the code from LogPickup_FontCode). Enter the code at the keypad.
    if (!best)
        for (void* k : FindObjectsOfClass("DoorKeypadControl", "", 64)) {
            if (ActorLevel(k) != ActorLevel(p.pawn) || g_used.count(k) || !g_doorCodeByLabel.count(Lower(FullNameProp(k, "Label")))) continue;
            if (Dist(ActorLoc(k), ActorLoc(g)) > 800.f || Blacklisted("gate:" + ObjectName(k))) continue;
            // Honesty (coordinator 22:41): the code only once a player has the diary that tells it. A code diary is a
            // LogPickup whose label has "code" and the keypad label's first 4 letters (LogPickup_FontCode ->
            // FontaineKeypad). Still lying in the level: get it first. (6-Resi: the host took it at 22:19:04.)
            const std::string kl = Lower(FullNameProp(k, "Label"));
            void* diary = nullptr;
            for (void* lp : FindObjectsOfClass("LogPickup", "", 256)) {
                const std::string ll = Lower(FullNameProp(lp, "Label"));
                if (ActorLevel(lp) == ActorLevel(p.pawn) && ll.find("code") != std::string::npos && kl.size() >= 4 &&
                    ll.find(kl.substr(0, 4)) != std::string::npos && GetBoolProp(lp, "bHidden") != 1)
                    diary = lp;
            }
            if (diary) {
                best = diary;
                bestD = Dist(ActorLoc(diary), p.location);
                scripts = "the code diary '" + FullNameProp(diary, "Label") + "' for door keypad '" + FullNameProp(k, "Label") + "'";
            } else {
                best = k;
                bestD = Dist(ActorLoc(k), p.location);
                scripts = "door keypad '" + FullNameProp(k, "Label") + "' (keypad code known from its diary, already taken)";
                Fail("keypadknown:" + ObjectName(k), "keypad code known from %s: no '%s*code' diary left in the level (a player took it)",
                     ("the " + kl.substr(0, 4) + " code diary").c_str(), kl.substr(0, 4).c_str());
            }
            break;
        }
    // 2026-12-24 (6-Resi Get2ndDoseAtLab, 'ElevatorDoorFontaineUpper' locked, 6+ min): no script names the lift door; its
    // car comes with the call button beside it (CallButtonTop04, 160 uu off). A locked ElevatorDoor: press the nearest call
    // button within 600 uu of the door (again after 25 s).
    if (!best && IsA(g, "ElevatorDoor"))
        for (void* b : FindObjectsOfClass("ElevatorCallButton", "", kLiftButtonScan)) {
            if (ActorLevel(b) != ActorLevel(p.pawn) || Dist(ActorLoc(b), ActorLoc(g)) > 600.f) continue;
            if (g_used.count(b) && g_now - liftPressAt[b] < 25.f) continue;
            const float d = Dist(ActorLoc(b), p.location);
            if (d < bestD) {
                if (g_used.count(b)) {
                    g_used.erase(b);
                    liftPressAt[b] = g_now;
                }
                bestD = d;
                best = b;
                scripts = "lift call button '" + FullNameProp(b, "Label") + "' beside the lift door";
            }
        }
    const QuestInfo q = ReadQuest(p);
    std::string what;
    // Pursuing this very gate's unlocker and blocked by the gate again: the unlocker is behind it
    // (or out of reach). Give up on that one for 5 minutes.
    if (best && g_gatePursuit.Valid() && g_gatePursuit.a == best && g_target.key == "gate:" + ObjectName(best)) {
        // A trigger whose radius reaches the near side of its own gate (4-Recreation TriggerRadius24 next
        // to the entrance blast doors, 13:37): its centre is behind the door, but standing inside the
        // radius on this side is what fires it. Count it reached once inside, then wait for the story.
        const float reach = TriggerReach(best);
        const float dGate = Dist2D(ActorLoc(best), ActorLoc(g));
        if (!IsA(best, "Pawn") && reach > 0.f && dGate < reach + 400.f) {
            if (Dist2D(p.location, ActorLoc(best)) < reach + 200.f && fabsf(p.location.Z - ActorLoc(best).Z) < 300.f) {
                Log("autopilot: gate %s: at the edge of its trigger %s (radius %.0f, %.0f uu away): waiting for its script",
                    name.c_str(), ObjectName(best).c_str(), reach, Dist2D(p.location, ActorLoc(best)));
                StartGateWait(g);
                g_gatePursuit = ActorRef{};
                g_target = Target{};
                ClearPath();
                ResetStuck(p.location);
                return true;
            }
            // Not there yet: keep going for the near edge (ChooseTarget aims at it).
        } else {
            Blacklist(g_target.key, 300.f, ("its gate " + ObjectName(g) + " is in the way").c_str());
            g_gatePursuit = ActorRef{};
            g_target = Target{};
            best = nullptr;
        }
    }
    // A fight holds the door shut (the unlock script waits for an AI to die): the autopilot does not
    // fight, so the host kills it ("damaging blockers"); the death reaches the other players.
    // With autopilot combat on, the pawn is pursued and fought for real (the 300 s stall rule is the only
    // console kill); the immediate kill is for runs without combat, and is a logged CHEAT.
    if (best && IsA(best, "Pawn") && IsHost() && FloatProp(best, "Health", 0.f) > 0.f && !AutoCombatEnabled()) {
        const bool ok = CombatKillPawn(best, "StandardBulletStimuliSet");
        Log("autopilot: CHEAT gate %s waits for %s ('%s') to die: console-killed it -> %d", name.c_str(), ObjectName(best).c_str(),
            FullNameProp(best, "Label").c_str(), ok);
        best = nullptr;
        what = "the death of the AI that holds it";
    }
    if (!what.empty()) {
    } else if (best) {
        if (g_used.count(best) && (HasI(ClassName(best), "ElevatorCallButton") || HasI(ClassName(best), "ElevatorButton"))) {
            g_used.erase(best);  // press it again
            liftPressAt[best] = g_now;
        }
        // 2026-12-23 (1-Welcome TunnelExitDoor, 11 min): the unlocker is a disabled InPlayerViewTrigger (enabled only
        // after a chain the autopilot did not complete). Host progress may cheat (user, 2026-12-23): after 60 s within
        // 400 uu of it, fire it. Logged CHEAT.
        if (IsHost() && IsA(best, "InPlayerViewTrigger") && GetBoolProp(best, "enabled") != 1 && bestD < 400.f) {
            static std::map<void*, float> nearSince;
            auto it = nearSince.find(best);
            if (it == nearSince.end()) it = nearSince.emplace(best, g_now).first;
            if (g_now - it->second > 60.f) {
                SetBoolProp(best, "enabled", true);
                const bool ok = CallFunction(best, L"TriggerMessage", nullptr, 0);
                SetBoolProp(best, "enabled", false);
                Log("autopilot: CHEAT gate %s: its unlocker %s ('%s') is a disabled view trigger; fired it after 60 s -> %d", name.c_str(),
                    ObjectName(best).c_str(), FullNameProp(best, "Label").c_str(), ok);
                nearSince.erase(it);
            }
        }
        g_gatePursuit = MakeRef(best);
        g_pursuitGate = MakeRef(g);
        g_gateScripts = scripts;
        g_gateName = name;
        what = ObjectName(best) + " (" + ClassName(best) + ", " + std::to_string(static_cast<int>(bestD)) + " uu; script " + scripts + ")";
    } else {
        // 2026-12-23 (1-Welcome ElevatorAreaDoor after a mid-level save load): its unlock scripts (ElevatorExplosion,
        // TunnelExitComplete) had run and it stayed locked. Host progress may cheat: every unlock script spent and the
        // host within 400 uu for 90 s: unlock it (synced by doors.cpp). Logged CHEAT.
        if (IsHost() && !scripts.empty() && Dist(ActorLoc(g), p.location) < 400.f) {
            static std::map<void*, float> nearSince;
            auto it = nearSince.find(g);
            if (it == nearSince.end()) it = nearSince.emplace(g, g_now).first;
            if (g_now - it->second > 90.f) {
                const bool ok = CallFunction(g, L"unlock");
                Log("autopilot: CHEAT gate %s: its unlock scripts (%s) are spent and it is still locked after 90 s: unlocked it -> %d",
                    name.c_str(), scripts.c_str(), ok);
                nearSince.erase(it);
            }
        }
        what = scripts.empty() ? "quest '" + q.id + "' (no script in this level unlocks it: keypad, hack or another level)"
                               : "quest '" + q.id + "' (its unlock script " + scripts + " has no pending trigger here)";
    }
    if (g_now - g_gateLogged[g] > 20.f) {
        g_gateLogged[g] = g_now;
        Log("autopilot: gate %s locked; pursuing %s [instead of %s]", name.c_str(), what.c_str(), tier);
    }
    // Route around it from now on, and drop a target that is only reachable through it.
    const FVector gl = ActorLoc(g);
    if (!g_gatePen.count(g)) {
        auto& pen = g_gatePen[g];
        for (size_t i = 0; i < g_nodes.size(); ++i)
            if (Dist(g_nodes[i].p, gl) < 300.f) {
                g_nodePenalty[static_cast<int>(i)] += 1e6f;
                pen.push_back(static_cast<int>(i));
            }
    }
    // Optional targets (loot for an Obtain quest, a Little Sister) behind a locked gate: skip them.
    const bool optional = g_target.key.rfind("loot:", 0) == 0 || g_target.key.rfind("sister:", 0) == 0;
    if (optional) {
        Blacklist(g_target.key, 900.f, ("behind locked gate " + ObjectName(g)).c_str());
        g_target = Target{};
    } else if (!best && (what.empty() || what.rfind("quest '", 0) == 0) && Dist(gl, p.location) < 800.f && g_target.kind != TKind::None && g_target.kind != TKind::Manual) {
        Blacklist(g_target.key, 180.f, ("behind locked gate " + ObjectName(g)).c_str());
        if (g_target.key == g_explKey) g_explKey.clear();
        g_target = Target{};
    }
    ClearPath();
    ResetStuck(p.location);
    return true;
}

// ---- stuck handling ---------------------------------------------------------------------------------
void Penalize(const char* why) {
    if (g_wp < g_pathNodes.size()) {
        const int to = g_pathNodes[g_wp];
        const int from = g_wp > 0 ? g_pathNodes[g_wp - 1] : -1;
        if (from >= 0 && to >= 0) g_edgePenalty[{from, to}] += 3000.f;
        if (to >= 0) g_nodePenalty[to] += 1500.f;
    }
    (void)why;
}

// Optional targets (loot for an Obtain quest, a Little Sister) are given up after one failed unstuck
// cycle instead of teleports, ghost hops and flights: there is always another container.
bool DropOptionalTarget(const char* why) {
    // A story-item holder is kept until 4 windows of 25 s without progress (5-Hephaestus: a ledge on the
    // way to Anya's body), then set aside for 300 s (the Nitroglycerin behind Wahl's office door).
    if (g_target.key.rfind("storyloot:", 0) == 0) {
        static std::map<std::string, int> cycles;  // counts 25-s windows without progress only
        if (strncmp(why, "no progress", 11) != 0 || ++cycles[g_target.key] < 4) return false;
        cycles[g_target.key] = 0;
        Blacklist(g_target.key, 300.f, why);
        g_target = Target{};
        ClearPath();
        return true;
    }
    const bool optional = g_target.key.rfind("loot:", 0) == 0 || g_target.key.rfind("sister:", 0) == 0;
    if (!optional) return false;
    Blacklist(g_target.key, 900.f, why);
    g_target = Target{};
    ClearPath();
    return true;
}

void Stuck(const LocalPlayer& p, float dt) {
    g_stuckWin += dt;
    if (g_stuckWin < 0.5f) return;
    const float moved = Dist2D(p.location, g_stuckRef) + fabsf(p.location.Z - g_stuckRef.Z) * 0.5f;
    const float win = g_stuckWin;
    g_stuckRef = p.location;
    g_stuckWin = 0.f;
    if (moved >= 25.f * win) {
        if (g_stuckTime == 0.f) return;
        // Moving again. A jump or a short slide that ends at the same spot does not count: the episode
        // (and its tier) only ends after 6 s of movement or 250 uu away from where it began.
        g_recoverTime += win;
        if (g_recoverTime < 6.f && Dist2D(p.location, g_stuckSpot) < 250.f) return;
        Log("autopilot: unstuck after %.1f s (reached tier %d) at %s", g_stuckTime, g_tier, V3(p.location).c_str());
        g_stuckTime = 0.f;
        g_tier = 0;
        g_recoverTime = 0.f;
        return;
    }
    g_recoverTime = 0.f;
    if (g_stuckTime == 0.f) {
        // An optional target that keeps getting the pawn stuck (3 episodes) is given up.
        static std::map<std::string, int> optStuck;
        if (++optStuck[g_target.key] >= 3 && DropOptionalTarget("stuck 3 times on the way")) {
            optStuck.erase(g_target.key);
            return;
        }
        g_stuckSpot = p.location;
        ++g_stuckEvents;
        {
            const int fl = PathEdgeFlags(g_wp);
            const int a = g_wp > 0 && g_wp - 1 < g_pathNodes.size() ? g_pathNodes[g_wp - 1] : -1;
            const int b = g_wp < g_pathNodes.size() ? g_pathNodes[g_wp] : -1;
            Log("autopilot: stuck edge: %s -> %s, reach flags %s, src %s", a >= 0 && g_nodes[a].ref.Valid() ? ObjectName(g_nodes[a].ref.a).c_str() : "(start)",
                b >= 0 && g_nodes[b].ref.Valid() ? ObjectName(g_nodes[b].ref.a).c_str() : "(end)", ReachFlagsStr(fl).c_str(), g_pathSrc.c_str());
            if (a < 0 && b >= 0 && g_wp == 0) {
                g_badStarts.push_back({b, p.location, g_now});
                if (g_badStarts.size() > 64) g_badStarts.erase(g_badStarts.begin());
            }
            if (a >= 0 && b < 0 && !g_target.key.empty()) {
                g_badGoals.push_back({a, g_target.key, g_now});
                if (g_badGoals.size() > 64) g_badGoals.erase(g_badGoals.begin());
                Log("autopilot: goal node %s is left out for '%s' for 5 min (stuck on the last leg from it)",
                    g_nodes[a].ref.Valid() ? ObjectName(g_nodes[a].ref.a).c_str() : "?", g_target.key.c_str());
            }
            // Shift 11: the same edge stuck on 3 times (5-Hephaestus 20:04-20:07: PlayerPathNode17 -> PatrolPoint28,
            // a 600 uu drop with no reach flags, re-chosen after every +3000 penalty) is left out of the routes on
            // this map, both ways for a drop or climb over 300 uu.
            // Shift 20: the waypoint shortcut can skip nodes, so the edge logged above may not be where the pawn is
            // (03:36 "FloorPoint346 -> PatrolPoint29" while it pressed into the PatrolPoint12 -> FloorPoint345 line).
            // The edge counted is the recent path edge nearest the pawn (within 200 uu), else the one logged.
            int ea = a, eb = b;
            {
                float best = 200.f;
                const size_t lo = g_wp >= 5 ? g_wp - 5 : 0;
                for (size_t k = lo + 1; k <= g_wp && k < g_pathNodes.size() && k < g_path.size(); ++k) {
                    const int na = g_pathNodes[k - 1], nb = g_pathNodes[k];
                    if (na < 0 || nb < 0) continue;
                    const FVector s0 = g_nodes[na].p, s1 = g_nodes[nb].p;
                    const FVector d{s1.X - s0.X, s1.Y - s0.Y, 0.f};
                    const float l2 = d.X * d.X + d.Y * d.Y;
                    float u = l2 > 1.f ? ((p.location.X - s0.X) * d.X + (p.location.Y - s0.Y) * d.Y) / l2 : 0.f;
                    u = (std::max)(0.f, (std::min)(1.f, u));
                    const FVector q{s0.X + d.X * u, s0.Y + d.Y * u, p.location.Z};
                    const float dd = Dist2D(q, p.location);
                    if (dd < best) {
                        best = dd;
                        ea = na;
                        eb = nb;
                    }
                }
            }
            if (ea >= 0 && eb >= 0) {
                static std::map<std::pair<int, int>, int> edgeStuck;
                static std::string edgeMap;
                if (edgeMap != CurrentMapName()) {
                    edgeMap = CurrentMapName();
                    edgeStuck.clear();
                }
                if (++edgeStuck[{ea, eb}] >= 3 && g_edgePenalty[{ea, eb}] < 1e6f) {
                    g_edgePenalty[{ea, eb}] += 1e6f;
                    const float dz = g_nodes[eb].p.Z - g_nodes[ea].p.Z;
                    if (fabsf(dz) > 300.f) g_edgePenalty[{eb, ea}] += 1e6f;
                    SaveBadEdge(ea, eb);
                    Log("autopilot: edge %s -> %s (dz %.0f) stuck on %d times: left out of the routes on this map (saved)",
                        g_nodes[ea].ref.Valid() ? ObjectName(g_nodes[ea].ref.a).c_str() : "?", g_nodes[eb].ref.Valid() ? ObjectName(g_nodes[eb].ref.a).c_str() : "?",
                        dz, edgeStuck[{ea, eb}]);
                }
            }
            // A waypoint far overhead (more up than across, over 140 uu) with no ladder/lift/jump node: not
            // reachable on foot. Leave that node out of the routes here and plan again at once.
            if (g_wp < g_path.size()) {
                const FVector w = g_path[g_wp];
                const float up = w.Z - p.location.Z;
                if (up > kMaxStepUp && up > Dist2D(w, p.location) * 0.8f && !(b >= 0 && ClimbNode(b))) {
                    if (b >= 0) g_nodePenalty[b] += 1e6f;
                    Log("autopilot: waypoint %s is %.0f uu overhead (%.0f across), no ladder or lift: %s left out, re-planning",
                        V3(w).c_str(), up, Dist2D(w, p.location), b >= 0 && g_nodes[b].ref.Valid() ? ObjectName(g_nodes[b].ref.a).c_str() : "(no node)");
                    Plan(p, g_target, "waypoint overhead");
                }
            }
        }
        Log("autopilot: stuck at %s (moved %.0f uu in %.1f s) going to waypoint %u/%u %s -> %s", V3(p.location).c_str(),
            moved, win, static_cast<unsigned>(g_wp), static_cast<unsigned>(g_path.size()),
            g_wp < g_path.size() ? V3(g_path[g_wp]).c_str() : "-", g_target.name.c_str());
    }
    g_stuckTime += win;
    const float s = g_stuckTime;
    auto at = [&](int tier, float t) { return g_tier < tier && s >= t; };
    // Coordinator 12:34 (PvP, "one is stuck behind a door"): stuck 3 s within 200 uu of a door or door-like actor:
    // use it (controller Use, then DispatchOnUsedEvents on it); still stuck 3 s later: ask the host for another spawn.
    if (AutoCombatPvpFight() && s >= 3.f) {
        static float usedAt = -1e9f;
        static void* usedDoor = nullptr;
        void* door = GateNear(p.location, 200.f);
        if (!door) door = DoorishNearSegment(p.location, p.location, 200.f);
        if (door && g_now - usedAt > 8.f) {
            usedAt = g_now;
            usedDoor = door;
            const bool u1 = CallFunction(p.controller, L"Use");
            const bool u2 = CallFunction(p.controller, L"DispatchOnUsedEvents", &door, sizeof(door));
            Log("autopilot: PvP: stuck %.1f s at door %s (%s): use -> %d/%d", s, ObjectName(door).c_str(), ClassName(door).c_str(), u1, u2);
        } else if (usedDoor && g_now - usedAt > 3.f && g_now - usedAt < 8.f) {
            usedDoor = nullptr;
            ArenaReportStuck("autopilot: PvP: still stuck at a closed door 3 s after using it");
            ResetStuck(p.location);
            return;
        }
    }
    // Shift 25 open item (5-Hephaestus, 04:33-04:40: the host stopped at x 3556, 650 uu short of ToRyanDoor1, twice;
    // every unstuck tier refused to act because "door-like LoadRoomDoor0 within 300 uu", and nothing ever used that
    // door): in the campaign too, stuck 3 s within 250 uu of a CLOSED door-like usable (not a ShockDoor) -> use it once
    // per 8 s, as a player presses Use on it. An open one is never used (a use would close it).
    // The same stop, root cause (2026-12-24 20:08 retest): LoadRoomDoor0 'BulkheadEntranceDoor' is not usable; it is
    // opened by its level-start script (TransitionBulkheadStart, MessageLevelStarted: ActionPlayAnimation
    // LoadRoomDoor_OPEN, then the held pose LoadRoomDoor_OPENED). After a mid-level save load that message never
    // comes, the door stands in its closed pose and its collision blocks the way to the exit. Stuck beside such a
    // door: run only that script's own ..._OPENED animation action on it (not the script: it also starts the level
    // change chain). Any role, logged SYNC REPAIR, once per door per load.
    if (s >= 3.f) {
        static std::set<void*> repaired;
        static std::string repMap;
        if (repMap != g_map) repaired.clear(), repMap = g_map;
        void* door = DoorishNearSegment(p.location, p.location, 300.f);
        if (door && HasI(ClassName(door), "LoadRoomDoor") && repaired.insert(door).second) {
            const std::string label = GetNameProp(door, "Label");
            int ran = 0;
            for (void* sc : FindObjectsOfClass("Script", "", 20000))
                for (void* act : ObjArray(sc, "Actions"))
                    if (act && ClassName(act) == "ActionPlayAnimation" && GetNameProp(act, "TargetLabel") == label) {
                        const std::string anim = GetNameProp(act, "Animation");
                        if (anim.size() < 7 || anim.compare(anim.size() - 7, 7, "_OPENED") != 0) continue;
                        uint8_t parms[16] = {};
                        const int sz = FunctionParmsSize(act, L"execute");
                        const bool ok = CallFunction(act, L"execute", parms, sz > 0 && sz <= 16 ? static_cast<size_t>(sz) : 0);
                        ++ran;
                        Log("autopilot: SYNC REPAIR: %s ('%s') stands closed after a save load: played %s from %s -> %d", ObjectName(door).c_str(),
                            label.c_str(), anim.c_str(), ObjectName(sc).c_str(), ok);
                    }
            if (!ran) Log("autopilot: stuck beside %s ('%s'): no ..._OPENED animation action for it", ObjectName(door).c_str(), label.c_str());
        }
    }
    if (!AutoCombatPvpFight() && g_role == Role::Objective && s >= 3.f) {
        static float usedAt = -1e9f;
        void* door = DoorishNearSegment(p.location, p.location, 250.f);
        if (door && !IsA(door, "ShockDoor") && !DoorishOpen(door) && g_now - usedAt > 8.f) {
            usedAt = g_now;
            const bool u1 = CallFunction(p.controller, L"Use");
            const bool u2 = CallFunction(p.controller, L"DispatchOnUsedEvents", &door, sizeof(door));
            ++g_doorishUses[door];
            Log("autopilot: stuck %.1f s beside closed door-like %s (%s): used it (use %d/%d, #%d), now %s", s, ObjectName(door).c_str(),
                ClassName(door).c_str(), u1, u2, g_doorishUses[door], DoorishOpen(door) ? "open" : "closed");
        }
    }
    // Shift 15 (22:29:38, extra Guest3 died silently 5 s after joining, its last line "unstuck ... reached tier 4"):
    // no escalation past tier 3 (and none for followers) in the first 15 s after a load or join.
    if (g_pawnAge < 15.f && (g_tier >= 3 || g_role == Role::Follow)) return;
    if (g_role == Role::Follow && at(4, 3.f)) {
        g_tier = 4;
        return;  // handled by the follow logic (teleport to the host)
    }
    if (at(1, 1.f)) {
        g_tier = 1;
        // Shift 9 (18:31, Kyburz's crawl space): the host pushed at a low gap standing up, then ghosted. Crouch
        // first, before any ghost or teleport; progress while crouched keeps the crouch (see the crouch clock).
        SetCrouch(p.pawn, p.controller, true);
        g_crouchLeft = 2.f;
        g_crouchFrom = p.location;
        Log("autopilot: unstuck tier 1: re-path (penalizing the blocked edge) and crouch for 2 s");
        BreakBlockageAhead(p);
        Penalize("tier1");
        Plan(p, g_target, "after getting stuck");
    } else if (at(2, 2.f)) {
        g_tier = 2;
        const bool pressed = SetBoolProp(p.controller, "bPressedJump", true);
        bool kicked = false;
        if (p.physics == kPhysWalking) {
            float jz = FloatProp(p.pawn, "JumpZ", 420.f);
            if (!(jz > 100.f && jz < 2000.f)) jz = 420.f;
            FVector v{};
            VecProp(p.pawn, "Velocity", v);
            v.Z = jz;
            kicked = ActorSetPhysics(p.pawn, kPhysFalling) && SetVecProp(p.pawn, "Velocity", v);
        }
        Log("autopilot: unstuck tier 2: jump (bPressedJump %d, velocity kick %d)", pressed, kicked);
    } else if (at(3, 3.f)) {
        g_tier = 3;
        const bool ok = SetCrouch(p.pawn, p.controller, true);
        g_crouchLeft = 1.5f;
        g_crouchFrom = p.location;
        Log("autopilot: unstuck tier 3: crouch-walk for 1.5 s (%d)", ok);
    } else if (g_tier == 3 && s >= 4.f && DropOptionalTarget("one unstuck cycle (re-path, jump, crouch) did not help")) {
        ResetStuck(p.location);
    // Only the stretch a tier-4/5 step can cover (400/500 uu, + margin): a door further along the
    // path is not skipped by a short step, and checking 1200 uu froze the pawn on a snag 700 uu
    // before a sealed door (3-Arcadia ScienceDoors2, bOpenable 0) with tiers 1-3 only, for good.
    } else if (g_tier < 7 && s >= 4.5f && HandleGateAhead(p, 600.f, "teleport/ghost")) {
        g_tier = 0;  // a door: no teleport or ghost through it
    } else if (false && at(4, 4.5f) && GateNear(p.location, 300.f)) {
        // Off since 14:45: the tier-4 step follows the path, and HandleGateAhead above already stops
        // any step whose path crosses a door's plane; a step beside a door is plain geometry.
        g_tier = 5;  // no teleport step and no ghost next to a door
        Log("autopilot: unstuck tier 4/5: no teleport or ghost: door %s within 300 uu", ObjectName(GateNear(p.location, 300.f)).c_str());
        Penalize("door-near");
        Plan(p, g_target, "no hop next to a door");
    } else if (at(4, 4.5f) && CrawlSpaceNear(p.location, 300.f)) {
        g_tier = 4;
        void* h = CrawlSpaceNear(p.location, 300.f);
        if (++g_crawlTries[h] <= 3) {
            g_crawlLeft = 8.f;
            SetCrouch(p.pawn, p.controller, true);
            g_crouchLeft = 1.5f;
            g_crouchFrom = p.location;
            Log("autopilot: crawling through %s (try %d/3): crouched, following the path for up to 8 s towards %s", ObjectName(h).c_str(),
                g_crawlTries[h], g_wp < g_path.size() ? V3(g_path[g_wp]).c_str() : "-");
            ResetStuck(p.location);
        } else {
            g_crawlTries[h] = 0;
            Log("autopilot: crawling through %s failed 3 times: re-path", ObjectName(h).c_str());
            Penalize("crawl");
            Plan(p, g_target, "crawl space did not work");
        }
    } else if (at(4, 4.5f) && g_wp < g_path.size() && DoorBlocksCheatMove(p.location, g_path[g_wp])) {
        g_tier = 4;
        Log("autopilot: unstuck tier 4: no teleport: door-like %s within 300 uu of the step",
            ObjectName(DoorBlocksCheatMove(p.location, g_path[g_wp])).c_str());
        Penalize("door-near");
        Plan(p, g_target, "no step next to a door");
    } else if (at(4, 4.5f) && !CheatBudgetOk(400.f, "tier-4 step") && !UnwedgeAllowed(p)) {
        g_tier = 4;
        if (!DropOptionalTarget("cheat budget spent")) {
            // Shift 11 (user: "the bots aren't doing any of the objectives"): the objective is kept. The edge being
            // walked is left out (a start edge: its node made dearer) and the route planned again on foot.
            const int a = g_wp > 0 && g_wp - 1 < g_pathNodes.size() ? g_pathNodes[g_wp - 1] : -1;
            const int b = g_wp < g_pathNodes.size() ? g_pathNodes[g_wp] : -1;
            if (a >= 0 && b >= 0) g_edgePenalty[{a, b}] += 1e6f;
            else if (b >= 0) g_nodePenalty[b] += 3000.f;
            Log("autopilot: cheat budget spent: %s -> %s left out, re-planning on foot (target kept: %s)",
                a >= 0 && g_nodes[a].ref.Valid() ? ObjectName(g_nodes[a].ref.a).c_str() : "(start)",
                b >= 0 && g_nodes[b].ref.Valid() ? ObjectName(g_nodes[b].ref.a).c_str() : "(end)", g_target.name.c_str());
            ClearPath();
            Plan(p, g_target, "cheat budget spent");
            ResetStuck(p.location);
            return;
        }
    } else if (at(4, 4.5f)) {
        g_tier = 4;
        const FVector step0 = p.location;
        const float m = StepAlongPath(p, 400.f, false);
        NoteCheatMove(step0, ActorLoc(p.pawn), "tier 4 step");
        // Shift 15: a 0 uu "step" (no room along the path) is no move: it no longer spends the cheat budget
        // (22:31-22:34 the host spent its 3 moves/60 s on 0 uu steps, then had none left).
        if (Dist(step0, ActorLoc(p.pawn)) > 1.f) CheatSpent(Dist(step0, ActorLoc(p.pawn)));
        Log("autopilot: unstuck tier 4: CHEAT short collision-checked teleport along the path (no door plane crossed): %.0f uu%s", m,
            GateNear(p.location, 300.f) ? " (a door is within 300 uu, not crossed)" : "");
        if (m >= 40.f && g_set.move == 0 && moved < 2.f) {
            // Velocity steering did nothing at all, but stepping works: count it.
            if (++g_noSlideEpisodes >= 3) {
                g_set.move = 1;
                g_stepUntil = g_now + 60.f;
                g_noSlideEpisodes = 0;
                Log("autopilot: velocity steering seems to have no effect here (3 times); step moves for 60 s");
            }
        }
    } else if (at(5, 6.5f)) {
        g_tier = 5;
        if (void* gd = GateNear(p.location, 300.f)) {
            Log("autopilot: unstuck tier 5: no ghost: door %s ('%s') within 300 uu", ObjectName(gd).c_str(), FullNameProp(gd, "Label").c_str());
            Penalize("door-near");
            Plan(p, g_target, "no ghost next to a door");
        } else if (void* lg = LockedGateNear(p.location, 1200.f)) {
            Log("autopilot: unstuck tier 5: no ghost: locked %s ('%s') within 1200 uu", ObjectName(lg).c_str(), FullNameProp(lg, "Label").c_str());
            Penalize("lockedgate-near");
            // 2026-12-24 (2-SubBay PadlockDoor1): the locked door's unlock script waits for a story breakable (Padlock1
            // breaks on damage): go break it (the story-breakable hit on arrival) instead of re-planning around the door.
            std::string unlScripts;
            void* brk = nullptr;
            for (void* u : GateUnlockers(lg, unlScripts))
                if (u && g_breakable.count(u) && ActorLive(u) && g_breakHits[u] < 4 && Dist(ActorLoc(u), p.location) < 2500.f) brk = u;
            if (brk && g_target.actor.a != brk) {
                Log("autopilot: locked %s waits for story breakable %s ('%s', script %s): breaking it", ObjectName(lg).c_str(), ObjectName(brk).c_str(),
                    FullNameProp(brk, "Label").c_str(), unlScripts.c_str());
                g_target = Target{};
                g_target.kind = TKind::Explore;
                g_target.actor = MakeRef(brk);
                g_target.loc = ActorLoc(brk);
                g_target.name = ObjectName(brk) + " (" + ClassName(brk) + ", story breakable that unlocks " + ObjectName(lg) + ")";
                g_target.key = "break:" + ObjectName(brk);
                g_targetSince = g_now;
                ClearPath();
            }
            Plan(p, g_target, "no ghost near a locked door");
        } else if (void* dd = DoorBlocksCheatMove(p.location, g_wp < g_path.size() ? g_path[g_wp] : p.location)) {
            // Shift 19 (02:21:37): a ghost toward GathererDoorDouble0 itself (its own nav node, the door open) started
            // 345 uu away; only closed gates were checked along the hop. Any door at the hop's end counts too.
            Log("autopilot: unstuck tier 5: no ghost: door-like %s (%s) within 300 uu of the hop", ObjectName(dd).c_str(), ClassName(dd).c_str());
            Penalize("door-near");
            Plan(p, g_target, "no ghost next to a door");
        } else if (void* sb = StoryBlockerNearSegment(p.location, g_wp < g_path.size() ? g_path[g_wp] : p.location, 250.f)) {
            // 2026-12-24 (pass 2, 2-Fisheries): the host ghosted past IceMeltable_Spill3 (3 casts did not melt it), so
            // the guest, whose leash never crosses a story blocker, was left 5000 uu behind the ice
            Log("autopilot: unstuck tier 5: no ghost: story blocker %s ('%s') on the hop", ObjectName(sb).c_str(), FullNameProp(sb, "Label").c_str());
            Penalize("storyblocker-near");
            Plan(p, g_target, "no ghost across a story blocker");
        } else if (CheatBudgetOk(400.f, "tier-5 ghost")) {
            StartGhost(p);
        }
    } else if (at(6, 10.f)) {
        g_tier = 6;
        void* u = NearbyUsable(p, 400.f, true);
        Log("autopilot: unstuck tier 6: use nearby usable -> %s", u ? ObjectPath(u).c_str() : "none in 400 uu");
        if (u) StartUse(u, "unstuck");
    } else if (at(7, 13.f)) {
        g_tier = 7;
        Penalize("tier7");
        // Only a short, collision-checked step to a real path node of a planned route (16:17:40
        // 5-Hephaestus rule incident: a "direct" path to LevelInfo0 made this jump 2,300 uu to the
        // world origin). Never a target's raw location, never over 400 uu.
        const bool nodePath = g_wp < g_path.size() && g_pathSrc != "direct" && !g_pathSrc.empty();
        const FVector to = nodePath ? g_path[g_wp] : p.location;
        const float d = Dist(p.location, to);
        if (!nodePath || d > 400.f || (fabsf(to.X) < 1.f && fabsf(to.Y) < 1.f && fabsf(to.Z) < 1.f)) {
            Log("autopilot: unstuck tier 7: no teleport (%s, %.0f uu)", nodePath ? "next node too far" : "no planned node path", d);
        } else {
            if (HandleGate(p, p.location, to, "tier 7 teleport")) return;
            if (void* dd = DoorBlocksCheatMove(p.location, to)) {
                Log("autopilot: unstuck tier 7: no step: door-like %s (%s) within 300 uu of the line", ObjectName(dd).c_str(), ClassName(dd).c_str());
                Penalize("door-near");
                Plan(p, g_target, "no step next to a door");
                return;
            }
            if (!CheatBudgetOk(d, "tier-7 step")) return;
            const bool ok = ApMove(p.pawn, Up(to, 40.f), false);
            if (ok) CheatSpent(d);
            if (g_wp + 1 < g_path.size()) ++g_wp;
            Log("autopilot: unstuck tier 7: CHEAT collision-checked step to the next path node %s, %.0f uu -> %d (no closed door on the way)",
                V3(to).c_str(), d, ok);
        }
    } else if (at(8, 20.f)) {
        g_tier = 8;
        Blacklist(g_target.key, 180.f, "stuck for 20 s");
        if (g_target.key == g_explKey) g_explKey.clear();
        g_target = Target{};
        ClearPath();
        ResetStuck(p.location);
    }
}

// ---- follow (guest) ----------------------------------------------------------------------------------
bool HostState(PlayerState& out);
// Co-op wait (2026-12-25): a dead host on a level with no Vita-Chamber spectates until a teammate finishes the level.
// A following guest would stand by the host's corpse, so while the host is down in this map the guest's autopilot runs
// the objective itself (the quest is synced), and goes back to following once the host is alive again.
bool g_hostDownTakeover = false;
void HostDownTakeover(const LocalPlayer& p) {
    if (IsHost() || !g_leader.empty() || !p.pawn || FloatProp(p.pawn, "Health", 0.f) <= 0.f) return;
    PlayerState host;
    const bool have = HostState(host) && host.ageMs < 3000 && host.map == g_map;
    const bool down = have && (host.flags & kPlayerDead);
    if (!g_hostDownTakeover && g_role == Role::Follow && down) {
        g_hostDownTakeover = true;
        g_role = Role::Objective;
        g_target = Target{};
        ClearPath();
        Log("autopilot: the host is down on '%s' (co-op wait): this player runs the objective until the host is back", g_map.c_str());
    } else if (g_hostDownTakeover && (!have || !down)) {
        g_hostDownTakeover = false;
        PickRole();
        g_target = Target{};
        ClearPath();
        Log("autopilot: the host is %s: back to role %s", have ? "alive again" : "gone from this map",
            g_role == Role::Follow ? "follow" : "objective");
    }
}
bool HostState(PlayerState& out) {
    auto remotes = RemotePlayers();
    const PlayerState* best = nullptr;
    if (!g_leader.empty()) {  // leader mode: the leader (by name), else nobody (hold position)
        for (auto& r : remotes)
            if (EqI(r.name, g_leader) && r.ageMs < 3000 && !(r.flags & kPlayerDead)) best = &r;
        if (!best) {
            static float said = -1e9f;
            if (g_now - said > 30.f) {
                said = g_now;
                Log("leader: '%s' not connected, stale or dead: holding position", g_leader.c_str());
            }
            return false;
        }
        out = *best;
        return true;
    }
    for (auto& r : remotes)
        if (r.id == 0) best = &r;
    if (!best && !remotes.empty()) best = &remotes.front();
    if (!best) return false;
    out = *best;
    return true;
}
// ---- breadcrumbs (shift 13) -------------------------------------------------------------------------
// User (21:05): "the guest isn't keeping up", "it keeps missing the stairs": A* to the host's moving position
// re-planned every second from waypoint 0 and picked 8,000 uu routes around the floor. Each copy records the
// host's walked positions (every 150 uu, PHYS_Walking only; the follower from the host's network updates, the
// host its own). The follower walks that trail: the same doors, stairs and crouches the host took. A* only
// to rejoin it. A jump of over 800 uu or a near-vertical move (lift, ladder, fall) starts a new trail.
std::deque<FVector> g_trail;
std::deque<uint8_t> g_trailFlags;  // per point: 1 = the leader was crouched (a vent / crawl space)
std::string g_trailMap;
bool g_trailWarp = false;  // a teleport/ghost-sized jump since the last trail point
std::vector<uint8_t> g_pathFlags;  // trail flags of g_path's waypoints (follower on the trail)
void TrailClear() {
    g_trail.clear();
    g_trailFlags.clear();
}
// Shift 13: the trail is kept in <game dir>\coop_trail_<host|guest>_<map>.txt (written every 5 s) and read back after a
// restart, so a way the leader took before the restart (the 5-Ryan vent) is still known.
std::wstring GameDir();
std::wstring TrailFile(const std::string& map) {
    return GameDir() + L"\\coop_trail_" + LocalFileTag() + L"_" + std::wstring(map.begin(), map.end()) + L".txt";
}
void TrailLoad(const std::string& map) {
    FILE* fp = _wfopen(TrailFile(map).c_str(), L"r");
    if (!fp) return;
    FVector v{};
    int f = 0;
    while (fscanf(fp, "%f %f %f %d", &v.X, &v.Y, &v.Z, &f) == 4) {
        g_trail.push_back(v);
        g_trailFlags.push_back(static_cast<uint8_t>(f));
    }
    fclose(fp);
    Log("autopilot: trail: %u point(s) of %s read back from before the restart", static_cast<unsigned>(g_trail.size()), map.c_str());
}
void TrailSave() {
    static float at = -1e9f;
    if (g_now - at < 5.f || g_trailMap.empty()) return;
    at = g_now;
    if (FILE* fp = _wfopen(TrailFile(g_trailMap).c_str(), L"w")) {
        for (size_t i = 0; i < g_trail.size(); ++i) fprintf(fp, "%.0f %.0f %.0f %d\n", g_trail[i].X, g_trail[i].Y, g_trail[i].Z, g_trailFlags[i]);
        fclose(fp);
    }
}
void TrailRecord(const FVector& at, uint8_t physics, const std::string& map, bool crouched) {
    static uintptr_t s_lvlSwap14 = 0;  // same-map reloads too (see LevelSwapped)
    if (LevelSwapped(s_lvlSwap14) | (map != g_trailMap)) {
        TrailClear();
        g_trailMap = map;
        TrailLoad(map);
    }
    TrailSave();
    // Between two consecutive samples (any physics): over 250 uu, mostly sideways, faster than 900 uu/s.
    {
        static FVector lastAt{};
        static float lastT = -1e9f;
        const float dt = g_now - lastT, step = Dist(lastAt, at);
        if (dt > 0.f && dt < 0.6f && step > 250.f && step / dt > 900.f && fabsf(at.Z - lastAt.Z) < 0.7f * step) g_trailWarp = true;
        lastAt = at;
        lastT = g_now;
        // 1-Welcome PlasmidOD: the host was moved by the script for 2 min (stagger, fall over the gallery railing) in
        // non-walking physics; the next walking point was 560 uu below, past the railing, and the follower pushed at
        // the railing. Over 2 s off walking physics (not a short jump or fall) = a scripted move: a new trail.
        static float offSince = -1.f;
        if (physics != kPhysWalking) {
            if (offSince < 0.f) offSince = g_now;
        } else {
            if (offSince >= 0.f && g_now - offSince > 2.f) g_trailWarp = true;
            offSince = -1.f;
        }
    }
    if (physics != kPhysWalking) return;
    if (!g_trail.empty()) {
        const float d = Dist(g_trail.back(), at);
        // Crouched (vent, crawl space): a point every 75 uu, so the follower keeps to the narrow way.
        if (d < (crouched ? 75.f : 150.f)) return;
        const float dz = fabsf(at.Z - g_trail.back().Z);
        // A jump of over 800 uu (load, respawn) or a long near-vertical move (lift, ladder) starts a new trail. A short
        // climb (into a vent: under 300 uu) stays on it; the follower jumps there (FollowPath's ledge jump).
        // A drop (21:31:20, 5-Ryan: the leader jumped 574 uu down out of the vent) stays on the trail: the follower walks
        // off the same edge (a fall, no teleport).
        const bool up = at.Z > g_trail.back().Z;
        // 2026-12-23 (1-Welcome lobby): a 400 uu cheat teleport across a pit stayed on the trail (under 800 uu), and the
        // follower tried to walk that line over the pit for minutes. Faster than any walk or fall = a teleport or ghost.
        const bool warp = g_trailWarp;
        if (warp || d > (up ? 800.f : 1500.f) || (up && d > 300.f && dz > 100.f && dz > 1.5f * Dist2D(at, g_trail.back()))) {
            Log("autopilot: trail: host moved %.0f uu (%.0f up/down) at once (load, respawn, lift, ladder?): new trail from %s", d, dz,
                V3(at).c_str());
            TrailClear();
        }
    }
    g_trail.push_back(at);
    g_trailFlags.push_back(crouched ? 1 : 0);
    g_trailWarp = false;
    while (g_trail.size() > 800) {
        g_trail.pop_front();
        g_trailFlags.pop_front();
    }
}
void TrailTick(const LocalPlayer& p) {
    if (g_role == Role::Follow) {
        PlayerState host;
        if (HostState(host) && host.ageMs < 3000 && host.map == g_map && !(host.flags & kPlayerDead))
            TrailRecord(host.location, host.physics, host.map, (host.flags & kPlayerCrouched) != 0);
    } else if (IsHost() && p.pawn) {
        TrailRecord(p.location, static_cast<uint8_t>(p.physics), g_map, GetBoolProp(p.pawn, "bIsCrouched") == 1);
    }
}
// The trail point nearest to `at` on its floor (dz under 120 uu), or -1.
int TrailNearest(const FVector& at, float maxDist) {
    int best = -1;
    float bd = maxDist;
    for (size_t i = 0; i < g_trail.size(); ++i) {
        if (fabsf(g_trail[i].Z - at.Z) > 120.f) continue;
        const float d = Dist2D(g_trail[i], at);
        if (d < bd) {
            bd = d;
            best = static_cast<int>(i);
        }
    }
    return best;
}
// Follower: on the trail (a point within 350 uu on this floor) -> the path is the trail from the next point on,
// ending at the host. The trail behind is dropped. False when off the trail.
bool FollowTrail(const LocalPlayer& p, const PlayerState& host) {
    if (g_trailMap != g_map || g_trail.size() < 2) return false;
    const int i = TrailNearest(p.location, 350.f);
    if (i < 0) return false;
    for (int k = 0; k < i; ++k) {
        g_trail.pop_front();
        g_trailFlags.pop_front();
    }
    ClearPath();
    g_planAt = g_now;
    g_pathGoal = host.location;
    for (size_t k = 1; k < g_trail.size(); ++k) {
        g_path.push_back(g_trail[k]);
        g_pathNodes.push_back(-1);
        g_pathFlags.push_back(g_trailFlags[k]);
    }
    g_path.push_back(host.location);
    g_pathNodes.push_back(-1);
    g_pathFlags.push_back((host.flags & kPlayerCrouched) ? 1 : 0);
    g_pathSrc = "trail";
    FVector prev = p.location;
    for (auto& w : g_path) {
        g_pathLen += Dist(prev, w);
        prev = w;
    }
    return true;
}
// Host: how far a player at `at` is behind along the host's own trail (straight distance when not on it).
float TrailBehind(const FVector& at, const FVector& hostAt) {
    // Shift 15 (22:11:34, 6-Resi): the host fought in circles, its trail looped, and the guest 966 uu away stood
    // next to an early trail point: "11427 uu behind", and the host held 96 s for nothing. Now the LATEST trail
    // point near the follower counts, and a follower close on the same floor is not behind.
    if (Dist(at, hostAt) < 1500.f && fabsf(at.Z - hostAt.Z) < 200.f) return Dist(at, hostAt);
    int i = -1;
    if (g_trailMap == g_map)
        for (int k = static_cast<int>(g_trail.size()) - 1; k >= 0; --k)
            if (fabsf(g_trail[k].Z - at.Z) <= 120.f && Dist2D(g_trail[k], at) < 600.f) {
                i = k;
                break;
            }
    if (i < 0) return Dist(at, hostAt);
    float len = Dist(at, g_trail[i]);
    for (size_t k = i; k + 1 < g_trail.size(); ++k) len += Dist(g_trail[k], g_trail[k + 1]);
    return len + Dist(g_trail.back(), hostAt);
}
// Host (objective role, not fighting): the follower bot ('Guest') over 2500 uu behind on the trail for 20 s ->
// hold still until it is within 1200 uu (at most 90 s, then 60 s without waiting). The laptop player is never
// waited for.
bool g_hostWaitActive = false;  // HostWaitForFollower is holding the host (progress watchdog pause)
extern bool g_escortActive;
bool HostWaitForFollower(const LocalPlayer& p) {
    if (g_escortActive || FontaineNow(p)) {  // shift 20: nor does the Fontaine fight  // shift 19 (coordinator): the escort does not wait; a follower left behind travels along
        g_hostWaitActive = false;
        return false;
    }
    static float farSince = -1.f, waitSince = -1.f, noWaitUntil = -1e9f;
    // Shift 19 (7-Science 02:05-02:10): the guest wedged behind ScienceDoors53 and the host held 90 s, walked 60 s,
    // held 90 s again. After a hold that ran out, no more holds on this map until the follower catches up (it gets
    // the normal unstuck tiers, and it travels with the host at the level change).
    static std::string waivedMap;
    float behind = -1.f;
    for (const PlayerState& r : RemotePlayers())
        if (r.name == "Guest" && r.map == g_map && r.ageMs < 3000 && !(r.flags & kPlayerDead))
            behind = std::max(behind, TrailBehind(r.location, p.location));
    if (waitSince < 0.f && waivedMap == g_map) {
        if (behind >= 0.f && behind < 1200.f) {
            waivedMap.clear();
            Log("autopilot: host waits again from now on (the follower caught up)");
        }
        return false;
    }
    if (waitSince >= 0.f) {
        const char* end = behind < 0.f ? "follower gone" : behind < 1200.f ? "follower caught up" : g_now - waitSince > 90.f ? "90 s passed" : nullptr;
        if (end) {
            Log("autopilot: host wait over after %.0f s (%s, %.0f uu behind)", g_now - waitSince, end, behind);
            waitSince = -1.f;
            g_hostWaitActive = false;
            farSince = -1.f;
            noWaitUntil = g_now + 60.f;
            if (behind >= 1200.f) {
                waivedMap = g_map;
                Log("autopilot: host stops holding for the follower on %s (wedged %.0f uu behind): the objective goes on", g_map.c_str(), behind);
            }
            return false;
        }
        return true;
    }
    if (behind < 2500.f || g_now < noWaitUntil) {
        farSince = -1.f;
        return false;
    }
    if (farSince < 0.f) farSince = g_now;
    if (g_now - farSince < 20.f) return false;
    waitSince = g_now;
    Log("autopilot: host waits: the follower is %.0f uu behind on the trail for 20 s (holding until within 1200 uu, at most 90 s)", behind);
    g_hostWaitActive = true;
    return true;
}
// ---- main ---------------------------------------------------------------------------------------------
bool Arrived(const LocalPlayer& p, const Target& t) {
    if (t.zone && ZoneOf(p.pawn) == t.zone) return true;
    // A gate unlocker that is a trigger (TriggerRadius: fires on touch within its radius).
    if (t.key.rfind("gate:", 0) == 0 && t.actor.Valid() && !t.usable &&
        Dist2D(p.location, ActorLoc(t.actor.a)) < std::max(150.f, TriggerReach(t.actor.a)) && fabsf(p.location.Z - ActorLoc(t.actor.a).Z) < 300.f)
        return true;
    if (t.actor.Valid() && g_breakable.count(t.actor.a) && Dist(p.location, t.loc) < 600.f) return true;
    // A breakable (ice, debris) that opens a gate: in reach of a plasmid when in view within 1000 uu (4-Recreation
    // 13:56-13:59: the IceMeltScript ice above FrozenTunnelDoor3 sat on a ledge 660 uu away for 3 minutes).
    if (t.actor.Valid() && (g_breakable.count(t.actor.a) || (t.key.rfind("gate:", 0) == 0 && IsA(t.actor.a, "ReactiveActor") && !IsUsableObject(t.actor.a))) &&
        Dist(p.location, ActorLoc(t.actor.a)) < 1000.f && Visible(p.pawn, EyeOf(p), ActorLoc(t.actor.a)))
        return true;
    // A photo subject: close enough for the camera and in plain view.
    if (t.key.rfind("photo:", 0) == 0 && t.actor.Valid() && Dist(p.location, ActorLoc(t.actor.a)) < 650.f &&
        Visible(p.pawn, EyeOf(p), PhotoAim(t.actor.a)))
        return true;
    if (t.actor.Valid() && g_qnameCands.count(t.actor.a) && IsA(t.actor.a, "InPlayerViewTrigger") &&
        (GetBoolProp(t.actor.a, "enabled") != 1 || (Dist(p.location, ActorLoc(t.actor.a)) < 600.f && Visible(p.pawn, EyeOf(p), ActorLoc(t.actor.a)))))
        return true;
    if (t.actor.Valid() && g_qnameCands.count(t.actor.a) && IsA(t.actor.a, "TriggerRadius") &&
        Dist2D(p.location, ActorLoc(t.actor.a)) < std::max(150.f, TriggerReach(t.actor.a)) && fabsf(p.location.Z - ActorLoc(t.actor.a).Z) < 300.f)
        return true;
    // Fontaine in his chair: at his drain marker (the game allows 80 uu).
    if (t.actor.Valid() && t.name.find(" -> drain ") != std::string::npos) return Dist2D(p.location, t.loc) < 70.f && fabsf(p.location.Z - t.loc.Z) < 150.f;
    if (t.key.rfind("sister:", 0) == 0 && t.actor.Valid()) {  // she moves: her position now, and close (the prompt needs it)
        const FVector g = ActorLoc(t.actor.a);
        return Dist2D(p.location, g) < 85.f && fabsf(p.location.Z - g.Z) < 150.f;
    }
    // Loot in reach (a container's origin is often inside the furniture).
    if ((t.key.rfind("loot:", 0) == 0 || t.key.rfind("storyloot:", 0) == 0) && Dist2D(p.location, t.loc) < g_set.useRadius && fabsf(p.location.Z - t.loc.Z) < 200.f) return true;
    if (t.volume && t.actor.Valid() && FunctionParmsSize(t.actor.a, L"Encompasses") == 8) {
        uint8_t parms[8] = {};
        void* pawn = p.pawn;
        memcpy(parms, &pawn, 4);
        if (CallFunction(t.actor.a, L"Encompasses", parms, sizeof(parms)) && (parms[4] & 1)) return true;
    }
    // A one-shot story trigger that has fired is done, wherever the pawn is.
    if (t.volume && t.actor.Valid() && (t.kind == TKind::Explore) && !g_qnameCands.count(t.actor.a) && !TriggerPending(t.actor.a)) return true;
    const float r = t.usable ? g_set.useRadius : g_set.arrive;
    if (Dist2D(p.location, t.loc) < r && fabsf(p.location.Z - t.loc.Z) < 150.f) return true;
    // A volume's location is its brush origin, often below/above where the pawn can stand: close on XY
    // counts (the pawn walked through its column).
    return t.volume && Dist2D(p.location, t.loc) < 170.f && fabsf(p.location.Z - t.loc.Z) < 400.f;
}

// Actor.TakeDamage(DamageStimuliSet, CritChance, Damager, HitLocation, HitNormal, HitImpulseDirection,
// EffectEventName, DamageAttenuation, ...) with the local pawn as the damager.
std::string DamageActor(const LocalPlayer& p, void* o, const char* setName, float atten, void* damager) {
    if (!o) return "no such actor";
    if (AutoCombatAtlasSafe() && IsA(o, "Atlas")) return "refused (atlassafe: Fontaine is never hit)";
    void* stim = CombatStimuliSet(setName, p.pawn);
    // 2026-12-24 (2-SubBay Padlock0): TKFragGrenadeStimuliSet is not loaded in every level; fall back to the wrench,
    // then a bullet (what a player breaks a padlock with).
    for (const char* alt : {"WrenchStimuliSet", "StandardBulletStimuliSet"})
        if (!stim) stim = CombatStimuliSet(alt, p.pawn);
    if (!stim) return std::string("no stimuli set ") + setName;
    const int size = FunctionParmsSize(o, L"TakeDamage");
    if (size <= 0 || size > 128) return "no TakeDamage (" + std::to_string(size) + ")";
    uint8_t parms[128] = {};
    auto put = [&](const char* n, const void* v, size_t len) {
        const int off = FunctionParamOffset(o, L"TakeDamage", n);
        if (off >= 0 && off + static_cast<int>(len) <= size) memcpy(parms + off, v, len);
    };
    const FVector at = ActorLoc(o), normal{0.f, 0.f, 1.f};
    FVector impulse{at.X - p.location.X, at.Y - p.location.Y, at.Z - p.location.Z};
    const float zero = 0.f;
    put("DamageStimuli", &stim, 4);
    put("CritChance", &zero, 4);
    void* dmg = damager ? damager : p.pawn;
    put("Damager", &dmg, 4);
    put("HitLocation", &at, sizeof(at));
    put("HitNormal", &normal, sizeof(normal));
    put("HitImpulseDirection", &impulse, sizeof(impulse));
    put("DamageAttenuation", &atten, 4);
    const float hp0 = FloatProp(o, "Health", -1.f);
    bool ok;
    {
        ModDamageScope scope("a staged test hit (autopilot)");
        ok = CallFunction(o, L"TakeDamage", parms, sizeof(parms));
    }
    const float hp1 = FloatProp(o, "Health", -1.f);
    // The stimuli set can be a stand-in that this actor's resistance set ignores. Scripted damage
    // (what level scripts use) and then ScheduleForDestruction (runs the Destroyed reactions).
    int scripted = -1, sched = -1;
    if (hp1 >= hp0 && !damager && GetBoolProp(o, "bDeleteMe") != 1) {  // a staged hit by another actor: no fallback
        const int ss = FunctionParmsSize(o, L"TakeScriptedDamage");
        if (ss > 0 && ss <= 64) {
            uint8_t sp[64] = {};
            const float amount = 100000.f, one = 1.f;
            for (const char* n : {"DamageType", "DamageStimulusType"}) {
                const int off = FunctionParamOffset(o, L"TakeScriptedDamage", n);
                if (off >= 0) sp[off] = 8;
            }
            for (const char* n : {"DamageAmount", "Amount"}) {
                const int off = FunctionParamOffset(o, L"TakeScriptedDamage", n);
                if (off >= 0) memcpy(sp + off, &amount, 4);
            }
            for (const char* n : {"DamageChance", "Chance"}) {
                const int off = FunctionParamOffset(o, L"TakeScriptedDamage", n);
                if (off >= 0) memcpy(sp + off, &one, 4);
            }
            const int od = FunctionParamOffset(o, L"TakeScriptedDamage", "Damager");
            if (od >= 0) memcpy(sp + od, &p.pawn, 4);
            scripted = CallFunction(o, L"TakeScriptedDamage", sp, sizeof(sp));
        }
        if (FloatProp(o, "Health", -1.f) >= hp0 && GetBoolProp(o, "bDeleteMe") != 1 && GetBoolProp(o, "bHidden") != 1 &&
            FunctionParmsSize(o, L"ScheduleForDestruction") >= 0) {
            uint8_t none[16] = {};
            sched = CallFunction(o, L"ScheduleForDestruction", none, sizeof(none));
        }
    }
    char buf[260];
    snprintf(buf, sizeof(buf), "TakeDamage(%s) parms %d -> %d; health %.1f -> %.1f; scripted %d, ScheduleForDestruction %d; health %.1f, hidden %d, deleted %d",
             ObjectName(stim).c_str(), size, ok, hp0, hp1, scripted, sched, FloatProp(o, "Health", -1.f), GetBoolProp(o, "bHidden"),
             GetBoolProp(o, "bDeleteMe"));
    return buf;
}
// 2026-12-23 (1-Welcome, "Get to higher ground"): the wooden Wel_Blockage in front of the stairs is not a quest
// breakable (the quest says nothing of debris), so the host stood at it and spent ghosts. Stuck with a blockage-like
// reactive actor (Blockage/Debris/Barrier/Boards/Wood) within 250 uu ahead: hit it as the wrench would, at most
// 4 times each (logged). The damage is applied by code (no swing animation), like the story-breakable shortcut.
void BreakBlockageAhead(const LocalPlayer& p) {
    if (!p.pawn) return;
    const FVector ahead = g_wp < g_path.size() ? g_path[g_wp] : g_target.loc;
    float fx = ahead.X - p.location.X, fy = ahead.Y - p.location.Y;
    const float fl = sqrtf(fx * fx + fy * fy);
    if (fl > 1.f) fx /= fl, fy /= fl;
    for (void* o : FindObjectsOfClass("ReactiveActor", "", 100000)) {
        if (ActorLevel(o) != ActorLevel(p.pawn) || IsA(o, "Pawn") || GetBoolProp(o, "bHidden") != 0 || g_breakHits[o] >= 4) continue;
        const FVector l = ActorLoc(o);
        const float dx = l.X - p.location.X, dy = l.Y - p.location.Y, d = sqrtf(dx * dx + dy * dy);
        if (d > 250.f || fabsf(l.Z - p.location.Z) > 200.f || (fl > 1.f && d > 60.f && (dx * fx + dy * fy) / d < 0.f)) continue;
        const std::string what = ClassName(o) + " " + FullNameProp(o, "Label");
        if (!HasI(what, "Blockage") && !HasI(what, "Debris") && !HasI(what, "Barrier") && !HasI(what, "Boards") && !HasI(what, "Wood"))
            continue;
        if (ObjArray(o, "DamagedReactions").empty() && ObjArray(o, "DestroyedReactions").empty() && ObjArray(o, "DiedReactions").empty())
            continue;
        const int n = ++g_breakHits[o];
        Log("autopilot: blockage %s ('%s') in the way, %.0f uu: hit %d with the wrench: %s", ObjectName(o).c_str(),
            FullNameProp(o, "Label").c_str(), d, n, DamageActor(p, o, "WrenchAmmoStimuliSet", 4.f).c_str());
        g_scanAt = -1e9f;
    }
}

bool StartFly(const LocalPlayer& p, const FVector& to, const char* why) {
    const float d = Dist(p.location, to);
    // Only over a short distance: a long flight crosses walls and closed rooms the story opens later.
    // Shift 9: the user's cheat rule allows a short step of at most 400 uu (17:58 a 1,440 uu flight lifted the
    // host out of the core pit onto CoreBombPlatform0).
    if (d <= 400.f && !CheatBudgetOk(d, "ghost-flight")) {
        Penalize("nofly");
        ClearPath();
        return true;
    }
    if (d > 400.f) {
        Log("autopilot: %s: %.0f uu is too far to ghost-fly (max 400); re-planning instead", why, d);
        Penalize("nofly");
        ClearPath();
        return true;
    }
    if (HandleGate(p, p.location, to, "ghost-flight")) return true;
    if (void* dd = DoorBlocksCheatMove(p.location, to)) {
        Log("autopilot: %s: no ghost-flight: door-like %s (%s) within 300 uu of the line; re-planning", why, ObjectName(dd).c_str(),
            ClassName(dd).c_str());
        Penalize("nofly");
        ClearPath();
        return true;
    }
    if (void* lg = LockedGateNear(p.location, 1200.f)) {
        Log("autopilot: %s: no ghost-flight within 1200 uu of locked %s ('%s'); re-planning", why, ObjectName(lg).c_str(),
            FullNameProp(lg, "Label").c_str());
        Penalize("nofly-lockedgate");
        ClearPath();
        return true;
    }
    if (!ExecConsole(L"ghost")) return false;
    g_ghostBudget = d + 100.f;
    g_ghostMoved = 0.f;
    g_ghostFrom = p.location;
    ClearPath();
    g_path.push_back(to);
    g_pathNodes.push_back(-1);
    g_pathSrc = "fly";
    g_pathGoal = g_target.loc;
    g_planAt = g_now;
    g_ghosting = g_flying = true;
    g_ghostLeft = std::min(30.f, d / 350.f + 1.5f);
    Log("autopilot: CHEAT %s: ghost-flying to %s, %.0f uu (%.0f s); no closed door on the line", why, V3(to).c_str(), d, g_ghostLeft);
    return true;
}
void OnArrive(const LocalPlayer& p, Target& t) {
    if (t.key.rfind("loot:vend:", 0) == 0 || t.key.rfind("vendtrip:", 0) == 0) {  // a vending machine (vending.cpp): buy, no screen
        if (t.actor.Valid()) VendingVisit(p, t.actor.a, "autopilot");
        g_blacklist[t.key] = g_now + 300.f;
        g_target = Target{};
        ClearPath();
        return;
    }
    // Close to a story trigger volume on XY but it did not fire (pawn above/below its brush, or the
    // ghost-fly passed through it without collision): enter it the way the engine does when a pawn
    // walks in (TriggerVolume.PawnEnteredVolume / PawnLeavingVolume with this pawn).
    // Same for a level exit volume (2-Fisheries Trigger_ToSubBay: reached by a ghost-flight, Touching
    // stayed empty and the level did not change).
    if (t.volume && t.actor.Valid() && (t.kind == TKind::Explore && TriggerPending(t.actor.a) || t.kind == TKind::Exit) &&
        !g_volFlown.count(t.actor.a)) {
        g_volFlown.insert(t.actor.a);
        void* pawn = p.pawn;
        const bool in = FunctionParmsSize(t.actor.a, L"PawnEnteredVolume") == 4 &&
                        CallFunction(t.actor.a, L"PawnEnteredVolume", &pawn, sizeof(pawn));
        // Not for an exit: its script travels at once, and the host died in the travel to 2-SubBay
        // the one time an exit got the enter+leave pair (the run where it fired on touch did not).
        const bool out = t.kind != TKind::Exit && FunctionParmsSize(t.actor.a, L"PawnLeavingVolume") == 4 &&
                         CallFunction(t.actor.a, L"PawnLeavingVolume", &pawn, sizeof(pawn));
        Log("autopilot: trigger %s did not fire on its own: entered it directly (%d/%d), still pending %d", t.name.c_str(), in,
            out, TriggerPending(t.actor.a));
    }
    if (t.actor.Valid() && g_qnameCands.count(t.actor.a)) Blacklist(t.key, 900.f, "quest-name trigger reached");
    g_storyActAt = g_now - 0.5f;
    Log("autopilot: reached [%s] %s at %s (%.0f s on it)", KindName(t.kind), t.name.c_str(), V3(p.location).c_str(),
        g_now - g_targetSince);
    if (t.key.rfind("partuse:", 0) == 0) ++g_partUses[t.key];
    // Arrow uses are once per quest by their own key: 5-Hephaestus ReturnToRyan ("Destroy Ryan's mag-locks."), the
    // lever RyanDoorBreaker had been pulled on arrival (nothing to do then), so g_used kept the host from pulling it
    // when the quest asked; it walked off across the level instead.
    if (t.usable && t.actor.Valid() && (!g_used.count(t.actor.a) || t.key.rfind("arrowuse:", 0) == 0))
        StartUse(t.actor.a, KindName(t.kind));
    // The quest arrow sits at a switch that was used before it could work ("Open the Emergency
    // Access": the 1-Medical quarantine switch, tried before Steinman's key): use it again.
    // Within 500 uu: the control panel for "Circulate the Lazarus Vector." (MistingMachine2) is ~250 uu
    // from its arrow; NearbyUsable skips props that refuse use right now.
    // Shift 19: reaching the escorted sister uses nothing near her (02:22:36 it picked ToGauntDoor0 out of reach).
    if ((t.kind == TKind::Quest || t.kind == TKind::Gps) && !t.usable && t.key.rfind("escort:", 0) != 0) {
        // Shift 9 (18:26, "Put the Nitroglycerin in the EMP Bomb."): the nearest usable was a crawl-space door,
        // not the bomb casing (EMPBombCasing0, used once before the nitroglycerin, 480 uu from the arrow).
        // A story usable (its label drives a level script) within 700 uu comes first.
        // One whose class or name shares a word (4+ letters) with the quest title wins ("EMP Bomb" ->
        // EMPBombCasing0); the crawl-space door is a story usable too.
        std::vector<std::string> words;
        {
            const std::string title = ReadQuest(p).title;
            std::string w;
            for (char c : title + " ") {
                if (isalnum(static_cast<unsigned char>(c))) w += c;
                else {
                    if (w.size() >= 4) words.push_back(w);
                    w.clear();
                }
            }
        }
        void* story = nullptr;
        float sd = 1e9f;
        for (void* su : g_storyUsable)
            if (ActorLive(su) && GetBoolProp(su, "bHidden") != 1 && !g_exitObjs.count(su)) {
                const float d = Dist(ActorLoc(su), p.location);
                if (d > 700.f) continue;
                bool match = false;
                for (const auto& w : words) match = match || HasI(ClassName(su), w.c_str()) || HasI(ObjectName(su), w.c_str());
                const float score = d - (match ? 10000.f : 0.f);
                if (score < sd) {
                    sd = score;
                    story = su;
                }
            }
        if (void* u = story ? story : NearbyUsable(p, 500.f, true)) {
            const bool again = g_used.erase(u) > 0;
            g_useFailAt.erase(u);
            Log("autopilot: quest arrow reached next to %s: using it%s", ObjectName(u).c_str(), again ? " again" : "");
            StartUse(u, KindName(t.kind));
        }
    }
    // The quest points at a U-Invent machine ("Create the Lazarus Vector." -> 3-Arcadia
    // CraftingStation0). Its Flash screen cannot be driven; after a craft it calls
    // CraftingStation.OnCraftedItem(item), which sends MessagePlayerCraftedItem. The item is the one an
    // enabled level script of this map waits for (craftedLV: MiraclePlantRestorative); that script
    // takes the ingredients and completes the quest.
    if ((t.kind == TKind::Quest || t.kind == TKind::Gps) && t.actor.Valid() && IsA(t.actor.a, "CraftingStation") &&
        g_now - g_containerOpenAt[t.actor.a] > 30.f) {
        g_containerOpenAt[t.actor.a] = g_now;
        void* item = nullptr;
        std::string by;
        for (void* s : FindObjectsOfClass("Script", "", 8000)) {
            void* mc = GetObjectProp(s, "scriptMessageClass");
            if (!mc || ObjectName(mc) != "MessagePlayerCraftedItem" || ObjectPath(s).find(g_map) != 0 || GetBoolProp(s, "enabled") != 1)
                continue;
            void* filt = GetObjectProp(s, "messageFilter");
            if (void* c = filt ? GetObjectProp(filt, "ItemClass") : nullptr) {
                item = c;
                by = ObjectName(s) + " '" + FullNameProp(s, "Label") + "'";
                break;
            }
        }
        bool ok = false;
        if (item && FunctionParmsSize(t.actor.a, L"OnCraftedItem") == 4) ok = CallFunction(t.actor.a, L"OnCraftedItem", &item, sizeof(item));
        // OnCraftedItem only tells the scripts; the screen also puts the item in the inventory (without
        // it 3-Arcadia's MistingMachine "INSERT VECTOR" could not be used).
        if (ok && p.pawn && FunctionParmsSize(p.pawn, L"GiveItemClass") == 8) {
            uint8_t gp[8] = {};
            const int32_t one = 1;
            memcpy(gp, &one, 4);
            memcpy(gp + 4, &item, 4);
            Log("autopilot: U-Invent: crafted item %s put in the inventory -> %d", ObjectName(item).c_str(),
                CallFunction(p.pawn, L"GiveItemClass", gp, sizeof(gp)));
        }
        g_storyActAt = g_now;
        Log("autopilot: U-Invent %s: crafted %s for script %s (OnCraftedItem, what the screen calls) -> %d", ObjectName(t.actor.a).c_str(),
            item ? ObjectName(item).c_str() : "(no item: no script waits for a craft here)", by.c_str(), ok);
    }
    // The quest points at a body ("Get the key from Steinman."): the item is in its loot. Open it,
    // take everything and close the loot screen (LootNow).
    if ((t.kind == TKind::Quest || t.kind == TKind::Gps) && t.actor.Valid() && IsA(t.actor.a, "Pawn") &&
        GetObjectProp(t.actor.a, "LootContainer") && FloatProp(t.actor.a, "Health", 1.f) <= 0.f && !g_used.count(t.actor.a)) {
        static std::map<void*, float> retryAt;
        if (!retryAt.count(t.actor.a) || g_now > retryAt[t.actor.a]) {
            std::string how;
            const bool ui = LootNow(p, t.actor.a, how);
            // no loot screen (another player searching it): try again in 3 s, up to 20 tries
            static std::map<void*, int> tries;
            if (ui || ++tries[t.actor.a] >= 20) g_used.insert(t.actor.a);
            else retryAt[t.actor.a] = g_now + 3.f;
            Log("autopilot: quest body %s: %s (%s)", t.name.c_str(), ui ? "looted" : "no loot screen, retrying", how.c_str());
        }
    }
    // Loot searched for an "Obtain ..." quest (PickLootTarget), or a container the quest points at
    // ("Obtain 7 Enzyme Samples." -> beehive25 in 3-Market; the level script reacts to the
    // MessagePlayerOpenedContainer). The latter again after 40 s if the quest still points there.
    // A searched-out container opens no loot screen; a container is tried at most 3 times then.
    const bool lootKey = t.key.rfind("loot:", 0) == 0 || t.key.rfind("storyloot:", 0) == 0;
    if (t.actor.Valid() &&
        (lootKey || ((t.kind == TKind::Quest || t.kind == TKind::Gps) && IsContainerActor(t.actor.a) &&
                     (!g_containerOpenAt.count(t.actor.a) || g_now - g_containerOpenAt[t.actor.a] > 40.f)))) {
        void* box = t.actor.a;
        g_containerOpenAt[box] = g_now;
        std::string how;
        if (IsFloorPickup(box)) {
            StartUse(box, "combat loot pickup");  // the use key, facing it (UseStep)
            AutoCombatLooted();
            g_containerSearched.insert(box);
            how = "use key (floor pickup)";
        } else if (LootNow(p, box, how)) {
            g_containerSearched.insert(box);
            AutoCombatLooted();
        } else {
            ++g_containerTries[box];
            if (lootKey && AutoCombatEnabled()) {
                how += "; " + CorpseLootInfo(box);
                g_containerSearched.insert(box);  // no screen: not again
            }
        }
        g_storyActAt = g_now - 0.5f;
        Log("autopilot: %s %s (%s)", lootKey ? "searched" : "quest container", t.name.c_str(), how.c_str());
        // 2026-12-25 (3-Market GatherEnzymesUpdateA stuck at 4/7 for 5 min): the arrow stays on beehive25, searched out,
        // while 25 other hives stand around it. A quest container opened a second time with the quest count unchanged:
        // search the nearest unsearched container of the same class within 4000 uu next (as loot).
        if (!lootKey) {
            static std::map<void*, int> countAt;
            const QuestInfo q = ReadQuest(p);
            const int done = q.quest ? IntProp(q.quest, "NumberOfObjectivesCompleted", 0) : -1;
            auto ci = countAt.find(box);
            if (ci != countAt.end() && ci->second == done) {
                void* next = nullptr;
                float nd = 4000.f;
                for (void* o : FindObjectsOfClass(ClassName(box).c_str(), "", 512))
                    if (o && o != box && ActorLive(o) && ActorLevel(o) == ActorLevel(p.pawn) && !g_containerSearched.count(o) &&
                        !g_containerOpenAt.count(o) && !Blacklisted("loot:" + ObjectName(o)) && Dist(ActorLoc(o), p.location) < nd) {
                        nd = Dist(ActorLoc(o), p.location);
                        next = o;
                    }
                if (next) {
                    Log("autopilot: quest container %s searched out (quest '%s' still %d): trying %s (%s) %.0f uu away", ObjectName(box).c_str(),
                        q.id.c_str(), done, ObjectName(next).c_str(), ClassName(next).c_str(), nd);
                    Target n;
                    n.kind = TKind::Explore;
                    n.actor = MakeRef(next);
                    n.loc = ActorLoc(next);
                    n.name = ObjectName(next) + " (" + ClassName(next) + ", next container for quest " + q.id + ")";
                    n.key = "loot:" + ObjectName(next);
                    g_target = n;
                    g_targetSince = g_now;
                    ClearPath();
                    return;
                }
            }
            countAt[box] = done;
        }
        if (t.key.rfind("storyloot:", 0) == 0)
            for (auto& h : g_storyHolders)
                if (h.a.a == box && h.cls) {
                    const auto inv = PlayerInventoryCounts(p.pawn);
                    auto it = inv.find(h.cls);
                    g_pickupChecks.push_back({MakeRef(box), h.cls, it == inv.end() ? 0 : it->second, g_now, 0});
                }
    }
    switch (t.kind) {
        case TKind::Manual: g_manual = false; break;
        case TKind::Route: ++g_routeIdx; break;
        case TKind::Gps:
        case TKind::Quest: g_arrivedKeys.insert(t.key); break;
        case TKind::Explore:
            if (t.key.rfind("arrowuse:", 0) == 0) g_arrivedKeys.insert(t.key);  // once per quest; the use itself follows below
            if (t.key.rfind("photo:", 0) == 0) {
                if (t.actor.Valid()) StartPhoto(p, t.actor.a);
                g_blacklist[t.key] = g_now + 30.f;  // PhotoStep blacklists it longer once the photo counts
                break;
            }
            if (t.key.rfind("gate:", 0) == 0) {
                // A trigger that did not fire on its own (the pawn came in from above, ...): touch it
                // with the pawn, as walking into it does.
                bool touched = false;
                if (t.actor.Valid() && !t.usable && !t.volume && FunctionParmsSize(t.actor.a, L"Touch") == 4) {
                    void* pawn = p.pawn;
                    touched = CallFunction(t.actor.a, L"Touch", &pawn, sizeof(pawn));
                }
                Log("autopilot: reached %s (gate unlocker)%s", t.name.c_str(), touched ? ", touched it" : "");
                g_gatePursuit = ActorRef{};
                // Still locked: its script waits for a story event (an ambush, a radio line); wait here.
                if (g_pursuitGate.Valid() && GateClosed(g_pursuitGate.a) && !(t.actor.Valid() && IsA(t.actor.a, "ReactiveActor")))
                    StartGateWait(g_pursuitGate.a);  // (ice/debris: hit again instead)
            }
            // Done (a trigger that did not fire is not retried). A usable is retried after 20 s while
            // its use did nothing (g_used/g_useFails decide).
            // 2026-12-26 (6-Resi, guest objective): a sister reached was set aside for good here before the sister block
            // below could stand with her; the target was dropped a second later and no choice was made. That block decides.
            if (t.key.rfind("sister:", 0) != 0) g_blacklist[t.key] = g_now + (t.usable ? 20.f : 1e9f);
            g_explKey.clear();
            break;
        case TKind::Exit:
            g_exitWait = 12.f;  // stand in the exit; the level script should change the level
            g_blacklist[t.key] = g_now + 120.f;
            g_explKey.clear();
            break;
        default: break;
    }
    // 2026-12-24 (6-Resi lift ride stall): ElevatorButton0 ('ButtonLift04') is a ReactiveActor gate unlocker that
    // IsUsableObject reads false for; it was "hit" as story debris, ScheduleForDestruction ran, and every ride use after
    // that dropped (object invalid) while the host stood in the car. Buttons and switches are used, never broken.
    const bool pressable = t.actor.Valid() && (HasI(ClassName(t.actor.a), "Button") || HasI(ClassName(t.actor.a), "Switch"));
    if (t.actor.Valid() && !pressable &&
        (g_breakable.count(t.actor.a) || (t.key.rfind("gate:", 0) == 0 && IsA(t.actor.a, "ReactiveActor") && !IsUsableObject(t.actor.a)))) {
        void* o = t.actor.a;
        // Plasmid shortcut (the autopilot cannot aim plasmids yet): the damage Incinerate / a TK grenade would deal.
        const bool ice = HasI(FullNameProp(o, "Label"), "ice") || HasI(g_gateScripts, "Ice") || HasI(g_gateScripts, "Melt");
        const int n = ++g_breakHits[o];
        Log("autopilot: story breakable %s ('%s'), hit %d: %s", t.name.c_str(), FullNameProp(o, "Label").c_str(), n,
            DamageActor(p, o, ice ? "IncinerationStimuliSet" : "TKFragGrenadeStimuliSet", 4.f).c_str());
        g_blacklist[t.key] = g_now + 8.f;  // again if it is still there (and less than 4 hits)
        g_scanAt = -1e9f;
    }
    // A Little Sister waiting for the choice. Shift 13 (user: "the host ran to the door and then walked back"):
    // the old visit loop cleared the target after each visit, the arrow took over for 60 s (flip-flop rule),
    // then the sister again: a ping-pong. Now the host stays with her (the target is kept, no movement while
    // arrived), faces her and presses the key with the prompt up, or anyway from 3 s on (every 2 s). The host
    // decides (first player decides; AutopilotSisters, default rescue). No choice within 10 s of the first
    // arrival: she is set aside for the rest of the level.
    if (t.key.rfind("sister:", 0) == 0 && t.actor.Valid()) {
        void* g = t.actor.a;
        if (!g_sisterFirstReach.count(g)) {
            g_sisterFirstReach[g] = g_now;
            Log("autopilot: Little Sister %s reached (%.0f uu): staying with her, facing her for the prompt (10 s limit)", ObjectName(g).c_str(),
                Dist(p.location, ActorLoc(g)));
        }
        const float since = g_now - g_sisterFirstReach[g];
        if (SisterDecided(g) || !SisterChoosable(g)) {
            Log("autopilot: Little Sister %s: choice made (%.1f s after arrival)", ObjectName(g).c_str(), since);
            t = Target{};
            ClearPath();
            return;
        }
        if (since > 10.f) {
            g_sisterGiveUp.insert(g);
            Blacklist(t.key, 1e7f, "no Little Sister choice within 10 s: set aside for the rest of the level");
            t = Target{};
            ClearPath();
            return;
        }
        ++g_sisterVisits[g];
        FVector eye = p.location;
        eye.Z += FloatProp(p.pawn, "BaseEyeHeight", 60.f);
        FVector her = ActorLoc(g);
        her.Z += 10.f;
        Face(p.pawn, eye, her, true);
        static float pressedAt = -1e9f;
        const bool prompt = GathererChoicePromptUp();
        if ((prompt || since >= 3.f) && g_now - pressedAt > 2.f) {
            pressedAt = g_now;
            const bool harvest = g_set.sisters == 1 || (g_set.sisters == 2 && g_sisterChoices % 2 == 1);
            bool ok = ExecConsole(harvest ? L"HarvestGathererExec" : L"SaveGathererExec");
            void* useF = GetObjectProp(p.controller, "CurrentUseFocus");
            void* hackF = GetObjectProp(p.controller, "CurrentHackFocus");
            Log("autopilot: Little Sister %s: %s (choice #%d, %.1f s after arrival, prompt %s, %.0f uu, use focus %s, hack focus %s) -> %d",
                ObjectName(g).c_str(), harvest ? "HARVEST" : "RESCUE", g_sisterChoices + 1, since, prompt ? "up" : "NOT up",
                Dist(p.location, ActorLoc(g)), useF ? ObjectName(useF).c_str() : "none", hackF ? ObjectName(hackF).c_str() : "none", ok);
            // 2026-12-26 (6-Resi, guest objective): no prompt after 6 s although she may be chosen: the choice the keys
            // make (Gatherer.OnUsed / ShockPlayerController.Hack on her) is BeginExorcisingGatherer(her, harvest).
            if (!prompt && since >= 6.f && SisterChoosable(g) && p.pawn) {
                struct { void* her; uint32_t pacify; } parm{g, harvest ? 1u : 0u};
                ok = CallFunction(p.pawn, L"BeginExorcisingGatherer", &parm, sizeof(parm));
                Log("autopilot: Little Sister %s: no prompt for 6 s: BeginExorcisingGatherer(%s) direct -> %d", ObjectName(g).c_str(),
                    harvest ? "harvest" : "rescue", ok);
            }
            if (!SisterChoosable(g)) {
                ++g_sisterChoices;
                g_holdStillUntil = g_now + 10.f;
            }
        }
        g_storyActAt = g_now;
        return;  // target kept: stand with her
    }
    t = Target{};
    ClearPath();
}

void LogObjective(const LocalPlayer& p, const Target& t) {
    QuestInfo q = ReadQuest(p);
    {  // 2026-12-23 (coordinator: "a spent cheat budget shouldn't stop the watchdog for good: reset it per objective")
        static std::string lastKey;
        if (t.key != lastKey && !t.key.empty()) {
            lastKey = t.key;
            if (!g_cheatMoves.empty()) {
                Log("autopilot: cheat budget reset for the new objective %s (%u moves dropped)", t.name.c_str(),
                    static_cast<unsigned>(g_cheatMoves.size()));
                g_cheatMoves.clear();
                DeleteFileW(CheatBudgetFile().c_str());
            }
        }
    }
    Log("autopilot: objective [%s] %s at %s, %.0f uu away | quest '%s' \"%s\" arrow '%s'@'%s'", KindName(t.kind),
        t.name.c_str(), V3(t.loc).c_str(), Dist(p.location, t.loc), q.id.c_str(), q.title.c_str(), q.arrow.c_str(),
        q.arrowLevel.c_str());
}

// Level time stopped: a popup paused the game ("NEW PLASMID SLOT UNLOCKED! Press any key", the
// PlasmiNow screen after a plasmid or tonic pickup). Level scripts stand still (ActionWait never
// ends) while the pawn still moves, and the other copies' worlds run on. Close it and unpause.
// A plasmid picked up through the PlasmiNow screen without a choice stays in storage
// (PlasmidManager.AvailablePlasmids) and is not equipped: "Find Telekinesis" waits for
// MessagePlayerEquippedPlasmid. Equip every stored plasmid into the next slot of its track
// (EquipPlasmid, what the TestEquipPlasmid exec does), unlocking a slot when the track is full.
void EquipStoredPlasmids(const LocalPlayer& p, const char* only = nullptr) {
    void* pm = GetObjectProp(p.pawn, "PlasmidManager");
    if (!pm) return;
    for (const std::string& name : NameArray(pm, "AvailablePlasmids")) {
        if (name.empty() || name == "None") continue;
        if (only) {
            Log("autopilot: stored plasmid '%s'%s", name.c_str(), HasI(name, only) ? " (matches)" : "");
            if (!HasI(name, only)) continue;
        }
        FNameValue fn{};
        std::wstring wn(name.begin(), name.end());
        if (!LookupName(wn.c_str(), fn)) continue;
        auto call = [&](const wchar_t* f, int extra, int& ret) {
            const int size = FunctionParmsSize(p.pawn, f);
            if (size < 8 || size > 24) return false;
            uint8_t parms[24] = {};
            memcpy(parms, &fn, 8);
            if (size >= 12) memcpy(parms + 8, &extra, 4);
            if (!CallFunction(p.pawn, f, parms, static_cast<size_t>(size))) return false;
            const int ro = FunctionParamOffset(p.pawn, f, "ReturnValue");
            ret = ro >= 0 ? (ro + 4 <= size ? *reinterpret_cast<int*>(parms + ro) : parms[ro]) : 0;
            return true;
        };
        int equipped = 0, track = 0, dummy = 0;
        if (!call(L"IsPlasmidEquipped", 0, equipped) || (equipped & 0xFF)) {
            if (only) Log("autopilot: stored plasmid %s: equipped already (%d) or no IsPlasmidEquipped", name.c_str(), equipped & 0xFF);
            continue;
        }
        if (!call(L"GetTrackForPlasmid", 0, track)) continue;
        track &= 0xFF;
        const int e = TrackSlots(p.pawn, L"NumEquippedPlasmids", static_cast<uint8_t>(track));
        const int n = TrackSlots(p.pawn, L"NumUnlockedTrackSlots", static_cast<uint8_t>(track));
        if (only) Log("autopilot: stored plasmid %s: track %d, %d equipped of %d slots", name.c_str(), track, e, n);
        if (e < 0 || n < 0) continue;
        if (e >= n && n < 6) {
            TrackSlots(p.pawn, L"UnlockTrackSlot", static_cast<uint8_t>(track));
            CloseWarningPopup("slot for a stored plasmid");
        }
        call(L"EquipPlasmid", e, dummy);
        equipped = 0;
        call(L"IsPlasmidEquipped", 0, equipped);
        Log("autopilot: stored plasmid %s (track %d, %d equipped, %d slots) -> EquipPlasmid slot %d: equipped %d", name.c_str(),
            track, e, n, e, equipped & 0xFF);
    }
}

// Checked every second; each step comes after one more second of stopped level time, so a popup
// costs 1-3 s instead of 3-15 s (the other copies run on meanwhile and level scripts drift), and a
// metro screen nobody answers is closed within 4 s (shift 2: the host died right after
// `stopmovie bathysphere` released 5 minutes of stopped level time).
void PauseWatchdog(const LocalPlayer& p) {
    static float checkAt = 0.f, lastLevelTime = -1.f, stoppedSince = 0.f;
    static int stalls = 0;
    if (g_now < checkAt) return;
    checkAt = g_now + 1.f;
    // Shared New Game intro (gamesync.cpp, 2026-12-22): the plane film (Gui.ini [PlaneMovie]) may stop level time;
    // closing popups / ForceUnpause / stopmovie must not cut it short on any copy.
    if (NamedMoviePlaying(L"PlaneMovie")) {
        static float said = -1e9f;
        if (g_now - said > 30.f) {
            said = g_now;
            Log("autopilot: plane film playing: pause watchdog / popup closer waits");
        }
        stalls = 0;
        return;
    }
    // Shift 20: the ending stops level time on purpose (movie + credits); closing popups then sent
    // `stopmovie warning` + ForceUnpause every second. Stand down until the next map.
    if (StoryEndGameActive()) {
        static bool logged = false;
        if (!logged) Log("autopilot: end-game active: pause watchdog / popup closer off");
        logged = true;
        stalls = 0;
        return;
    }
    void* level = GetObjectProp(p.pawn, "Level");
    const float lt = level ? FloatProp(level, "TimeSeconds", -1.f) : -1.f;
    if (lt >= 0.f && lt == lastLevelTime) {
        if (!stalls) stoppedSince = g_now - 1.f;
        ++stalls;
        const float secs = g_now - stoppedSince;
        const float dil = FloatProp(level, "TimeDilation", -1.f);
        if (stalls <= 6 || stalls % 60 == 0)
            Log("autopilot: LEVEL TIME STOPPED at %.2f for %.0f s (Pauser %s, TimeDilation %.4f, barrier %d)", lt, secs,
                GetObjectProp(level, "Pauser") ? ObjectName(GetObjectProp(level, "Pauser")).c_str() : "None", dil,
                GameSyncSelfFrozen());
        // 2026-12-24 (4-Recreation guest, 13+ min): level time stopped from the sync load on, Pauser None, every popup
        // closer tried. A near-zero TimeDilation that no barrier holds is a leftover freeze: put it back to 1.
        if (secs >= 15.f && dil >= 0.f && dil < 0.01f && !GameSyncSelfFrozen() && !GetObjectProp(level, "Pauser")) {
            const int off = FindPropertyOffset(level, "TimeDilation");
            if (off > 0) {
                *reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(level) + off) = 1.f;
                Log("autopilot: SYNC REPAIR: level time stopped %.0f s with TimeDilation %.4f and no barrier: set to 1", secs, dil);
            }
        }
        switch (stalls) {
            case 1:
                // The metro screen this copy opened: answer it. Else a new plasmid's PlasmiNow equip
                // screen: confirm the proposed slot.
                if (g_metroAt >= 0.f) HandleMetroScreen(p);
                else Log("autopilot: ConfirmPlasmidSelection (level time stopped) -> %d", CallFunction(p.pawn, L"ConfirmPlasmidSelection"));
                break;
            case 2: CloseWarningPopup("level time stopped"); break;
            case 3:
                EquipStoredPlasmids(p);
                Log("autopilot: ClosePlasmiNow (level time stopped) -> %d", ExecConsole(L"ClosePlasmiNow"));
                break;
            default:
                // A metro screen nobody answered (opened by a level script), then popups that queue
                // up (one per unlocked slot) and PlasmiNow coming back between them.
                // A door keypad screen (ComboLock movie, 3-Market closet) stops level time too.
                if (stalls % 3 == 1) {
                    const bool a = ExecConsole(L"stopmovie bathysphere"), b = ExecConsole(L"unhidemovie hud"),
                               c = ExecConsole(L"stopmovie ComboLock");
                    Log("autopilot: stopmovie bathysphere + ComboLock (level time stopped %.0f s) -> %d/%d/%d", secs, a, b, c);
                } else if (stalls % 3 == 2) {
                    CloseWarningPopup("level time still stopped");
                } else {
                    Log("autopilot: ClosePlasmiNow + ConfirmPlasmidSelection (level time stopped %.0f s) -> %d/%d", secs,
                        ExecConsole(L"ClosePlasmiNow"), CallFunction(p.pawn, L"ConfirmPlasmidSelection"));
                }
                break;
        }
    } else {
        if (stalls) {
            Log("autopilot: level time runs again (%.2f) after %.0f s", lt, g_now - stoppedSince);
            EquipStoredPlasmids(p);
        }
        stalls = 0;
    }
    lastLevelTime = lt;
}

// Shift 14: progress watchdog (approved; user 22:06: "increase stall checks to 60 seconds"). Runs on each heartbeat.
// - Leader mode: PROGRESS WARNING when this bot has been over 1500 uu from the leader for 60 s.
// - Objective role, no leader: the quest is unchanged and the distance to the arrow (with no arrow: the distance
//   from where the window started) has not improved by 300 uu in [Autopilot] StallSeconds (default 60) ->
//   PROGRESS WARNING and an alternative at once (a detour target is set aside for 5 min, else the current path is
//   penalized and re-planned, and the next 60 s prefer usables and story scripts near the goal). At 2x StallSeconds:
//   PROGRESS STALLED (the coordinator is told) and an unstuck escalation (tier rules, door rules and cheat budget
//   unchanged). The timer pauses during story scripts / cutscenes / no control, combat with a live target, and
//   vending or Little Sister targets.
bool StoryBusy(std::string& who);
float g_combatEngagedAt = -1e9f;
// 2026-12-23 (user: "when the run is hard stuck, act fast ... auto-escalate after 60 s with no objective progress"): at
// the watchdog's first stage (StallSeconds, 60 s) the bot is moved along its planned path: the farthest waypoint ahead
// within 1200 uu that a collision-checked move reaches, not across a closed door or gate. A story blocker (ice,
// debris, blockage) still standing after its real mechanic had the time is crossed, logged as a PARITY GAP.
void* StoryBlockerNearSegment(const FVector& a, const FVector& b, float r);
void* DoorBlocksCheatMove(const FVector& from, const FVector& to);
// 2026-12-23 (coordinator: 2-Fisheries FindPassage "Find the submarine bay." had no arrow and stalled ~30 min; the rule is
// unstick within ~2 min). The trigger volume that ends a no-arrow quest: a level-exit script's volume (not back to the
// previous level), else a volume whose script label names the quest id. Nearest first.
// Exits only for a travel-like quest ("Find the ...", Go to, Return to ...): a no-arrow kill quest (Cohen's disciples)
// must not be skipped by teleporting to the level exit. A volume named for the quest wins over an exit.
void* NoArrowQuestVolume(const LocalPlayer& p, const std::string& questId, bool allowExit, std::string& why,
                         const std::set<void*>* skip) {
    void* level = ActorLevel(p.pawn);
    const std::vector<std::string> words = QuestNameWords(ReadQuest(p));
    std::vector<void*> all = FindObjectsOfClass("Actor", "", 100000);
    std::map<std::string, void*> byLabel;
    for (void* a : all)
        if (ActorLevel(a) == level && IsA(a, "Script")) byLabel[LowerLabelOf(a)] = a;
    std::map<std::string, std::string> wanted;  // lower volume label -> why
    for (auto& [lab, sc] : byLabel) {
        if (GetBoolProp(sc, "enabled") == 0) continue;
        std::string dest;
        const bool exit = ActionsLeaveLevel(ObjArray(sc, "Actions"), byLabel, 0, dest);
        const bool back = exit && !g_prevMap.empty() && EqI(dest, g_prevMap) && !EqI(ReadQuest(p).arrowLevel, dest);
        bool names = !questId.empty() && HasI(lab, questId.c_str()) && !HasI(lab, "Quest_Add");
        // 2026-12-24 (4-Recreation KillFinnegan "Kill Martin Finnegan.", ~10 min): FinneganAttackTrigger spawns him; a
        // trigger named for a word of the quest title (QuestNameWords) counts too.
        for (auto& w : words)
            names |= HasI(StrProp(sc, "TriggeredBy"), w.c_str()) || HasI(lab, w.c_str());
        if ((exit && !back && allowExit) || names)
            for (auto& l : SplitLabels(StrProp(sc, "TriggeredBy")))
                wanted[Lower(l)] = names ? "script " + ObjectName(sc) + " ('" + lab + "')" : "level exit " + ObjectName(sc) + " -> " + dest;
    }
    void* best = nullptr;
    float bestD = 1e30f;
    for (void* a : all) {
        // 2026-12-25 (4-Recreation KillCobb): BlowAwayFakeCobb (which starts SpawnCobb after its 4 s bomb wait) is
        // triggered by the view trigger CobbLookTrigger0; an enabled seen-type InPlayerViewTrigger counts too
        // (LookAtViewTriggers fires it once the bot stands there).
        const bool view = IsA(a, "InPlayerViewTrigger") && GetBoolProp(a, "enabled") == 1 && GetBoolProp(a, "TriggerWhenNotSeen") != 1;
        if (ActorLevel(a) != level || !(IsA(a, "TriggerVolume") || IsA(a, "TriggerRadius") || view) || (skip && skip->count(a))) continue;
        for (auto& l : SplitLabels(FullNameProp(a, "Label"))) {
            auto it = wanted.find(Lower(l));
            if (it == wanted.end()) continue;
            const float d = Dist(ActorLoc(a), p.location);
            const float score = d + (it->second.rfind("level exit", 0) == 0 ? 1e6f : 0.f);  // quest-named volumes first
            if (score < bestD) bestD = score, best = a, why = it->second;
        }
    }
    return best;
}
// The no-arrow unstick teleport (logged CHEAT PARITY GAP): into the trigger that ends or advances the quest, each
// trigger once. Used by the watchdog's 120 s stage and by NoArrowQuestTimer.
std::set<void*> g_noArrowUsed;
bool NoArrowTeleport(const LocalPlayer& p, const std::string& questId, float secs) {
    std::string why;
    const QuestInfo nq = ReadQuest(p);
    const bool travelish = IsTravelQuest(nq) || nq.title.rfind("Find the ", 0) == 0 || ArrowInOtherLevel(nq);
    void* v = NoArrowQuestVolume(p, questId, travelish, why, &g_noArrowUsed);
    if (!v) {
        Log("autopilot: quest '%s' has no arrow: no unused exit or quest trigger found", questId.c_str());
        return false;
    }
    g_noArrowUsed.insert(v);
    // 2026-12-24 (5-Ryan FoundRyanTV): the volume's centre was in the air; 3 s of falling and the out-of-the-world rule
    // put the bot back where it started. Land on the nav node nearest the centre (inside 800 uu) when there is one.
    FVector to = Up(ActorLoc(v), 40.f);
    {
        const auto nn = NearestNodes(ActorLoc(v), 1, 800.f, 600.f);
        if (!nn.empty()) to = Up(g_nodes[nn[0]].p, 40.f);
    }
    const FVector from = p.location;
    const bool ok = ApMove(p.pawn, to, true);
    Log("autopilot: CHEAT PARITY GAP: quest '%s' has no arrow and no progress for %.0f s: teleported %s -> %s into %s (%s), %.0f uu -> %d",
        questId.c_str(), secs, V3(from).c_str(), V3(to).c_str(), ObjectName(v).c_str(), why.c_str(), Dist(from, to), ok);
    return ok;
}
// 2026-12-24 (4-Recreation KillCobb): a host wandering on a no-arrow quest moves 300 uu often enough that the watchdog
// never calls it stalled. A no-arrow quest unchanged for 300 s gets the teleport too (then again every 300 s).
void NoArrowQuestTimer(const LocalPlayer& p) {
    static float lastAt = -1e9f;
    if (!IsHost() || !p.pawn || g_role != Role::Objective || g_now - g_questSince < 300.f || g_now - lastAt < 300.f) return;
    const QuestInfo q = ReadQuest(p);
    Target a;
    if (q.id.empty() || ReadGps(p, a) || ReadQuestArrow(p, a)) return;
    lastAt = g_now;
    if (NoArrowTeleport(p, q.id, g_now - g_questSince)) ClearPath();
}
// 2026-12-24 (3-Arcadia arrival cave, pass 2 and shift 25): the cave's nodes link only to each other, so a node "with edges"
// can still be an island. Size of each node's component (edges taken both ways), cached per graph.
int NodeComponentSize(int i) {
    static std::vector<int> comp, size;
    static size_t forNodes = 0;
    static std::string forMap;
    if (forMap != g_map || forNodes != g_nodes.size()) {
        forMap = g_map;
        forNodes = g_nodes.size();
        const int n = static_cast<int>(g_nodes.size());
        std::vector<std::vector<int>> adj(n);
        for (int a = 0; a < n; ++a)
            for (auto& e : g_nodes[a].e)
                if (e.first >= 0 && e.first < n) adj[a].push_back(e.first), adj[e.first].push_back(a);
        comp.assign(n, -1);
        size.clear();
        for (int a = 0; a < n; ++a) {
            if (comp[a] >= 0) continue;
            const int c = static_cast<int>(size.size());
            size.push_back(0);
            std::vector<int> st{a};
            comp[a] = c;
            while (!st.empty()) {
                const int x = st.back();
                st.pop_back();
                ++size[c];
                for (int y : adj[x])
                    if (comp[y] < 0) comp[y] = c, st.push_back(y);
            }
        }
    }
    return i >= 0 && i < static_cast<int>(comp.size()) ? size[comp[i]] : 0;
}
bool HardStuckJump(const LocalPlayer& p, float secs) {
    // 2026-12-24 (4-Recreation arrival: the host stayed in the bathysphere 4+ min, every start node marked bad, so no
    // path to jump along): with no path, the nearest connected nav node within 800 uu (not behind a door or a story
    // blocker, collision-checked) is the landing.
    // 2026-12-25 (4-Recreation arrival, pass 2: FindPathToward 0 nodes, a 1-waypoint "direct" path of 3722 uu, so no
    // waypoint within 1200 uu and no jump for 5+ min): a direct path is no nav route; land on a connected node as with none.
    if (g_path.empty() || g_wp >= g_path.size() || g_pathSrc == "direct") {
        // Island nodes (component under 5% of the graph) are no landing. When every node within 800 uu is on an island,
        // look up to 3000 uu (the way out of the 3-Arcadia arrival cave is not in the graph).
        const int island = std::max(8, static_cast<int>(g_nodes.size() / 20));
        bool anyMain = false;
        for (int i : NearestNodes(p.location, 8, 800.f, 200.f)) anyMain |= NodeComponentSize(i) >= island;
        const auto cand = anyMain ? NearestNodes(p.location, 8, 800.f, 200.f) : NearestNodes(p.location, 16, 3000.f, 900.f);
        for (int i : cand) {
            if (g_nodes[i].e.empty() || Dist(g_nodes[i].p, p.location) < 120.f || NodeComponentSize(i) < island) continue;
            const FVector to = Up(g_nodes[i].p, 30.f);
            if (StoryBlockerNearSegment(p.location, to, 300.f) || DoorBlocksCheatMove(p.location, to)) continue;
            const FVector from = p.location;
            if (!StepMove(p.pawn, from, to)) continue;
            Log("autopilot: CHEAT hard stuck %.0f s with no path: teleported %s -> %s (nearest connected node %s, %.0f uu)", secs,
                V3(from).c_str(), V3(to).c_str(), g_nodes[i].ref.Valid() ? ObjectName(g_nodes[i].ref.a).c_str() : "?", Dist(from, to));
            g_badStarts.clear();
            return true;
        }
        return false;
    }
    for (size_t j = g_path.size(); j-- > g_wp;) {
        const FVector to = g_path[j];
        if (Dist(to, p.location) > 1200.f || Dist(to, p.location) < 150.f) continue;
        bool bad = false;
        if (g_badJumpsMap == g_map)
            for (const FVector& b : g_badJumps) bad |= Dist(b, to) < 250.f;
        if (bad) continue;
        void* blk = StoryBlockerNearSegment(p.location, to, 300.f);
        void* door = nullptr;
        if (!blk) door = DoorBlocksCheatMove(p.location, to);
        if (door) continue;
        const FVector from = p.location;
        if (!StepMove(p.pawn, from, to)) continue;
        if (blk)
            Log("autopilot: PARITY GAP: story blocker %s ('%s') skipped by the hard-stuck teleport after %.0f s with no progress "
                "(its real mechanic did not clear it)",
                ObjectName(blk).c_str(), FullNameProp(blk, "Label").c_str(), secs);
        Log("autopilot: CHEAT hard stuck %.0f s: teleported %s -> %s (path waypoint %u/%u, %.0f uu)", secs, V3(from).c_str(), V3(to).c_str(),
            static_cast<unsigned>(j), static_cast<unsigned>(g_path.size()), Dist(from, to));
        g_wp = j;
        return true;
    }
    Log("autopilot: hard stuck %.0f s: no collision-checked teleport along the path (doors or no path)", secs);
    return false;
}
void ProgressWatchdog(const LocalPlayer& p, const std::string& questId) {
    static float farSince = -1.f;
    static bool farWarned = false;
    if (!g_leader.empty()) {
        PlayerState L;
        const float dL = HostState(L) && L.map == g_map ? Dist(p.location, L.location) : -1.f;
        if (dL > 1500.f) {
            if (farSince < 0.f) farSince = g_now;
            if (g_now - farSince >= 60.f && !farWarned) {
                farWarned = true;
                Log("PROGRESS WARNING: leader mode: %.0f uu from %s for %.0f s (target [%s] %s, path %s %u/%u, tier %d)", dL,
                    g_leader.c_str(), g_now - farSince, KindName(g_target.kind), g_target.name.c_str(), g_pathSrc.c_str(),
                    static_cast<unsigned>(g_wp), static_cast<unsigned>(g_path.size()), g_tier);
            }
        } else {
            if (farWarned) Log("PROGRESS: back within 1500 uu of %s (%.0f uu)", g_leader.c_str(), dL);
            farSince = -1.f;
            farWarned = false;
        }
        return;
    }
    farSince = -1.f;
    farWarned = false;
    static std::string wKey;
    static float wStart = -1.f, wRef = 0.f, wLast = -1.f;
    static FVector wAnchor{};
    static int wStage = 0;
    if (g_role != Role::Objective) {
        wStart = -1.f;
        return;
    }
    Target arrow;
    const bool haveArrow = ReadGps(p, arrow) || ReadQuestArrow(p, arrow);
    const float dArrow = haveArrow ? Dist(p.location, arrow.loc) : 0.f;
    const std::string key = g_map + "|" + questId;
    const float dt = wLast < 0.f ? 0.f : g_now - wLast;
    wLast = g_now;
    if (wStart < 0.f || key != wKey) {
        wKey = key;
        wStart = g_now;
        wRef = dArrow;
        wAnchor = p.location;
        wStage = 0;
        return;
    }
    // Shift 19 (coordinator; 7-Gauntlet): during an escort the arrow is the sister and the host stands by her, so the
    // arrow distance never drops. With the host within 1000 uu of her, progress is hers: she moved 300 uu or her AI
    // took a new route goal (her scripts walk her door to door). Her standing still (a gather, an ambush) for up to
    // 5 min since her last progress is not a stall.
    static FVector sAnchor{};
    static void* sGoal = nullptr;
    static float sProgAt = -1e9f;
    bool escortProg = false, escortWait = false;
    if (g_escortActive && haveArrow && arrow.actor.Valid() && IsA(arrow.actor.a, "Pawn") && dArrow < 1000.f) {
        void* ctrl = GetObjectProp(arrow.actor.a, "Controller");
        void* goal = ctrl ? GetObjectProp(ctrl, "RouteGoal") : nullptr;
        if (Dist(arrow.loc, sAnchor) > 300.f || goal != sGoal) {
            escortProg = true;
            sAnchor = arrow.loc;
            sGoal = goal;
            sProgAt = g_now;
        } else if (g_now - sProgAt < 300.f) {
            escortWait = true;
        }
    }
    // 2026-12-24 (pass 2, 1-Medical: two hard-stuck teleports of a host that was walking a long route): progress is
    // also the remaining route to the current target getting 300 uu shorter (straight-line arrow distance barely
    // moves on a winding 19 km route, or while an explore target on the way is walked to). Same target only, and
    // a real walk (moved 300 uu from the window anchor), not path rebuilds alone.
    static std::string rKey;
    static float rBest = 1e30f;
    float route = -1.f;
    if (g_target.kind != TKind::None && !g_path.empty() && g_wp < g_path.size()) {
        route = Dist(p.location, g_path[g_wp]);
        for (size_t i = g_wp + 1; i < g_path.size(); ++i) route += Dist(g_path[i - 1], g_path[i]);
        route += Dist(g_path.back(), g_target.loc);
    }
    bool routeProg = false;
    if (route >= 0.f) {
        if (rKey != g_target.key) rKey = g_target.key, rBest = route;
        else if (route < rBest - 300.f && Dist(p.location, wAnchor) > 300.f) routeProg = true, rBest = route;
    }
    const bool progressed = escortProg || routeProg || (haveArrow ? dArrow < wRef - 300.f : Dist(p.location, wAnchor) > 300.f);
    if (progressed) {
        if (wStage) Log("PROGRESS: moving again on %s (%s %.0f uu)", questId.c_str(), routeProg ? "route left" : haveArrow ? "arrow at" : "moved",
                        routeProg ? route : haveArrow ? dArrow : Dist(p.location, wAnchor));
        wStart = g_now;
        wRef = dArrow;
        wAnchor = p.location;
        wStage = 0;
        return;
    }
    // Paused: the window start moves with the clock while the bot is busy with something that is not a stall.
    std::string who;
    const char* busy = StoryBusy(who) ? "story script / cutscene"
                       : g_noControl > 0.5f ? "no control"
                       : g_now - g_combatEngagedAt < 5.f && AutoCombatDamagingAny(5.f) ? "combat"  // Shift 15: only a fight that does damage pauses it
                       : g_target.key.rfind("vendtrip:", 0) == 0 || g_target.key.rfind("loot:vend:", 0) == 0 ? "vending"
                       : g_target.key.rfind("sister:", 0) == 0 ? "Little Sister"
                       : escortWait ? "escort: the sister gathers or waits (under 5 min)"
                       : g_hostWaitActive ? "waiting for the follower"  // shift 16: 23:06 STALLED was the 90 s hold
                       : nullptr;
    if (busy) {
        wStart += dt;
        return;
    }
    const float secs = g_now - wStart;
    if (secs >= g_stallSecs && wStage == 0) {
        wStage = 1;
        Log("PROGRESS WARNING: %s quest %s unchanged, %s for %.0f s (target [%s] %s, tier %d): trying an alternative", g_map.c_str(),
            questId.c_str(), haveArrow ? "arrow distance not down 300 uu" : "no arrow, not 300 uu from here", secs, KindName(g_target.kind),
            g_target.name.c_str(), g_tier);
        if (HardStuckJump(p, secs)) {
            wStart = g_now;
            wStage = 0;
            return;
        }
        if (g_target.kind != TKind::None && g_target.kind != TKind::Gps && g_target.kind != TKind::Quest && !g_target.key.empty()) {
            Blacklist(g_target.key, 300.f, "progress watchdog: no progress");
            g_target = Target{};
        } else {
            Penalize("progress watchdog");
        }
        ClearPath();
        g_runScanAt = -1e9f;  // rescan usables / story scripts now
    } else if (secs >= 2.f * g_stallSecs && wStage == 1) {
        wStage = 2;
        Log("PROGRESS STALLED: %s quest %s, no progress for %.0f s (target [%s] %s, tier %d): escalating unstuck", g_map.c_str(), questId.c_str(), secs,
            KindName(g_target.kind), g_target.name.c_str(), g_tier);
        if (!haveArrow && !questId.empty() && NoArrowTeleport(p, questId, secs)) {
            ClearPath();
            wStart = g_now;
            wStage = 0;
            return;
        }
        // 2026-12-23 (2-Fisheries, 3+ min at (-2124, 4760)): stage 1 had no path to jump along (the target was a
        // trigger volume); by now the new target has one, so the collision-checked jump gets a second try.
        if (HardStuckJump(p, secs)) {
            wStart = g_now;
            wStage = 0;
            return;
        }
        // Escalation: re-plan with the current edges penalized and rescan. The unstuck ladder (crouch, jump, ghost,
        // CHEAT within the budget, never at doors) runs on its own as soon as the bot is physically stuck.
        Penalize("progress watchdog escalation");
        if (g_target.kind != TKind::None && g_target.kind != TKind::Gps && g_target.kind != TKind::Quest && !g_target.key.empty()) {
            Blacklist(g_target.key, 300.f, "progress watchdog escalation");
            g_target = Target{};
        }
        g_runScanAt = -1e9f;
        ClearPath();
    } else if (secs >= 4.f * g_stallSecs && wStage == 2) {
        wStage = 1;  // keep trying: another alternative, then another escalation report
        wStart = g_now - g_stallSecs;
    }
}
void Heartbeat(const LocalPlayer& p) {
    PauseWatchdog(p);
    // Ground speed measured from the position (0.5 s samples, walking only): the most and the mean
    // over the heartbeat interval. Pawn.Velocity alone can be what we wrote, not what physics did.
    static FVector sampPos{};
    static float sampAt = -1.f, maxMeas = 0.f, sumMeas = 0.f;
    static int nMeas = 0;
    if (sampAt < 0.f || g_now - sampAt > 2.f) {
        sampPos = p.location;
        sampAt = g_now;
    } else if (g_now - sampAt >= 0.5f) {
        const float sp = Dist2D(p.location, sampPos) / (g_now - sampAt);
        if (p.physics == kPhysWalking && sp > 20.f && sp < 2000.f) {
            maxMeas = std::max(maxMeas, sp);
            sumMeas += sp;
            ++nMeas;
        }
        sampPos = p.location;
        sampAt = g_now;
    }
    if (g_now - g_hbAt < 10.f) return;
    Log("autopilot: hb moved: measured max %.0f mean %.0f uu/s over %d moving samples (velset %.0f)", maxMeas,
        nMeas ? sumMeas / nMeas : 0.f, nMeas, g_velSet);
    maxMeas = sumMeas = 0.f;
    nMeas = 0;
    g_hbAt = g_now;
    const float remaining = g_target.kind == TKind::None ? 0.f : Dist(p.location, g_target.loc);
    // Quest progress (objectives done / needed: "GatherChloro 3/7").
    const QuestInfo q = ReadQuest(p);
    char qp[128];
    snprintf(qp, sizeof(qp), "%s %d/%d", q.id.empty() ? "-" : q.id.c_str(), q.quest ? IntProp(q.quest, "NumberOfObjectivesCompleted", 0) : 0,
             q.quest ? IntProp(q.quest, "NumberOfObjectivesToComplete", 0) : 0);
    // Speed check (the user: "the bots walk at crouch speed"): crouch/walk flags and real speed.
    FVector vel{};
    VecProp(p.pawn, "Velocity", vel);
    Log("autopilot: hb speed: vel=%.0f ground=%.0f crouched=%d wantsCrouch=%d walking=%d (ctrl bRun=%d) crouchLeft=%.1f pmHits=%d",
        sqrtf(vel.X * vel.X + vel.Y * vel.Y), FloatProp(p.pawn, "GroundSpeed", -1.f), GetBoolProp(p.pawn, "bIsCrouched"),
        GetBoolProp(p.pawn, "bWantsToCrouch"), GetBoolProp(p.pawn, "bIsWalking"), p.controller ? IntProp(p.controller, "bRun", -1) : -1,
        g_crouchLeft, g_pmHits);
    Log("autopilot: hb map=%s role=%s quest=%s pos=%s phys=%u target=[%s] %s dist=%.0f (%+.0f in 10 s) path=%s %u/%u len=%.0f "
        "stuck=%.1fs tier=%d events=%d uses=%d move=%s",
        g_map.c_str(), g_role == Role::Follow ? "follow" : "objective", qp, V3(p.location).c_str(), p.physics,
        KindName(g_target.kind), g_target.name.c_str(), remaining, remaining - g_distAtHb, g_pathSrc.c_str(),
        static_cast<unsigned>(g_wp), static_cast<unsigned>(g_path.size()), g_pathLen, g_stuckTime, g_tier, g_stuckEvents,
        g_uses, g_set.move ? "step" : "walk");
    g_distAtHb = remaining;
    ProgressWatchdog(p, q.id);
}

void FollowPath(const LocalPlayer& p, float dt) {
    PERF_SCOPE("ap.follow");
    if (g_path.empty()) return;
    // Advance past reached waypoints.
    while (g_wp + 1 < g_path.size()) {
        const FVector& w = g_path[g_wp];
        // Shift 13 (user: "it keeps missing the stairs"): before a height change (the next waypoint over 40 uu up
        // or down: stairs, a ramp) the waypoint is only reached within 40 uu, and not "passed" from afar.
        const bool stairs = fabsf(g_path[g_wp + 1].Z - w.Z) > 40.f;
        const bool reached = Dist2D(p.location, w) < (stairs ? 40.f : 56.f) && fabsf(p.location.Z - w.Z) < 110.f;
        const bool passed = Dist(p.location, g_path[g_wp + 1]) < Dist(w, g_path[g_wp + 1]) - 20.f &&
                            Dist2D(p.location, w) < (stairs ? 60.f : 200.f);
        if (!reached && !passed) break;
        ++g_wp;
    }
    // Shift 16 (6-Slums 23:39, LiftBathy): the gps path ran down the lift shaft (a waypoint 3,800 uu straight below).
    // The host called the car, then walked/jumped into the open shaft, rode up on the car's roof and pressed the ride
    // button from there: host and Guest2 ended on the roof at the bottom, the gate shut (rollback). A shaft edge (the
    // waypoint over 800 uu up/down and under 600 uu across) is never walked: stand at the landing, call the car
    // (every 20 s) and press the ride button only from inside the car (within 150 uu and 100 uu up/down of it).
    if (fabsf(g_path[g_wp].Z - p.location.Z) > 800.f && Dist2D(g_path[g_wp], p.location) < 600.f) {
        static float callAt = -1e9f;
        void* ride = nullptr;
        void* call = nullptr;
        void* car = nullptr;  // a ride button on this floor, not yet within reach: the car is here, walk in
        float rd = 1e9f, cd = 1e9f, ad = 600.f;
        // 6-Slums 12:54: "ride - call -" with ElevatorButton1 140 uu away in the car and ElevatorCallButton2 160 uu off.
        // ElevatorCallButton is not an ElevatorButton subclass: both classes are scanned. The counts go to the diag.
        std::vector<void*> btns = FindObjectsOfClass("ElevatorButton", "", kLiftButtonScan);
        for (void* c : FindObjectsOfClass("ElevatorCallButton", "", kLiftButtonScan)) btns.push_back(c);
        int nAll = static_cast<int>(btns.size()), nHere = 0;
        void* nearest = nullptr;
        float nearestD = 1e9f;
        for (void* b : btns) {
            if (ActorLevel(b) != ActorLevel(p.pawn)) continue;
            ++nHere;
            const float d = Dist(ActorLoc(b), p.location);
            if (d < nearestD) nearestD = d, nearest = b;
            if (HasI(ClassName(b), "Call")) {
                if (fabsf(ActorLoc(b).Z - p.location.Z) < 150.f && d < cd) cd = d, call = b;
            } else if (fabsf(ActorLoc(b).Z - p.location.Z) < 100.f && Dist2D(ActorLoc(b), p.location) < 150.f && d < rd) {
                rd = d, ride = b;
            } else if (fabsf(ActorLoc(b).Z - p.location.Z) < 100.f && Dist2D(ActorLoc(b), p.location) < ad) {
                ad = Dist2D(ActorLoc(b), p.location), car = b;
            }
        }
        if (!ride && car) {
            FVector in = ActorLoc(car);
            in.Z = p.location.Z;
            g_path.insert(g_path.begin() + static_cast<std::ptrdiff_t>(g_wp), in);
            if (g_wp <= g_pathNodes.size()) g_pathNodes.insert(g_pathNodes.begin() + static_cast<std::ptrdiff_t>(g_wp), -1);
            Log("autopilot: lift: the car is at this landing: walking in to %s (%.0f uu)", ObjectName(car).c_str(), ad);
            return;
        }
        ResetStuck(p.location);  // no steering this frame: g_wantAccel stays false, the pawn stands
        {
            static float dbgAt = -1e9f;
            if (g_now - dbgAt > 10.f) {
                dbgAt = g_now;
                Log("autopilot: lift diag: ride %s call %s (%.0f uu) use.active %d (%s) used %d | buttons %d (%d in this level), nearest %s "
                    "%s at %.0f uu (2D %.0f, dz %.0f) from %s",
                    ride ? ObjectName(ride).c_str() : "-", call ? ObjectName(call).c_str() : "-", cd, g_use.active,
                    g_use.obj.Valid() ? ObjectName(g_use.obj.a).c_str() : "-", ride ? (int)g_used.count(ride) : -1, nAll, nHere,
                    nearest ? ObjectName(nearest).c_str() : "-", nearest ? ClassName(nearest).c_str() : "", nearestD,
                    nearest ? Dist2D(ActorLoc(nearest), p.location) : -1.f, nearest ? ActorLoc(nearest).Z - p.location.Z : 0.f,
                    V3(p.location).c_str());
            }
        }
        if (ride && !g_use.active) {
            g_used.erase(ride);
            StartUse(ride, "lift: ride (in the car)");
        } else if (!ride && call && cd < g_set.useRadius + 100.f && g_now - callAt > 20.f && !g_use.active) {
            callAt = g_now;
            g_used.erase(call);
            StartUse(call, "lift: call the car (shaft edge, not walked)");
        }
        Fail("shaft:" + g_map + V3(g_path[g_wp]), "path: waypoint %s is down/up a lift shaft (%.0f uu): not walked; %s", V3(g_path[g_wp]).c_str(),
             g_path[g_wp].Z - p.location.Z, ride ? "riding from the car" : call ? "calling the car" : "no lift button near: waiting");
        return;
    }
    // Shortcut to the next waypoint when it is in plain view on about the same level.
    if (g_now - g_smoothAt > 0.4f && g_wp + 1 < g_path.size()) {
        g_smoothAt = g_now;
        const FVector& nx = g_path[g_wp + 1];
        // Shift 19 (7-Science 02:02:49-02:09, three wedges): from the corridor above the bulkhead room the host "saw"
        // PathNode62 and skipped PathNode186, the node beside GPGDoor1 (the doorway in), then pressed into a wall
        // 470 uu from PathNode62. A waypoint next to a door (open or closed), or a shortcut line passing one, is
        // walked to, not skipped.
        const FVector& w = g_path[g_wp];
        if (fabsf(nx.Z - p.location.Z) < 60.f && Dist(nx, p.location) < 1200.f && !GateNear(w, 200.f) && !DoorishNearSegment(w, w, 200.f) &&
            !DoorishNearSegment(p.location, nx, 150.f) &&
            Visible(p.pawn, Up(p.location, 30.f), Up(nx, 30.f)) && Visible(p.pawn, Up(p.location, -20.f), Up(nx, -20.f)))
            ++g_wp;
    }
    // Jump edges (R_JUMP) and steps up onto a ledge: jump when close to the edge, once per waypoint.
    {
        static size_t jumpedWp = static_cast<size_t>(-1);
        static const void* jumpedPath = nullptr;
        const int fl = PathEdgeFlags(g_wp);
        const FVector& w = g_path[g_wp];
        const bool up = w.Z - p.location.Z > 45.f && w.Z - p.location.Z < 140.f;
        // reachFlags bits do not follow UE2's R_* layout in this build (fly == proscribed on 12,970 of
        // 14,628 edges in 4-Recreation), so jumps are geometric only; flags are logged raw.
        if (up) {
            if ((jumpedWp != g_wp || jumpedPath != g_path.data()) && Dist2D(p.location, w) < (up ? 160.f : 260.f) && p.physics == kPhysWalking) {
                jumpedWp = g_wp;
                jumpedPath = g_path.data();
                const bool pressed = SetBoolProp(p.controller, "bPressedJump", true);
                Log("autopilot: jump for edge to waypoint %u (%s, %.0f uu up) -> %d", static_cast<unsigned>(g_wp), ReachFlagsStr(fl).c_str(),
                    w.Z - p.location.Z, pressed);
            }
        }
    }
    // Shift 13: the leader crouched here (vent, crawl space): crouch too.
    if (g_pathSrc == "trail" && g_wp < g_pathFlags.size() && (g_pathFlags[g_wp] & 1)) {
        if (g_crouchLeft <= 0.f) SetCrouch(p.pawn, p.controller, true);
        g_crouchLeft = std::max(g_crouchLeft, 0.6f);
        g_crouchFrom = p.location;
    }
    Steer(p, g_path[g_wp], dt);
    Stuck(p, dt);
}

void ScanRunningScripts() {
    g_runScanAt = g_now;
    std::set<void*> now;
    for (void* sc : FindObjectsOfClass("Script", "", 20000)) {
        if (GetBoolProp(sc, "bIsExecuting") != 1 || HasI(ClassName(sc), "Training")) continue;
        now.insert(sc);
        if (!g_runSince.count(sc)) g_runSince[sc] = g_pawnAge < 3.f ? -1e9f : g_now;
    }
    for (auto it = g_runSince.begin(); it != g_runSince.end();) it = now.count(it->first) ? std::next(it) : g_runSince.erase(it);
}
// A story script this copy caused (see g_runSince) is still running: hold still.
float g_holdStillUntil = -1e9f;  // Little Sister choice sequence: no steering, facing or combat
bool StoryBusy(std::string& who) {
    if (g_now < g_holdStillUntil) {
        who = "LittleSisterChoice (rescue/harvest sequence)";
        return true;
    }
    if (g_now - g_runScanAt >= 0.5f) ScanRunningScripts();
    const bool follow = g_role == Role::Follow;
    for (auto& r : g_runSince) {
        const float since = r.second;
        if (since < -1e8f || g_now - since > 15.f) continue;
        if (!follow && (since < g_storyActAt - 0.5f || since > g_storyActAt + 20.f)) continue;
        who = GetNameProp(r.first, "Label");
        if (who.empty()) who = ObjectName(r.first);
        if (HasI(who, "Reminder") || HasI(who, "Loop")) continue;  // nag / ambient loops: never done
        // Blood alcohol bookkeeping after a drink (4-Recreation BloodAlcoholLevel/DecrementBAL): not story.
        if (HasI(who, "BAL") || HasI(who, "Alcohol")) continue;
        return true;
    }
    return false;
}

// Host leading: a plain save ("SAVEGAME", the engine names it by time) once the player has control
// in a new level, and every 10 minutes, so a relaunch with Continue starts here. Shift 2: after a
// relaunch Continue loaded 2-Fisheries finished instead of 2-SubBay (no arrival save in 2-SubBay).
float g_saveAt = -1e9f;
std::string g_savedMap;
// Progress saves (host, objective role), so Continue after a relaunch starts where the run was:
// on arrival in a level, when the open quest changes or one of its objectives completes (at most
// every 20 s), every 10 minutes, and on `!autopilot save` (before a deliberate restart; it waits up
// to 20 s for running story scripts, then saves anyway, and logs "progress save (command) ... -> 1").
std::string g_savedQuest;
float g_saveCmdAt = -1.f;
void SaveProgress(const LocalPlayer& p) {
    if (!IsHost() || g_pawnAge < 15.f) return;
    // Never from the front end or the Museum of Orphaned Concepts (13:19: a copy whose menu keys
    // landed on the Museum wrote a 187 KB save that Continue would have loaded).
    if (EqI(g_map, "Museum") || EqI(g_map, "Entry") || g_map.empty()) return;
    const bool cmd = g_saveCmdAt >= 0.f;
    if (!cmd && (g_role != Role::Objective || p.physics != kPhysWalking)) return;
    const QuestInfo q = ReadQuest(p);
    const std::string questNow = q.id + "#" + std::to_string(q.quest ? IntProp(q.quest, "NumberOfObjectivesCompleted", 0) : 0);
    const bool arrival = g_savedMap != g_map;
    const bool quest = !g_savedQuest.empty() && questNow != g_savedQuest && g_now - g_saveAt > 20.f;
    if (g_savedQuest.empty()) g_savedQuest = questNow;
    if (!cmd && !arrival && !quest && g_now - g_saveAt < 600.f) return;
    std::string who;
    if (StoryBusy(who) && !(cmd && g_now - g_saveCmdAt > 20.f)) return;
    const char* why = cmd ? "command" : arrival ? "arrival" : quest ? "quest progress" : "every 10 min";
    g_saveAt = g_now;
    g_savedMap = g_map;
    const std::string before = g_savedQuest;
    g_savedQuest = questNow;
    g_saveCmdAt = -1.f;
    const bool ok = ExecConsole(L"SAVEGAME Autopilot");
    Log("autopilot: progress save (%s) on %s, quest %s (was %s) -> %d", why, g_map.c_str(), questNow.c_str(), before.c_str(), ok);
}

// Camera test (security sync): `!autopilot camtest <camera>` puts this player 450 uu in front of the
// camera, facing it, and `!autopilot camwatch <camera> [s]` logs the camera's state and the security
// bots of the level once a second (both copies), so a spot, the alarm and the summoned bots can be
// compared between host and guest.
ActorRef g_camWatch;
float g_camWatchUntil = 0.f, g_camWatchAt = 0.f;
void CamWatchTick(const LocalPlayer& p) {
    if (!g_camWatch.Valid() || g_now > g_camWatchUntil || g_now - g_camWatchAt < 1.f) return;
    g_camWatchAt = g_now;
    void* c = g_camWatch.a;
    void* tgt = GetObjectProp(c, "SpecificTarget");
    // SecurityCamera.GetAlarmTarget(): whom the camera has spotted (a remote player is its puppet body).
    void* alarmTgt = nullptr;
    {
        const int size = FunctionParmsSize(c, L"GetAlarmTarget");
        const int ro = FunctionParamOffset(c, L"GetAlarmTarget", "ReturnValue");
        uint8_t parms[16] = {};
        if (size > 0 && size <= 16 && ro >= 0 && CallFunction(c, L"GetAlarmTarget", parms, sizeof(parms))) memcpy(&alarmTgt, parms + ro, 4);
    }
    int bots = 0;
    std::string names;
    for (void* a : FindObjectsOfClass("Pawn", "", 100000)) {
        if (ActorLevel(a) != ActorLevel(p.pawn) || !HasI(ClassName(a), "SecurityBot") || FloatProp(a, "Health", 0.f) <= 0.f) continue;
        ++bots;
        if (names.size() < 200) names += " " + ObjectName(a);
    }
    uint8_t ai = 0, vis = 0;
    const int oa = FindPropertyOffset(c, "AIState"), ov = FindPropertyOffset(c, "VisionState");
    if (oa >= 0) Rd(U(c) + oa, ai);
    if (ov >= 0) Rd(U(c) + ov, vis);
    const int owner = alarmTgt ? PuppetOwnerOf(alarmTgt) : -1;
    Log("autopilot: camwatch %s AIState %u VisionState %u SpecificTarget %s AlarmTarget %s%s health %.0f | %d live security bots%s | me at %.0f uu",
        ObjectName(c).c_str(), ai, vis, tgt ? ObjectName(tgt).c_str() : "None", alarmTgt ? ObjectName(alarmTgt).c_str() : "None",
        owner >= 0 ? (" (puppet of player " + std::to_string(owner) + ")").c_str() : (alarmTgt == p.pawn && alarmTgt ? " (me)" : ""),
        FloatProp(c, "Health", -1.f), bots, names.c_str(), Dist(p.location, ActorLoc(c)));
}
void CamTest(const LocalPlayer& p, const char* arg) {
    // camtest <actor> [dist]: in front of the actor (a camera; for tests also a Little Sister).
    char name[128] = {};
    float want = 0.f;
    sscanf_s(arg, "%127s %f", name, static_cast<unsigned>(sizeof(name)), &want);
    void* c = FindActorByName(p, name);
    if (!c) {
        Log("autopilot: camtest: no actor '%s'", name);
        return;
    }
    FRotator r{};
    const int ro = FindPropertyOffset(c, "Rotation");
    if (ro >= 0) Rd(U(c) + ro, r);
    const float yaw = (r.Yaw & 0xFFFF) * 3.14159265f / 32768.f;
    const FVector cl = ActorLoc(c);
    bool ok = false;
    FVector at{};
    const bool pawn = IsA(c, "Pawn");
    for (float d : {want > 0.f ? want : 450.f, 350.f, 600.f, 250.f, 150.f})
        for (float z : {pawn ? 0.f : -150.f, -250.f, -50.f, 40.f, -350.f}) {
            at = {cl.X + cosf(yaw) * d, cl.Y + sinf(yaw) * d, cl.Z + z};
            if ((ok = ApMove(p.pawn, at, false))) goto placed;
        }
placed:
    g_faceSnap = true;
    Face(p.pawn, ActorLoc(p.pawn), cl, true);
    g_faceSnap = false;
    Log("autopilot: CHEAT camtest %s (yaw %d) at %s: placed %d at %s", ObjectName(c).c_str(), r.Yaw, V3(cl).c_str(), ok, V3(ActorLoc(p.pawn)).c_str());
}

// ---- Vita-Chamber exit (shift 11, user: "a bot and I died and the bot pushed me slightly into the wall") ----
// After a respawn (a jump of over 800 uu that lands within 250 uu of a chamber's start) or a load next to a
// chamber, the bot first walks 300 uu out along the chamber's exit direction, stopping while a player pawn
// is within 80 uu ahead. Max 8 s.
struct Vita { FVector at, dir; };
std::vector<Vita> g_vitas;
std::string g_vitaMap;
const std::vector<Vita>& Vitas(const LocalPlayer& p) {
    if (g_vitaMap != g_map) {
        g_vitaMap = g_map;
        g_vitas.clear();
        for (auto& [d, a] : FindNearestActors("BaseResurrectionStation", p.location, 64)) {
            if (FunctionParmsSize(a, L"GetPlayerStartCoords") != 0x30) continue;
            FVector c[4] = {};
            if (!CallFunction(a, L"GetPlayerStartCoords", c, sizeof(c))) continue;
            FVector dir{c[1].X, c[1].Y, 0.f};
            const float l = Len2D(dir);
            if (!(l > 0.01f) || !(fabsf(c[0].X) < 1e6f)) continue;
            g_vitas.push_back({c[0], Mul(dir, 1.f / l)});
        }
        Log("autopilot: %u Vita-Chamber start(s) on %s", static_cast<unsigned>(g_vitas.size()), g_map.c_str());
    }
    return g_vitas;
}
// Other players' bodies here (puppets) and, on a client, the host's puppet too.
bool PlayerPawnAhead(const LocalPlayer& p, const FVector& dir, float range) {
    for (void* a : PuppetActors()) {
        if (!a) continue;
        const FVector d = Sub(ActorLoc(a), p.location);
        if (fabsf(d.Z) > 120.f) continue;
        const float along = d.X * dir.X + d.Y * dir.Y;
        const float side = fabsf(d.X * dir.Y - d.Y * dir.X);
        if (along > -10.f && along < range && side < 60.f) return true;
    }
    return false;
}
bool VitaExitTick(const LocalPlayer& p, float dt) {
    static FVector last{};
    static bool haveLast = false, loadChecked = false;
    static float until = -1.f, blockedFor = 0.f;
    static FVector exitTo{}, exitDir{};
    static void* pawnSeen = nullptr;
    if (p.pawn != pawnSeen) {
        pawnSeen = p.pawn;
        haveLast = false;
        loadChecked = false;
    }
    const bool jumped = haveLast && Dist(p.location, last) > 800.f;
    last = p.location;
    haveLast = true;
    // Standing in a chamber's doorway for over 3 s (a player may respawn there): walk out too.
    static float inDoorway = 0.f;
    bool doorway = false;
    if (until < 0.f)
        for (auto& v : Vitas(p))
            if (Dist2D(v.at, p.location) < 150.f && fabsf(v.at.Z - p.location.Z) < 150.f) doorway = true;
    inDoorway = doorway ? inDoorway + dt : 0.f;
    if (jumped || !loadChecked || inDoorway > 3.f) {
        inDoorway = 0.f;
        const bool onLoad = !loadChecked;
        loadChecked = true;
        for (auto& v : Vitas(p)) {
            if (Dist2D(v.at, p.location) > 250.f || fabsf(v.at.Z - p.location.Z) > 150.f) continue;
            exitDir = v.dir;
            exitTo = Add(v.at, Mul(v.dir, 300.f));
            exitTo.Z = p.location.Z;
            until = g_now + 8.f;
            blockedFor = 0.f;
            Log("autopilot: %s at the Vita-Chamber %s: walking 300 uu out to %s first", onLoad ? "loaded" : jumped ? "respawned" : "standing in the doorway", V3(v.at).c_str(), V3(exitTo).c_str());
            break;
        }
    }
    if (until < 0.f) return false;
    if (g_now > until || Dist2D(p.location, exitTo) < 50.f) {
        Log("autopilot: Vita-Chamber exit done at %s (%s)", V3(p.location).c_str(), g_now > until ? "8 s" : "reached");
        until = -1.f;
        return false;
    }
    FVector d = Sub(exitTo, p.location);
    d.Z = 0.f;
    const float len = Len2D(d);
    const FVector dir = len > 1.f ? Mul(d, 1.f / len) : exitDir;
    if (PlayerPawnAhead(p, dir, 80.f)) {  // never shove a player (the velocity write pushes pawns)
        blockedFor += dt;
        (void)blockedFor;  // no Steer this frame: the pawn stops
        return true;
    }
    Steer(p, exitTo, dt);
    return true;
}

void Tick(float dt) {
    g_wantAccel = false;  // set again by Steer when the autopilot walks this frame
    LocalPlayer p = ReadLocalPlayer();
    g_faceDt = dt;
    g_facePc = p.controller;
    if (!g_on || g_role != Role::Follow) g_catchup = 1.f;
    if (p.pawn && g_now - g_pmSeenAt < 0.5f && g_on) SetFloatPropAp(p.pawn, "GroundSpeed", g_runGs);
    // The GathererChoice prompt is up only ~1 s while the view is on her (15:15, 15:17 it popped
    // before the next sister visit could press): answer it the frame it is up.
    // 2026-12-26 (3-Market, guest-led): the host, following the guest leader, passed the sister first and took the
    // choice the leader was sent for. A copy following a named leader leaves the choice to the leader.
    if (g_on && p.pawn && !(g_role == Role::Follow && !g_leader.empty()) && GathererChoicePromptUp()) {
        static float pressedAt = -1e9f;
        if (g_now - pressedAt > 1.5f) {
            pressedAt = g_now;
            const bool harvest = g_set.sisters == 1 || (g_set.sisters == 2 && g_sisterChoices % 2 == 1);
            const bool ok = ExecConsole(harvest ? L"HarvestGathererExec" : L"SaveGathererExec");
            Log("autopilot: Little Sister prompt up: %s (choice #%d, on the prompt frame) -> %d", harvest ? "HARVEST" : "RESCUE",
                g_sisterChoices + 1, ok);
            // 15:22:35 the sequence ran 2.5 s, then the autopilot turned to her again and walked off: it
            // never completed (OnCompletedExorcisingGatherer) and was redone at 15:22:56. Stand still 10 s.
            g_holdStillUntil = g_now + 10.f;
            AutoCombatHoldOff(10.f, "Little Sister choice sequence");
        }
    }
    const std::string map = CurrentMapName();
    static uintptr_t s_lvlSwapAp = 0;  // same-map reloads too (see LevelSwapped)
    if (LevelSwapped(s_lvlSwapAp) | (map != g_map)) ResetForMap(map);
    if (!p.pawn || !p.controller) {
        g_lastPawn = nullptr;
        return;
    }
    HookProcessMove(p);
    TrailTick(p);
    if (p.pawn != g_lastPawn) {
        if (g_ghosting) g_ghosting = false;
        g_lastPawn = p.pawn;
        g_pawnAge = 0.f;
        Log("autopilot: new pawn %s on %s at %s", ClassName(p.pawn).c_str(), g_map.c_str(), V3(p.location).c_str());
        // Walk mode off (Ctrl = ToggleWalk; WalkModifierOff is what the toggle runs), so the run state
        // is the same on every copy after a load.
        Log("autopilot: run mode: WalkModifierOff -> %d", CallFunction(p.controller, L"WalkModifierOff", nullptr, 0));
        ResetStuck(p.location);
    }
    g_pawnAge += dt;
    if (g_stepUntil > 0.f && g_now > g_stepUntil) {
        g_stepUntil = -1.f;
        g_set.move = 0;
        Log("autopilot: back to walking (real movement) after 60 s of step moves");
    }
    if (g_pawnAge < 2.f) return;  // let a freshly loaded level settle
    if (g_on && VitaExitTick(p, dt)) return;
    // The autopilot never pauses. A pause-movie screen is the Remastered "Golden Film Reels / You've
    // unlocked an episode of the Director's Commentary" splash that ActionChangeLevel shows at the
    // end of a level: the level change waits for it. Its BACK is the movie's CancelOrExit.
    {
        static float pausedFor = 0.f, nextTry = 0.f;
        static int tries = 0;
        // 2026-12-25: the hacking screen pauses the game and is a Flash movie: the real-hack driver ("!autopilot hack",
        // escort hacks) is advanced here (wall clock), and the screen is never closed with CancelOrExit as a splash.
        if (g_rh.obj && (FlashMoviePlaying() || RealHackBusy())) {
            EscortHackTick(p);
            if (FlashMoviePlaying()) return;
        }
        if (FlashMoviePlaying()) {
            pausedFor += dt;
            // Horde 6-Slums 12:45:15 (recording match): the host died, a pause movie came up, and CancelOrExit on it
            // quit to the main menu and ended the match for all 4. In an arena mode the autopilot never presses it
            // (the movie is logged; the respawn flow goes on under it).
            if (PvpModesAnyMode()) {
                static float said = -1e9f;
                if (g_now - said > 30.f) {
                    said = g_now;
                    Log("autopilot: pause movie up %.0f s in an arena mode: left alone (no CancelOrExit)", pausedFor);
                }
            } else if (pausedFor > 1.5f && g_now >= nextTry) {
                nextTry = g_now + 2.f;
                const bool ok = FlashCallVoid(L"CancelOrExit");
                Log("autopilot: pause screen up for %.0f s (Golden Film Reel splash?): CancelOrExit -> %d (%d)", pausedFor, ok, ++tries);
            }
            return;
        }
        pausedFor = 0.f;
    }
    Survive(p);
    HostDownTakeover(p);
    Heartbeat(p);
    QuestStallKill(p);
    // Combat (AutopilotCombat=1): decided here, carried out below once the player has control.
    const bool combatOk = !g_ghosting && !g_use.active && g_settle <= 0.f && g_crouchLeft <= 0.f &&
                          (p.physics == kPhysWalking || p.physics == kPhysFalling || p.physics == kPhysSwimming);
    const CombatOrder fight = AutoCombatTick(p, dt, combatOk);
    if (fight.run) g_fleeRunUntil = g_now + 1.f;
    if (fight.engaged) g_combatEngagedAt = g_now;

    // Low edges: a reachspec lower than the standing pawn (crawl spaces) is walked crouched.
    {
        if (g_crawlLeft > 0.f) {
            g_crawlLeft -= dt;
            SetCrouch(p.pawn, p.controller, true);
            g_crouchLeft = (std::max)(g_crouchLeft, 1.5f);
            if (g_crawlLeft > 0.f) ResetStuck(p.location);  // no unstuck tiers while crawling
            else Log("autopilot: crawl time over at %s", V3(p.location).c_str());
        }
        int eh = PathEdgeHeight(g_wp);
        if (CrawlSpaceNear(p.location, 250.f)) eh = 1;  // stay down within 250 uu of a crawl space
        // ReachSpec.CollisionHeight reads -1 on every edge (no such property here). A crawl-space hatch marks the
        // low section instead: within 150 uu (2D, dz < 200) of the pawn or the next waypoint -> crouch.
        if (eh <= 0 && g_wp < g_path.size()) {
            DoorishNearSegment(p.location, p.location, 0.f);  // fills g_doorish for this map
            for (auto& d : g_doorish) {
                if (!d.Valid() || !HasI(ClassName(d.a), "CrawlSpace")) continue;
                const FVector dl = ActorLoc(d.a);
                if ((Dist2D(dl, p.location) < 150.f && fabsf(dl.Z - p.location.Z) < 200.f) ||
                    (Dist2D(dl, g_path[g_wp]) < 150.f && fabsf(dl.Z - g_path[g_wp].Z) < 200.f)) {
                    eh = 1;
                    break;
                }
            }
        }
        static float stand = 0.f;  // standing CollisionHeight, read while not crouched
        if (GetBoolProp(p.pawn, "bIsCrouched") != 1) stand = FloatProp(p.pawn, "CollisionHeight", stand);
        // Crawl tunnels with no crawl-space actor (1-Medical's vent to the Incinerate office): FastTrace reads them
        // clear at every height (stuck-probe fans), so low spots are learned: where a crouch got this pawn moving
        // again after being stuck standing. Within 120 uu of one (dz < 120) it crouches before getting stuck.
        if (eh <= 0)
            for (const FVector& c : g_crawlSpots[g_map])
                if (Dist2D(c, p.location) < 120.f && fabsf(c.Z - p.location.Z) < 120.f) {
                    eh = 1;
                    break;
                }
        if (eh > 0 && stand > 0.f && static_cast<float>(eh) < stand - 1.f) {
            if (g_crouchLeft < 1.f) {
                SetCrouch(p.pawn, p.controller, true);
                if (!g_crouchLogged)
                    Log("autopilot: crouching through a low gap at %s (reachspec CollisionHeight %d < pawn %.0f, waypoint %u)", V3(p.location).c_str(), eh, stand,
                        static_cast<unsigned>(g_wp));
                g_crouchLogged = true;
                g_crouchFrom = p.location;
            }
            g_crouchLeft = (std::max)(g_crouchLeft, 1.5f);
        }
    }
    if (g_crouchLeft > 0.f) {
        g_crouchLeft -= dt;
        g_crouchTotal += dt;
        // Moving while crouched after being stuck standing: a low gap. Stay down until 1.5 s after it, at most 15 s.
        const int ov = FindPropertyOffset(p.pawn, "Velocity");
        FVector v{};
        if (ov >= 0) Rd(reinterpret_cast<uintptr_t>(p.pawn) + ov, v);
        const float sp = sqrtf(v.X * v.X + v.Y * v.Y);
        if (sp > 60.f && Dist(p.location, g_crouchFrom) > 40.f && g_crouchTotal < 15.f && Dist(p.location, g_crouchFrom) < 400.f && g_crouchLeft < 1.5f) {
            if (!g_crouchLogged) {
                Log("autopilot: crouching through a low gap at %s (moving %.0f uu/s crouched): low spot learned", V3(p.location).c_str(), sp);
                auto& spots = g_crawlSpots[g_map];
                bool known = false;
                for (const FVector& c : spots) known = known || Dist(c, g_crouchFrom) < 80.f;
                if (!known && spots.size() < 64) spots.push_back(g_crouchFrom);
            }
            g_crouchLogged = true;
            g_crouchLeft = 1.5f;
        }
        if (g_crouchLeft <= 0.f) {
            SetCrouch(p.pawn, p.controller, false);
            if (g_crouchLogged) Log("autopilot: standing up after %.1f s crouched at %s", g_crouchTotal, V3(p.location).c_str());
            g_crouchLogged = false;
            g_crouchTotal = 0.f;
        }
    }
    // Full run speed outside a deliberate crouch step: a crouch or walk left on (by a save, a
    // restart, a pawn change) slowed both players to ~35-120 uu/s. Checked every second.
    {
        static float at = -1e9f;
        static void* lastPawn = nullptr;
        if (p.pawn != lastPawn || g_now - at >= 1.f) {
            const bool changed = p.pawn != lastPawn;
            lastPawn = p.pawn;
            at = g_now;
            // (GroundSpeed reads 0.45 on a normal run too: it is in other units, `set ... 450` -> 0.45.)
            const int wc = GetBoolProp(p.pawn, "bWantsToCrouch"), wk = GetBoolProp(p.pawn, "bIsWalking");
            if (g_crouchLeft <= 0.f && (wc == 1 || wk == 1 || changed)) {
                if (wc == 1) SetCrouch(p.pawn, p.controller, false);
                if (wk == 1) SetBoolProp(p.pawn, "bIsWalking", false);
                if (wc == 1 || wk == 1) Fail("speedfix:" + ObjectName(p.pawn), "speed: crouch %d / walk %d were on outside a crouch step: cleared", wc, wk);
            }
        }
    }
    if (g_ghosting) {
        g_ghostLeft -= dt;
        if (g_ghostLeft <= 0.f || g_path.empty() || (g_flying && Dist(p.location, g_path.back()) < 50.f)) {
            EndGhost(p.pawn);
            ResetStuck(ActorLoc(p.pawn));
        } else if (g_ghostMoved >= g_ghostBudget || Dist(p.location, g_ghostFrom) >= g_ghostBudget - 60.f) {
            // Shift 9: hops ended 453-518 uu from where they began with a 400 budget; the displacement counts too.
            EndGhost(p.pawn);
            ResetStuck(ActorLoc(p.pawn));
        } else {
            g_ghostMoved += StepAlongPath(p, std::min({350.f * std::min(dt, 0.1f), g_ghostBudget - g_ghostMoved,
                                                       std::max(0.f, g_ghostBudget - 60.f - Dist(p.location, g_ghostFrom))}), true);
        }
        return;
    }
    if (g_use.active) {
        UseStep(p, dt);
        return;
    }
    if (g_photo.active && p.physics == kPhysWalking) {
        ResetStuck(p.location);
        if (PhotoStep(p)) return;
    }
    // No control: cutscene, bathysphere ride, scripted move (PHYS_None / RootMotion / Interpolating).
    if (p.physics == 0 || p.physics == 3 || p.physics == 9 || p.physics == 11) {
        if (!g_waitLogged) Log("autopilot: waiting, player has no control (physics %u)", p.physics);
        g_waitLogged = true;
        ResetStuck(p.location);
        // A scripted root-motion sequence that never ends (its script is gone): after 240 s, walk again (the plasmid scene alone takes ~2 min: PlasmidODThree waits 110 s).
        g_noControl += dt;
        std::string who;
        if (g_noControl > 240.f && p.physics == 3 && !StoryBusy(who)) {
            const bool ok = ActorSetPhysics(p.pawn, kPhysWalking);
            Log("autopilot: no control for %.0f s in root motion and no story script running: PHYS_Walking (%d)", g_noControl, ok);
            g_noControl = 0.f;
        }
        return;
    }
    g_noControl = 0.f;
    // 2026-12-25 (7-Gauntlet pass 2, guest): a tier-5 ghost ended at (480, 480, 18) wedged in geometry in PHYS_Falling
    // that never landed. It hung there 10 min: the leash and the unstuck tiers only run while walking, and the cheat
    // budget refused another ghost. Falling but not moving 5 uu in 8 s: PHYS_Walking; still pinned 8 s later: the
    // nearest nav node within 400 uu (logged CHEAT).
    {
        static FVector pinAt{};
        static float pinSince = -1.f;
        static int pinStep = 0;
        if (p.physics != kPhysFalling || Dist(p.location, pinAt) > 5.f) {
            pinAt = p.location;
            pinSince = g_now;
            if (p.physics != kPhysFalling) pinStep = 0;
        } else if (g_now - pinSince > 8.f) {
            pinSince = g_now;
            if (pinStep++ == 0) {
                const bool ok = ActorSetPhysics(p.pawn, kPhysWalking);
                Log("autopilot: falling without moving for 8 s at %s (wedged): PHYS_Walking (%d)", V3(p.location).c_str(), ok);
            } else {
                for (int ni : NearestNodes(p.location, 6, 400.f, 300.f)) {
                    const FVector land = Up(g_nodes[ni].p, 30.f);
                    MoveActorTo(p.pawn, land, true);
                    ActorSetPhysics(p.pawn, kPhysFalling);
                    Log("autopilot: CHEAT still wedged falling at %s: moved to nav node %s (%.0f uu)", V3(p.location).c_str(),
                        V3(land).c_str(), Dist(land, p.location));
                    pinStep = 0;
                    break;
                }
            }
        }
    }
    SaveProgress(p);
    if (g_waitLogged) Log("autopilot: control is back (physics %u)", p.physics), g_controlBackAt = g_now;
    g_waitLogged = false;
    if (g_settle > 0.f) {
        g_settle -= dt;
        ResetStuck(p.location);
        return;
    }
    static float engStart = -1.f;
    if (!fight.engaged) engStart = -1.f;
    else if (engStart < 0.f) engStart = g_now;
    if (fight.engaged) {
        // Fighting: the route waits (its clocks too), the aim and trigger belong to combat.
        // Shift 15 (user: "aiming at enemies through floors ... eating up quest time"): a fight that has dealt no
        // damage for 3 s (after the first 3 s) does not hold the route: walk the route, combat keeps aim and trigger.
        // PvP: never (the route is "follow the host", i.e. walk onto an opponent; user: they stacked on each other).
        const bool walkOn = !AutoCombatPvpFight() && !fight.move && g_now - engStart > 3.f && !AutoCombatDamagingAny(3.f) && !g_path.empty();
        if (walkOn) {
            static float said = -1e9f;
            if (g_now - said > 30.f) {
                said = g_now;
                Log("autopilot: combat dealt no damage for 3 s: the route goes on while combat aims");
            }
            FollowPath(p, dt);
            AutoCombatAim(p, dt);
            return;
        }
        if (AutoCombatPvpFight() && SeparationStep(p, dt)) {
            // too close to another pawn: pushed apart this frame
        } else if (fight.move && fight.path) {
            // Melee target behind a wall or on another level: walk the nav path to it.
            static std::vector<FVector> cpath;
            static FVector cgoal{};
            static float cAt = -1e9f;
            static size_t cwp = 0;
            if (Dist(cgoal, fight.moveTo) > 150.f || g_now - cAt > 2.f) {
                cgoal = fight.moveTo;
                cAt = g_now;
                cpath.clear();
                cwp = 0;
                Target tt;
                tt.loc = fight.moveTo;
                std::vector<int> idx;
                if (AStar(p, tt, idx))
                    for (int i : idx) cpath.push_back(g_nodes[i].p);
                cpath.push_back(fight.moveTo);
            }
            while (cwp + 1 < cpath.size() && Dist2D(p.location, cpath[cwp]) < 70.f && fabsf(p.location.Z - cpath[cwp].Z) < 120.f) ++cwp;
            Steer(p, cwp < cpath.size() ? cpath[cwp] : fight.moveTo, dt);
        } else if (fight.move) {
            Steer(p, fight.moveTo, dt);
        }
        AutoCombatAim(p, dt);
        // Shift 9 (17:53): the guest stood 2 min at a wrench fight (0 hits, a Big Daddy in the way) while the host
        // walked on 1,500+ uu. A follower whose leader is over 1500 uu away fights at most 15 s, then follows.
        if (g_role == Role::Follow && !AutoCombatPvpFight()) {  // PvP: no leash to the host (an opponent in FFA)
            static float farSince = -1.f;
            float nearest = 1e9f;
            for (const PlayerState& r : RemotePlayers())
                if (r.ageMs < 3000) nearest = (std::min)(nearest, Dist(r.location, p.location));
            if (nearest < 1500.f || nearest >= 1e9f) farSince = -1.f;
            else if (farSince < 0.f) farSince = g_now;
            else if (g_now - farSince > 15.f) {
                farSince = -1.f;
                AutoCombatHoldOff(20.f, "the leader is over 1500 uu away: following");
            }
        }
        // Combat must not hold the route forever (15:06: 4 min in place chasing Cobb on his balcony, the
        // stuck clock reset every frame). 20 s within 80 uu and no damage dealt -> stand combat down 20 s.
        {
            static FVector holdAt{};
            static float holdSince = -1.f;
            if (holdSince < 0.f || Dist(p.location, holdAt) > 80.f) {
                holdAt = p.location;
                holdSince = g_now;
            } else if (g_now - holdSince > 20.f) {
                const bool damaging = AutoCombatDamagingAny(20.f);
                holdSince = -1.f;
                if (!damaging) {
                    Fail("combatstall", "combat held the route 20 s at %s without moving or damage: route takes over (path %s, %u waypoints)",
                        V3(p.location).c_str(), g_pathSrc.c_str(), static_cast<unsigned>(g_path.size()));
                    AutoCombatHoldOff(20.f, "held the route 20 s without progress");
                }
            }
        }
        ResetStuck(p.location);
        g_bestAt += dt;
        g_targetSince += dt;
        return;
    }
    if (AutoCombatPvpFight() && SeparationStep(p, dt)) return;  // PvP: no stacking out of a fight either
    if (g_now < g_drainHoldUntil) {
        static float said = -100.f;
        if (g_now - said > 5.f) Log("autopilot: holding still while draining Fontaine (%.1f s left)", g_drainHoldUntil - g_now);
        said = g_now;
        ResetStuck(p.location);
        return;
    }
    // 2026-12-26 (3-Market host, 6-Resi guest): the rescue/harvest sequence began, the autopilot walked on, and the
    // sequence was cut off: no ADAM, no result, the sister locked. Hold still until it ends.
    if (MySisterSequenceRunning()) {
        static float said = -100.f;
        if (g_now - said > 5.f) Log("autopilot: holding still while my Little Sister sequence runs");
        said = g_now;
        ResetStuck(p.location);
        return;
    }
    {
        std::string who;
        // Shift 9 (17:55): MimicSwapA fired as the host stepped into the mimic-room doorway; it held still there,
        // the script slammed and locked the entry door, and the host ended up outside, locked out for good.
        // Never stand still in a doorway: within 250 uu of a door the route goes on through it.
        bool inDoorway = false;
        for (auto& g : g_gates)
            if (g.Valid() && Dist2D(ActorLoc(g.a), p.location) < 250.f && fabsf(ActorLoc(g.a).Z - p.location.Z) < 200.f) inDoorway = true;
        // Shift 14 (6-Resi 21:44): followers held still for ambient scripts (SeeDoorGirl, GathCripHeadTrackOut) while the
        // leader walked on, and fell 1,100 uu behind. In leader mode a follower over 600 uu from the leader keeps walking.
        bool leaderAway = false;
        if (!g_leader.empty() && g_role == Role::Follow) {
            PlayerState L;
            leaderAway = HostState(L) && L.map == g_map && Dist(L.location, p.location) > 600.f;
        }
        // Shift 20: no story hold in the Fontaine fight (Script_AtlasTeleports01 and Conv_TenenbaumHitWithNeedle held
        // the host through the 12 s drain window, 04:49:51-04:50:07).
        if (!g_use.active && !inDoorway && !leaderAway && !FontaineNow(p) && StoryBusy(who)) {
            if (g_busyLogged != who) Log("autopilot: holding still while story script '%s' runs", who.c_str());
            g_busyLogged = who;
            // 2026-12-23 (1-Welcome GathererIntro: the guest stood beside the host facing a wall while the host watched
            // the scene through the grate): a follower in a story hold looks where the host looks.
            if (g_role == Role::Follow) {
                PlayerState h;
                if (HostState(h) && h.map == g_map && Dist(h.location, p.location) < 800.f) {
                    SetActorRotation(p.pawn, FRotator{0, h.rotation.Yaw, 0});
                    SetViewRotation(h.rotation);
                }
            }
            ResetStuck(p.location);
            return;
        }
        if (!g_busyLogged.empty()) Log("autopilot: story script '%s' done (or 15 s); moving on", g_busyLogged.c_str());
        g_busyLogged.clear();
    }
    if (g_exitWait > 0.f) {
        g_exitWait -= dt;
        if (g_exitWait <= 0.f) Log("autopilot: still on %s after reaching the exit; looking for something else", g_map.c_str());
        ResetStuck(p.location);
        return;
    }

    // --- PvP hunt (both roles) ---------------------------------------------------------------------------
    // Coordinator 2026-12-22 (Medical FFA, 11:15:23-51): the host walked its story route and Guest2 followed the
    // host's trail; neither looked for an opponent and both stood still 30 s. In a FFA/TDM match: walk the nav
    // path towards the nearest opponent; autocombat takes over once it is in sight (range bands).
    if (AutoCombatPvpFight() && !g_manual) {  // a test "goto" wins over the hunt
        PERF_SCOPE("ap.hunt");
        FVector at{};
        std::string who;
        const bool horde = PvpModesHordeActive();
        HordeSpreadMetric(p);
        bool found = AutoCombatHuntTarget(p.location, at, who);
        if (horde) {
            // User 2026-12-22 (horde: "the bots should try to spread out and not step on each other"): each player
            // takes its own spot 500 uu from the enemy (or, between waves, from the host) at its own angle (player id x
            // 90 degrees, then +-45/180 if that spot is behind a wall), not one blob on the same enemy.
            FVector center = at;
            PlayerState host;
            if (!found) {
                if (IsHost() || !HostState(host) || host.map != g_map) {
                    if (g_target.key == "hunt") g_target = Target{}, ClearPath();
                    ResetStuck(p.location);
                    if (SeparationStep(p, dt)) return;
                    return;  // the host holds between waves; the others spread around it
                }
                center = host.location;
            }
            const float base = static_cast<float>(LocalPlayerId() % 4) * 1.5708f;
            FVector spot = center;
            bool okSpot = false;
            for (float da : {0.f, 0.785f, -0.785f, 3.1416f}) {
                const FVector c{center.X + cosf(base + da) * 500.f, center.Y + sinf(base + da) * 500.f, center.Z};
                bool clear = false;
                const FVector from{center.X, center.Y, center.Z + 40.f}, to{c.X, c.Y, c.Z + 40.f};
                if (FastTrace(p.pawn, to, from, clear) && clear) {
                    spot = c;
                    okSpot = true;
                    break;
                }
            }
            if (!okSpot) spot = center;
            if (found) who += " (spot " + std::to_string(static_cast<int>(base * 57.3f)) + " deg)";
            else who = "between waves: spot by the host";
            found = true;
            at = spot;
        }
        if (found) {
            static float logAt = -1e9f;
            const float d = Dist(at, p.location);
            if (g_target.key != "hunt" || g_now - logAt > 15.f) {
                logAt = g_now;
                Log("autopilot: PvP hunt: %s at %.0f uu", who.c_str(), d);
            }
            if (g_target.key != "hunt") {
                g_target = Target{};
                g_target.kind = TKind::Follow;
                g_target.key = "hunt";
                g_targetSince = g_now;
                ClearPath();
            }
            g_target.name = "PvP hunt: " + who;
            g_target.loc = at;
            // 11:20 test: holding at 700 uu left pairs standing 697 uu apart on two floors, never in sight. Hold only
            // close on the same floor (separation keeps 150 uu); replan when the opponent moved 300 uu off the goal.
            // 12:34 (user: "they all seem stuck"): pairs held 333 uu apart on two sides of a wall, each facing it for
            // minutes. Hold only with a clear line from eye height to the opponent; otherwise walk the path round.
            bool seen = false;
            if (horde && d < 200.f) seen = true;  // at its spot: hold (autocombat fights from there)
            else if (!horde && d < 350.f && fabsf(at.Z - p.location.Z) < 150.f) {
                bool clear = false;
                const FVector eye{p.location.X, p.location.Y, p.location.Z + 50.f}, tgt{at.X, at.Y, at.Z + 30.f};
                seen = FastTrace(p.pawn, tgt, eye, clear) && clear;
            }
            if (seen) {
                ResetStuck(p.location);
                return;
            }
            if (g_path.empty() || (g_now - g_planAt > 2.f && Dist(at, g_pathGoal) > 300.f) || g_now - g_planAt > 8.f)
                Plan(p, g_target, "PvP hunt");
            FollowPath(p, dt);
            return;
        }
    } else if (g_target.key == "hunt") {
        g_target = Target{};
        ClearPath();
    }

    // --- follow role --------------------------------------------------------------------------------
    if (g_role == Role::Follow) {
        PlayerState host;
        if (!HostState(host) || host.map != g_map) {
            if (g_target.kind == TKind::Follow) Log("autopilot: follow: host not in this map; waiting");
            g_target = Target{};
            ClearPath();
            ResetStuck(p.location);
            return;
        }
        const float d = Dist(p.location, host.location);
        if (host.location.Z < -20000.f) {  // host out of the world
            ResetStuck(p.location);
            return;
        }
        // 2026-12-24 (6-Resi 'ElevatorDoorFontaineUpper' lift, reproduced 09:00): the host stood in the car by its ride
        // button and waited for the guest to board; the guest stood 350-500 uu away (inside the leash), so the host rode
        // alone after 60 s, its use was cancelled by a re-plan, and both stood for 10+ min. The host in a lift car (within
        // 150 uu across and 100 uu up/down of a ride ElevatorButton, same floor as the follower): walk into the car.
        {
            static void* carBtn = nullptr;
            static float carAt = -1e9f;
            if (g_now - carAt > 1.f) {
                carAt = g_now;
                carBtn = nullptr;
                for (void* b : FindObjectsOfClass("ElevatorButton", "", kLiftButtonScan)) {
                    if (ActorLevel(b) != ActorLevel(p.pawn) || HasI(ClassName(b), "Call")) continue;
                    const FVector bl = ActorLoc(b);
                    if (Dist2D(bl, host.location) < 150.f && fabsf(bl.Z - host.location.Z) < 100.f && fabsf(bl.Z - p.location.Z) < 100.f)
                        carBtn = b;
                }
            }
            if (carBtn && p.physics == kPhysWalking) {
                const FVector bl = ActorLoc(carBtn);
                if (Dist2D(bl, p.location) > 120.f) {
                    FVector in = host.location;
                    in.X = (in.X + bl.X) * 0.5f;
                    in.Y = (in.Y + bl.Y) * 0.5f;
                    in.Z = p.location.Z;
                    Fail("followboard:" + ObjectName(carBtn), "follow: the host is in the lift car by %s: walking in (%.0f uu)",
                         ObjectName(carBtn).c_str(), Dist2D(bl, p.location));
                    if (Dist2D(in, p.location) < 800.f && Visible(p.pawn, EyeOf(p), Up(in, 40.f))) {
                        Steer(p, in, dt);
                        return;
                    }
                } else {
                    ResetStuck(p.location);  // in the car: stand still for the ride
                    return;
                }
            }
        }
        // 2026-12-23 (user: the guest must stay close; it missed every scene): leash. Over 600 uu from the host, or out
        // of its sight beyond 250 uu, for 3 s while both walk: CHEAT teleport to the host's trail a step behind it (or
        // just behind the host), collision-checked, at most every 5 s. [Coop] AutopilotFollowLeash=600 (0 = off).
        {
            const bool want = p.physics == kPhysWalking && host.physics == kPhysWalking && (g_catchup > 1.f ? d > 250.f : d > 350.f);
            if (want && g_catchup <= 1.f) {
                static int n = 0, quiet = 0;
                static float logAt = -1e9f;
                ++n;
                if (g_now - logAt > 30.f) {
                    logAt = g_now;
                    Log("autopilot: CHEAT follow catch-up #%d: %.0f uu behind the host: walking 1.2x until within 250 uu (+%d not logged)", n, d,
                        quiet);
                    quiet = 0;
                } else
                    ++quiet;
            }
            g_catchup = want ? 1.2f : 1.f;
        }
        if (g_set.followLeash > 0.f && p.physics == kPhysWalking && host.physics == kPhysWalking && !g_use.active) {
            static float farSince = -1.f, lastJump = -1e9f, farD = 0.f;
            const bool seen = Visible(p.pawn, EyeOf(p), Up(host.location, 40.f));
            // 2026-12-25 (3-Market pass 2: 22 leashes in 4 min, most "out of sight" at 470-650 uu on stairs and corners
            // while the guest was still walking the trail): out of sight counts from 400 uu (was 250).
            const bool tooFar = d > g_set.followLeash || (d > 400.f && !seen);
            // Closing in along the trail (100 uu nearer since the clock started): the trail works, restart the clock.
            // Only a gap that does not close for 3 s (a door that shut, a fall, a wedge) or one over 2000 uu teleports.
            if (tooFar && farSince >= 0.f && d < farD - 100.f && d < 2000.f && fabsf(host.location.Z - p.location.Z) < 400.f) {
                farSince = g_now;
                farD = d;
            }
            if (tooFar && farSince < 0.f) farD = d;
            // Crawling through a low section (crouched and moving, the host's trail is crouched here): no leash until
            // 2500 uu, so the follower crawls the tunnel itself (1-Medical: it was teleported out mid-vent each time).
            FVector fv{};
            const int ofv = FindPropertyOffset(p.pawn, "Velocity");
            if (ofv >= 0) Rd(reinterpret_cast<uintptr_t>(p.pawn) + ofv, fv);
            const bool crawling = GetBoolProp(p.pawn, "bIsCrouched") == 1 && sqrtf(fv.X * fv.X + fv.Y * fv.Y) > 40.f && d < 2500.f;
            // Walking the trail at speed within 1000 uu on about the same floor: the trail works, no teleport.
            const bool walkingTrail = sqrtf(fv.X * fv.X + fv.Y * fv.Y) > 120.f && d < 1000.f && fabsf(host.location.Z - p.location.Z) < 400.f;
            if (!tooFar || crawling || walkingTrail) farSince = -1.f;
            else if (farSince < 0.f) farSince = g_now;
            // farSince >= 0: a reset (crawling, walking the trail) sets -1, which must not read as "far for ages".
            if (tooFar && farSince >= 0.f && g_now - farSince > 3.f && g_now - lastJump > 5.f) {
                lastJump = g_now;
                farSince = -1.f;
                FVector to{};
                bool have = false;
                if (g_trailMap == g_map)
                    for (int k = static_cast<int>(g_trail.size()) - 1; k >= 0; --k) {
                        const float dh = Dist(g_trail[k], host.location);
                        if (dh > 450.f) break;
                        if (dh > 120.f && fabsf(g_trail[k].Z - host.location.Z) < 100.f) {
                            to = g_trail[k];
                            have = true;
                            break;
                        }
                    }
                if (!have) {
                    const float yaw = static_cast<float>(host.rotation.Yaw & 0xFFFF) * 6.2831853f / 65536.f;
                    to = FVector{host.location.X - cosf(yaw) * 120.f, host.location.Y - sinf(yaw) * 120.f, host.location.Z};
                }
                // 2026-12-25 (5-Hephaestus): a far Vita-Chamber revive (19,700 uu, a 40,000 uu route) was refused for a rope
                // barrier near the straight line, and the guest wedged in the chamber doorway. The host is already past
                // anything on its own way, so a gap over 3000 uu skips the blocker test.
                if (void* blk = d > 3000.f ? nullptr : StoryBlockerNearSegment(p.location, to, 250.f)) {
                    Log("autopilot: follow leash: not across story blocker %s ('%s'): it has to be cleared first", ObjectName(blk).c_str(),
                        FullNameProp(blk, "Label").c_str());
                    return;
                }
                bool ok = StepMove(p.pawn, p.location, to);
                if (!ok) ok = StepMove(p.pawn, p.location, host.location);
                Log("autopilot: CHEAT follow leash: %.0f uu from the host%s for 3 s (own speed %.0f, dz %.0f): teleported %s to %s (%s) -> %d", d,
                    seen ? "" : ", out of sight", sqrtf(fv.X * fv.X + fv.Y * fv.Y), host.location.Z - p.location.Z, V3(p.location).c_str(),
                    V3(to).c_str(), have ? "its trail" : "behind it", ok);
                if (ok) {
                    ClearPath();
                    g_backIdx = g_backPts.size();
                    if (g_routeIdx < g_route.size()) g_routeIdx = g_route.size();
                    ResetStuck(to);
                    return;
                }
            }
        }
        // The host stands at a lift's ride button (ElevatorButton): board with it (within 90 uu), so the
        // ride takes both players.
        // Shift 13 (5-Ryan, user: "I'm trying to bash the vent but it's not budging"): a client's hits on a scripted
        // prop (dyn_GrateWYK -> Script54 dyn_GrateWYKDamaged) never reached the host. Leader mode, host copy: the
        // leader stands still 12 s within 300 uu of a ReactiveActor whose damage notifies a script -> the host walks
        // there and hits it (logged). The host runs the script and every copy replays it.
        if (!g_leader.empty() && IsHost()) {
            static FVector lAt{};
            static float lSince = -1.f, scanAt = -1e9f;
            static ActorRef breakFor;
            if (lSince < 0.f || Dist(lAt, host.location) > 150.f) {
                lAt = host.location;
                lSince = g_now;
                breakFor = ActorRef{};
            }
            if (!breakFor.Valid() && g_now - lSince > 12.f && g_now - scanAt > 3.f) {
                scanAt = g_now;
                void* level = ActorLevel(p.pawn);
                for (void* a : FindObjectsOfClass("ReactiveActor", "", 20000)) {
                    if (ActorLevel(a) != level || IsA(a, "Pawn") || IsA(a, "Pickup") || GetBoolProp(a, "bHidden") != 0 || g_breakHits[a] >= 4) continue;
                    if (Dist(ActorLoc(a), host.location) > 300.f) continue;
                    bool notifies = false;
                    for (const char* arr : {"DestroyedReactions", "DiedReactions", "DamagedReactions"})
                        for (void* r : ObjArray(a, arr))
                            if (r && (HasI(ClassName(r), "NotifyScripting") || HasI(ObjectName(r), "NotifyScripting"))) notifies = true;
                    if (!notifies) continue;
                    breakFor = MakeRef(a);
                    Log("leader: %s stands by %s ('%s', %s) for 12 s: the host breaks it for him", g_leader.c_str(), ObjectName(a).c_str(),
                        FullNameProp(a, "Label").c_str(), ClassName(a).c_str());
                    break;
                }
            }
            if (breakFor.Valid() && (GetBoolProp(breakFor.a, "bHidden") == 1 || g_breakHits[breakFor.a] >= 1 &&
                                     GetBoolProp(breakFor.a, "bFrozen") == 0)) {
                Log("leader: %s is broken or gone: dropped", ObjectName(breakFor.a).c_str());
                breakFor = ActorRef{};
            }
            if (!breakFor.Valid() && g_target.key == "leaderbreak") {
                g_target = Target{};
                ClearPath();
            }
            if (breakFor.Valid()) {
                void* o = breakFor.a;
                const float dB = Dist(p.location, ActorLoc(o));
                // The leader is at it (his client's hits never reached the host with an old DLL): the hit is his, sent
                // through the host's copy wherever the host bot stands (SYNC REPAIR).
                const bool leaderAt = Dist(host.location, ActorLoc(o)) < 300.f;
                if (leaderAt && dB >= 250.f) Fail("leaderbreak-repair", "SYNC REPAIR: %s's hits on %s did not reach the host: applying them here",
                                                  g_leader.c_str(), ObjectName(o).c_str());
                if (dB < 250.f || leaderAt || (dB < 900.f && Visible(p.pawn, EyeOf(p), ActorLoc(o)))) {
                    static float hitAt = -1e9f;
                    if (g_now - hitAt > 2.f) {
                        hitAt = g_now;
                        const int n = ++g_breakHits[o];
                        Log("leader: story breakable %s ('%s') hit %d for the leader: %s", ObjectName(o).c_str(), FullNameProp(o, "Label").c_str(), n,
                            DamageActor(p, o, "TKFragGrenadeStimuliSet", 4.f).c_str());
                        if (n >= 4) breakFor = ActorRef{};
                    }
                    Face(p.pawn, p.location, ActorLoc(o), false);
                    ResetStuck(p.location);
                    return;
                }
                if (g_target.key != "leaderbreak" || g_path.empty() || g_now - g_planAt > 3.f) {
                    g_target = Target{};
                    g_target.kind = TKind::Follow;
                    g_target.loc = ActorLoc(o);
                    g_target.name = ObjectName(o) + " (breakable by the leader)";
                    g_target.key = "leaderbreak";
                    Plan(p, g_target, "breakable by the leader");
                }
                FollowPath(p, dt);
                return;
            }
        }
        float nearD = g_leader.empty() ? g_set.followNear : 400.f;  // leader mode: 250-500 uu
        // 2026-12-25 (pass 2, 3-Market/3-Arcadia: about 7 leash teleports a minute): with FollowNear 600 = leash 600 the
        // follower stood still until it was already at the leash line. It walks from 250 uu inside the leash.
        if (g_set.followLeash > 0.f && nearD > g_set.followLeash - 250.f) nearD = std::max(150.f, g_set.followLeash - 250.f);
        // 2026-12-23 (1-Welcome TunnelExit seal waited 7 min: the guest idled 500 uu back, outside TunnelExitTV): the
        // host standing still 4 s (it waits for us, a scene plays, a seal is deferred): come right up beside it.
        {
            static FVector hostAt{};
            static float hostStillSince = 0.f;
            if (Dist(hostAt, host.location) > 60.f) hostAt = host.location, hostStillSince = g_now;
            if (g_now - hostStillSince > 4.f && nearD > 150.f) nearD = 150.f;
        }
        if (!g_leader.empty()) {
            static float said = -1e9f;
            if (g_now - said > 30.f) {
                said = g_now;
                Log("leader: following %s at %.0f uu (path %s)", g_leader.c_str(), d, g_pathSrc.c_str());
            }
        }
        {
            static std::vector<ActorRef> lifts;
            static std::string liftMap;
            static float liftScan = -1e9f;
            if (liftMap != g_map || g_now - liftScan > 30.f) {
                liftMap = g_map;
                liftScan = g_now;
                lifts.clear();
                for (void* b : FindObjectsOfClass("ElevatorButton", "", kLiftButtonScan))
                    if (ClassName(b) == "ElevatorButton" && ActorLevel(b) == ActorLevel(p.pawn)) lifts.push_back(MakeRef(b));
            }
            for (auto& r : lifts)
                if (r.Valid() && Dist2D(ActorLoc(r.a), host.location) < 260.f && fabsf(ActorLoc(r.a).Z - host.location.Z) < 160.f) {
                    nearD = 90.f;
                    Fail("liftboard:" + ObjectName(r.a), "follow: host is in the lift at %s: boarding", ObjectName(r.a).c_str());
                    break;
                }
        }
        // Shift 12 (20:48:20, guest 56284): "too far, 3993 uu from host -> teleport next to host" moved the
        // guest 4,000 uu with no door, floor or cheat-budget check. No follow teleport any more: a follower far
        // behind walks its nav path to the host; when stuck it gets the normal unstuck tiers (400 uu cap,
        // cheat budget, door checks, all logged CHEAT).
        if (d > g_set.followFar) {
            static float lastFarLog = -1e9f;
            if (g_now - lastFarLog > 30.f) {
                lastFarLog = g_now;
                Log("autopilot: follow: %.0f uu from host: walking there (no teleport)", d);
            }
        }
        if (d < nearD) {
            if (g_target.kind == TKind::Follow) ClearPath();
            g_target = Target{};
            ResetStuck(p.location);
            if (g_now - g_useScanAt > 0.5f) {
                g_useScanAt = g_now;
                // Combat loot while waiting by the host: walk over (600 uu) and search it.
                if (void* l = PickCombatLoot(p, AutoCombatAmmoLow(p) ? 800.f : 600.f)) {
                    if (Dist2D(p.location, ActorLoc(l)) < g_set.useRadius) {
                        std::string how;
                        if (IsFloorPickup(l)) {
                            StartUse(l, "combat loot pickup");
                            how = "use key (floor pickup)";
                        } else if (!LootNow(p, l, how)) {
                            how += "; " + CorpseLootInfo(l);
                        }
                        g_containerSearched.insert(l);
                        AutoCombatLooted();
                        ++g_combatLootPicks[l];
                        Log("autopilot: follow: combat loot %s (%s): %s", ObjectName(l).c_str(), ClassName(l).c_str(), how.c_str());
                    } else {
                        g_followLoot = MakeRef(l);
                    }
                } else if (std::string why; void* m = AutoCombatEnabled() ? VendingPick(p, why) : nullptr) {
                    // A vending machine near the host (vending.cpp): walk over and buy.
                    if (Dist2D(p.location, ActorLoc(m)) < g_set.useRadius) {
                        VendingVisit(p, m, "follow");
                        g_followLoot = ActorRef{};
                    } else {
                        g_followLoot = MakeRef(m);
                    }
                } else {
                    g_followLoot = ActorRef{};
                }
                // Shift 16 (6-Slums 00:01:13): idle by the host in the lift car, Guest pressed the ride button itself; its
                // LiftButtonFreeze (freeze + collision change of the local player for 17 s) ran on every copy and the host
                // ended on the car roof. Lift buttons are the host's to press (it waits for everyone to board).
                if (!g_followLoot.Valid())
                    if (void* u = NearbyUsable(p, g_set.useRadius, false))
                        if (!HasI(ClassName(u), "ElevatorButton")) StartUse(u, "nearby");
            }
            if (g_followLoot.Valid()) {
                // Straight at it, no path: 18:54 the guest pushed into a wall corner at 290 uu/s for minutes.
                // No 30 uu of progress in 4 s -> skip that loot.
                static void* fl = nullptr;
                static float best = 1e9f, bestAt = 0.f;
                const float dl = Dist(p.location, ActorLoc(g_followLoot.a));
                if (fl != g_followLoot.a) {
                    fl = g_followLoot.a;
                    best = dl;
                    bestAt = g_now;
                } else if (dl < best - 30.f) {
                    best = dl;
                    bestAt = g_now;
                }
                if (g_now - bestAt > 4.f) {
                    Log("autopilot: follow: no progress to combat loot %s in 4 s (%.0f uu): skipped", ObjectName(fl).c_str(), dl);
                    g_containerSearched.insert(fl);
                    g_followLoot = ActorRef{};
                    fl = nullptr;
                } else {
                    Steer(p, ActorLoc(g_followLoot.a), dt);
                }
            }
            return;
        }
        // Shift 15 (22:42, Guest3 left below at the 6-Resi lift while the host rode up 3,000 uu): a follower more than
        // 800 uu below/above the host with no nav path rides the lift itself: the ride button on its floor whose twin
        // is nearer the host's height, else that lift's call button on its floor (then waits for the car).
        if (fabsf(host.location.Z - p.location.Z) > 800.f) {
            static float checkAt = -1e9f, callAt = -1e9f;
            static bool noPath = false;
            static ActorRef liftObj;
            static bool inCar = false;
            if (g_now - checkAt > 5.f) {
                checkAt = g_now;
                Target tt;
                tt.loc = host.location;
                std::vector<int> idx;
                noPath = !(AStar(p, tt, idx) && !idx.empty());
                // Shift 16 (6-Slums 23:40, ElevatorDoorBathyUpper): A* found a path through the lift shaft (an edge over
                // 800 uu up/down and under 600 uu across), so Guest and Guest2 pushed on the closed upper lift door.
                // That edge is walked only by riding the car: same as no path (as for the objective role, 0d46474).
                FVector prev = p.location;
                for (size_t i = 0; !noPath && i < idx.size() && i < 16; ++i) {
                    const FVector w = g_nodes[idx[i]].p;
                    if (fabsf(w.Z - prev.Z) > 800.f && Dist2D(w, prev) < 600.f) noPath = true;
                    prev = w;
                }
                liftObj = ActorRef{};
                inCar = false;
                if (noPath) {
                    void* best = nullptr;
                    float bestD = 1e30f;
                    // Shift 17 (6-Slums 00:14, LiftBathy): the lift's only ride button is inside the car (no twin on the
                    // other floor), so Guest called the car every 20 s and stood at the open landing. A ride button on my
                    // floor (100 uu up/down, 600 uu across) whose lift has a call button near the host's height: the car
                    // is here: walk in and press it from inside (same rule as the objective role's shaft edge).
                    for (void* b : FindObjectsOfClass("ElevatorButton", "", kLiftButtonScan)) {
                        if (ClassName(b) != "ElevatorButton" || ActorLevel(b) != ActorLevel(p.pawn)) continue;
                        if (fabsf(ActorLoc(b).Z - p.location.Z) > 100.f || Dist2D(ActorLoc(b), p.location) > 600.f) continue;
                        bool reaches = false;
                        for (void* c : FindObjectsOfClass("ElevatorCallButton", "", kLiftButtonScan))
                            if (ActorLevel(c) == ActorLevel(p.pawn) && fabsf(ActorLoc(c).Z - host.location.Z) < 400.f &&
                                Dist2D(ActorLoc(c), ActorLoc(b)) < 1000.f)
                                reaches = true;
                        if (reaches && Dist(ActorLoc(b), p.location) < bestD) {
                            bestD = Dist(ActorLoc(b), p.location);
                            best = b;
                            inCar = true;
                        }
                    }
                    for (const char* cls : {"ElevatorButton", "ElevatorCallButton"}) {
                        if (best) break;
                        std::vector<void*> btns;
                        for (void* b : FindObjectsOfClass(cls, "", kLiftButtonScan))
                            if (ClassName(b) == cls && ActorLevel(b) == ActorLevel(p.pawn)) btns.push_back(b);
                        for (void* b : btns) {
                            if (fabsf(ActorLoc(b).Z - p.location.Z) > 250.f) continue;
                            bool goes = false;
                            for (void* o : btns)
                                if (o != b && fabsf(ActorLoc(o).Z - host.location.Z) + 800.f < fabsf(ActorLoc(b).Z - host.location.Z)) goes = true;
                            if (goes && Dist(ActorLoc(b), p.location) < bestD) {
                                bestD = Dist(ActorLoc(b), p.location);
                                best = b;
                            }
                        }
                    }
                    if (best) liftObj = MakeRef(best);
                }
            }
            if (noPath && liftObj.Valid()) {
                void* b = liftObj.a;
                const bool call = ClassName(b) == "ElevatorCallButton";
                Fail("followlift:" + ObjectName(b), "follow: host %.0f uu %s with no nav path: %s %s", fabsf(host.location.Z - p.location.Z),
                     host.location.Z > p.location.Z ? "up" : "down", call ? "calling the lift with" : inCar ? "walking into the car to" : "riding the lift with",
                     ObjectName(b).c_str());
                if (inCar) {
                    const FVector bl = ActorLoc(b);
                    if (Dist2D(bl, p.location) < 150.f && fabsf(bl.Z - p.location.Z) < 100.f) {
                        if (!g_use.active && g_now - callAt > 20.f) {
                            callAt = g_now;  // one press per 20 s (the ride takes ~17 s)
                            g_used.erase(b);
                            StartUse(b, "follow: ride the lift (in the car)");
                        }
                        ResetStuck(p.location);
                    } else {
                        FVector in = bl;
                        in.Z = p.location.Z;
                        Steer(p, in, dt);
                    }
                    return;
                }
                if (Dist(ActorLoc(b), p.location) < g_set.useRadius) {
                    if ((!call || g_now - callAt > 20.f) && !g_use.active) {
                        if (call) callAt = g_now;
                        g_used.erase(b);
                        StartUse(b, call ? "follow: call the lift" : "follow: ride the lift");
                    }
                    ResetStuck(p.location);
                    return;
                }
                Target lt;
                lt.kind = TKind::Explore;
                lt.actor = liftObj;
                lt.loc = ActorLoc(b);
                lt.usable = true;
                lt.name = ObjectName(b) + " (follow: lift)";
                lt.key = "followlift:" + ObjectName(b);
                if (g_target.key != lt.key) {
                    g_target = lt;
                    ClearPath();
                    Plan(p, g_target, "follow: lift");
                }
                FollowPath(p, dt);
                return;
            }
        }
        // 2026-12-23 (1-Welcome lobby): the host's trail crossed a waist-high barrier where the host had been teleported
        // (or squeezed past), and the guest pushed at it for minutes. A quest route section (the way the nav graph does
        // not know) is walked by the follower too, while the host is over 1200 uu away: from its waypoint nearest the
        // follower (within 1500 uu; none that near: not on this route), then the host's trail again.
        // Route waypoints one at a time toward the host (set below when there is no nav path).
        if (g_backIdx < g_backPts.size()) {
            const FVector w = g_backPts[g_backIdx];
            const std::string key = "routeback:" + std::to_string(g_backIdx);
            if ((Dist2D(p.location, w) < 110.f && fabsf(p.location.Z - w.Z) < 130.f) || Blacklisted(key)) {
                Log("autopilot: follow: route-back waypoint %u/%u %s at %s", static_cast<unsigned>(g_backIdx + 1),
                    static_cast<unsigned>(g_backPts.size()), Blacklisted(key) ? "given up" : "reached", V3(p.location).c_str());
                ++g_backIdx;
                ResetStuck(p.location);
                return;
            }
            if (g_target.key != key) {
                g_target = Target{};
                g_target.kind = TKind::Route;
                g_target.loc = w;
                g_target.name = "route-back " + std::to_string(g_backIdx);
                g_target.key = key;
                g_targetSince = g_now;
                Plan(p, g_target, "follow: route back");
            } else if (g_path.empty() && g_now - g_planAt > 1.f) {
                Plan(p, g_target, "follow: route back");
            }
            FollowPath(p, dt);
            return;
        }
        static std::string routeFor;
        const std::string rkey = g_map + "|" + std::to_string(reinterpret_cast<uintptr_t>(g_route.data())) + "|" + std::to_string(g_route.size());
        // Caught up with the host after starting on the route: it is done for this follower (16:33: it went back for a
        // waypoint behind it). Not before starting on it (16:55: both stood together when the quest came).
        if (routeFor == rkey && g_routeIdx < g_route.size() && d <= 1200.f) g_routeIdx = g_route.size();
        if (g_routeIdx < g_route.size() && d > 1200.f) {
            static float lookAt = -1e9f;
            if (routeFor != rkey && g_now - lookAt > 1.f) {  // entering the route: start from the nearest waypoint
                lookAt = g_now;
                size_t bi = g_route.size();
                float bd = 1500.f;
                for (size_t i = g_routeIdx; i < g_route.size(); ++i)
                    if (Dist(g_route[i], p.location) < bd && Dist(g_route[i], host.location) < d)  // only ahead (nearer the host)
                        bd = Dist(g_route[i], p.location), bi = i;
                if (bi < g_route.size()) {  // none that near: not on this route yet (keep looking)
                    routeFor = rkey;
                    g_routeIdx = bi;
                    Log("autopilot: follow: the host is %.0f uu away: walking the quest route from waypoint #%u (%.0f uu)", d,
                        static_cast<unsigned>(bi), bd);
                }
            }
            // 17:04 (1-Welcome): the route went on up to the gallery (the host's Electro Bolt pickup) while the host was
            // already back down at the tunnel switch, and the guest stood on the gallery with no nav way down. A waypoint
            // farther from the host than the follower is: the route leads away now; done with it.
            if (routeFor == rkey && g_routeIdx < g_route.size() && Dist(g_route[g_routeIdx], host.location) > d + 300.f) {
                Log("autopilot: follow: route #%u leads away from the host (%.0f vs %.0f uu): back to the host's trail",
                    static_cast<unsigned>(g_routeIdx), Dist(g_route[g_routeIdx], host.location), d);
                g_routeIdx = g_route.size();
            }
            if (routeFor == rkey && g_routeIdx < g_route.size()) {
                const FVector w = g_route[g_routeIdx];
                const std::string key = "route:" + std::to_string(g_routeIdx);
                if (Dist2D(p.location, w) < 110.f && fabsf(p.location.Z - w.Z) < 130.f) {
                    Log("autopilot: follow: reached route #%u at %s", static_cast<unsigned>(g_routeIdx), V3(p.location).c_str());
                    ++g_routeIdx;
                    ResetStuck(p.location);
                    return;
                }
                if (g_target.key != key) {
                    g_target = Target{};
                    g_target.kind = TKind::Route;
                    g_target.loc = w;
                    g_target.name = "route #" + std::to_string(g_routeIdx);
                    g_target.key = key;
                    g_targetSince = g_now;
                    Plan(p, g_target, "follow: the quest route");
                } else if (g_path.empty() && g_now - g_planAt > 1.f) {
                    Plan(p, g_target, "follow: the quest route");
                }
                FollowPath(p, dt);
                return;
            }
        }
        if (g_target.kind != TKind::Follow) {
            g_target = Target{};
            g_target.kind = TKind::Follow;
            g_target.name = "host " + host.name;
            g_target.key = "follow";
            g_targetSince = g_now;
        }
        g_target.loc = host.location;
        // Shift 13: the host's trail first (rebuilt every 1.5 s from the nearest trail point ahead, never back to
        // waypoint 0 behind); off the trail, A* to the nearest trail point (rejoin), every 3 s; no trail: A* to
        // the host as before.
        {
            static float trailAt = -1e9f;
            static bool rejoinLogged = false;
            const bool onTrail = g_pathSrc == "trail";
            if (g_path.empty() || (onTrail && g_now - trailAt > 1.5f) || (!onTrail && g_now - g_planAt > 3.f)) {
                trailAt = g_now;
                if (FollowTrail(p, host)) {
                    // 2026-12-23: logged every frame (1,076 lines in 6 min) while a 5-point trail was re-made each frame.
                    static float trailLogAt = -1e9f;
                    if ((!onTrail || rejoinLogged) && g_now - trailLogAt > 5.f) {
                        trailLogAt = g_now;
                        Log("autopilot: follow: on the host's trail (%u points, %.0f uu to the host)", static_cast<unsigned>(g_path.size()),
                            g_pathLen);
                    }
                    rejoinLogged = false;
                } else if (d < 700.f && fabsf(host.location.Z - p.location.Z) < 120.f &&
                           Visible(p.pawn, EyeOf(p), Up(host.location, 40.f))) {
                    // 2026-12-23: after a scene snap / leash jump the nearest trail point was behind (it walked away
                    // from the scene). Host near and in sight: straight to it.
                    ClearPath();
                    g_path.push_back(host.location);
                    g_pathNodes.push_back(-1);
                    g_pathFlags.push_back(0);
                    g_pathSrc = "host-in-sight";
                    g_pathLen = d;
                    g_planAt = g_now;
                } else if (g_trailMap == g_map && !g_trail.empty()) {
                    float bd = 1e9f;
                    FVector best{};
                    for (auto& t : g_trail) {
                        const float dd = Dist2D(t, p.location) + 3.f * fabsf(t.Z - p.location.Z);
                        if (dd < bd) {
                            bd = dd;
                            best = t;
                        }
                    }
                    Target rj = g_target;
                    rj.loc = best;
                    Plan(p, rj, "rejoin the host's trail");
                    if (!rejoinLogged) Log("autopilot: follow: off the trail: A* to the nearest trail point %s", V3(best).c_str());
                    rejoinLogged = true;
                } else if (g_now - g_planAt > 1.f || g_path.empty()) {
                    Plan(p, g_target, "to the host");
                }
            }
        }
        // 17:13 (1-Welcome gallery): no nav path, but the follower stands on the quest route (the gallery the route
        // climbed to; the nav graph has no way down): walk the route's waypoints toward the one nearest the host, in
        // either direction (here backwards, down the east stairway).
        if (g_pathSrc == "direct" && g_pathLen > 300.f && !g_routeSecs.empty()) {
            const RouteSection* best = nullptr;
            size_t from = 0, to = 0;
            float bf = 600.f;
            for (const auto& sec : g_routeSecs)
                for (size_t i = 0; i < sec.pts.size(); ++i)
                    if (Dist(sec.pts[i], p.location) < bf) bf = Dist(sec.pts[i], p.location), best = &sec, from = i;
            if (best) {
                float bh = 1e30f;
                for (size_t i = 0; i < best->pts.size(); ++i)
                    if (Dist(best->pts[i], host.location) < bh) bh = Dist(best->pts[i], host.location), to = i;
                if (to != from) {
                    g_backPts.clear();
                    for (size_t i = from; i != to;) {
                        i = to > from ? i + 1 : i - 1;
                        g_backPts.push_back(best->pts[i]);
                    }
                    g_backIdx = 0;
                    Log("autopilot: follow: no nav path; walking the quest route from #%u to #%u (%u waypoints) toward the host",
                        static_cast<unsigned>(from), static_cast<unsigned>(to), static_cast<unsigned>(g_backPts.size()));
                    ResetStuck(p.location);
                    return;
                }
            }
        }
        // Shift 13: no straight line over 300 uu (into a wall): wait for a trail or a nav path, no teleport.
        if (g_pathSrc == "direct" && g_pathLen > 300.f) {
            static float said = -1e9f;
            if (g_now - said > 30.f) {
                said = g_now;
                Log("autopilot: follow: no nav path to %s (%.0f uu straight): waiting (no direct walk, no teleport)", g_target.name.c_str(), d);
            }
            ResetStuck(p.location);
            return;
        }
        FollowPath(p, dt);
        return;
    }

    // --- objective role ------------------------------------------------------------------------------
    LookAtViewTriggers(p);
    HackGatedScripts(p);
    EscortHackTick(p);
    ItemQuestGive(p);
    NoArrowQuestTimer(p);
    WorldSafety(p);
    LootPendingTick(p);
    if (IsHost() && HostWaitForFollower(p)) {
        ResetStuck(p.location);
        return;
    }
    // Waiting at a locked gate whose unlock trigger was reached: its script waits for a story event
    // (4-Recreation entrance: the crawler ambush, then Cohen's "come in" line). Hold near it until it
    // opens, the quest changes, or 4 minutes pass.
    if (g_waitGate.a) {
        void* g = g_waitGate.a;
        const std::string qid = ReadQuest(p).id;
        if (g_waitGateLog < -1e8f) g_waitGateQuest = qid;
        // Shift 9 (18:08): MimicRoomExitDoor was unlocked by MimicWin but stays closed until a player walks up;
        // the wait only ended on "open", so the host stood 4 minutes beside an unlocked door.
        const char* end = !g_waitGate.Valid() ? "gone" : !GateClosed(g) ? "open now" : !GateLocked(g) ? "unlocked now" : qid != g_waitGateQuest ? "quest changed"
                        : g_now - g_waitGateSince > 240.f ? "4 min passed" : Dist2D(p.location, ActorLoc(g)) > 2500.f ? "far away"
                        : g_manual ? "manual goto" : nullptr;
        if (end) {
            Log("autopilot: done waiting at gate %s after %.0f s (%s)", ObjectName(g).c_str(), g_now - g_waitGateSince, end);
            g_waitGate = ActorRef{};
            g_waitGateLog = -1e9f;
            g_target = Target{};
            ClearPath();
        } else {
            if (g_now - g_waitGateLog > 30.f) {
                g_waitGateLog = g_now;
                Log("autopilot: waiting at locked gate %s ('%s') for its script (%.0f s so far, quest '%s')", ObjectName(g).c_str(),
                    FullNameProp(g, "Label").c_str(), g_now - g_waitGateSince, qid.c_str());
            }
            ResetStuck(p.location);
            if (g_now - g_useScanAt > 0.5f) {
                g_useScanAt = g_now;
                if (void* u = NearbyUsable(p, g_set.useRadius, false)) StartUse(u, "nearby (gate wait)");
            }
            return;
        }
    }
    if (g_now - g_chooseAt >= 1.f || g_target.kind == TKind::None) {
        g_chooseAt = g_now;
        Target t = ChooseTarget(p);
        // 2026-12-24 (pass 2, weapon loss): 2-Fisheries' FisheriesWeaponTube takes the guns (QuestEvent_WeaponsSent:
        // the Weapon objects stay owned by the pawn, out of Holdables) and only FisheriesWeaponCollectTube gives them
        // back. A logged teleport skipped the collect tube and the host left with the wrench alone. Before a level
        // exit: owned weapons out of the list and an unused collect tube in this level -> use the tube first.
        if (t.kind == TKind::Exit) {
            void* tube = nullptr;
            for (void* a : FindObjectsOfClass("ReactiveActor", "", 4096))
                if (a && ActorLive(a) && ActorLevel(a) == ActorLevel(p.pawn) && HasI(ClassName(a), "WeaponCollectTube") &&
                    GetBoolProp(a, "bShowHudElements") != 0 && !g_used.count(a) && !Blacklisted("tube:" + ObjectName(a)))
                    tube = a;
            if (tube) {
                std::set<void*> mine;
                for (void* h : ObjArray(p.pawn, "Holdables")) mine.insert(h);
                std::string strays;
                for (void* w : FindObjectsOfClass("Weapon", "", 4096))
                    if (w && !mine.count(w) && !HasI(ClassName(w), "Wrench") && !HasI(ClassName(w), "Camera") &&
                        (GetObjectProp(w, "Owner") == p.pawn || GetObjectProp(w, "Instigator") == p.pawn))
                        strays += (strays.empty() ? "" : " ") + ObjectName(w);
                if (!strays.empty()) {
                    if (g_target.key != "tube:" + ObjectName(tube))
                        Log("autopilot: target choice: %s before exit %s: weapons out of the inventory (%s), the tube gives them back",
                            ObjectName(tube).c_str(), t.name.c_str(), strays.c_str());
                    t = Target{};
                    t.kind = TKind::Explore;
                    t.actor = MakeRef(tube);
                    t.loc = ActorLoc(tube);
                    t.usable = true;
                    t.name = ObjectName(tube) + " (" + ClassName(tube) + ", gives the weapons back)";
                    t.key = "tube:" + ObjectName(tube);
                }
            }
        }
        // No level exit while a connected player is not in this level yet (13:28: the host reached
        // the bathysphere while the guest was still on the menu): wait at the exit for them.
        if (t.kind == TKind::Exit && IsHost()) {
            std::string away;
            for (const PlayerState& r : RemotePlayers())
                if (r.map != g_map) away += (away.empty() ? "" : ", ") + r.name + " on '" + r.map + "'";
            if (!away.empty()) {
                Fail("exitwait:" + t.key, "waiting before exit %s: %s not in %s yet", t.name.c_str(), away.c_str(), g_map.c_str());
                t = Target{};
                t.kind = TKind::None;
                t.key = "exitwait";
                t.name = "wait for players before the exit";
            }
        }
        // No flip-flop (3-Arcadia 12:39-12:42: [gps] PathNode194 <-> [explore] TriggerVolume38 every
        // 10-20 s, pacing back and forth): a chosen target is kept at least 15 s (unless the quest
        // changed or it was dropped), and going back to a target left less than 60 s ago needs the
        // current one to have been held 60 s.
        // Combat loot is a detour of a few seconds: after 30 s on one it is given up (5-Hephaestus 17:01-17:03:
        // DeadBodyContainer10, 800 uu "on the way" but a floor lower, pulled the host 1400 uu off for 80 s).
        if (g_target.key.rfind("loot:", 0) == 0 && t.key == g_target.key && g_now - g_targetSince > 30.f &&
            !QuestWantsLoot(ReadQuest(p))) {
            Blacklist(g_target.key, 900.f, "a loot detour over 30 s");
            g_target = Target{};
            ClearPath();
            return;
        }
        static std::map<std::string, float> leftAt;
        static std::string commitQuest;
        const std::string qNow = ReadQuest(p).id;
        if (t.key != g_target.key && g_target.kind != TKind::None && g_target.kind != TKind::Manual && t.kind != TKind::Manual &&
            qNow == commitQuest && !Blacklisted(g_target.key) && !g_escortActive && t.key.rfind("incinerate:", 0) != 0) {
            const float held = g_now - g_targetSince;
            const bool back = leftAt.count(t.key) && g_now - leftAt[t.key] < 60.f;
            if (held < 15.f || (back && held < 60.f)) {
                Fail("flipflop:" + g_target.key + ">" + t.key, "keeping %s (held %.0f s) instead of %s%s", g_target.name.c_str(), held,
                     t.name.c_str(), back ? " (oscillation: it was left less than 60 s ago)" : "");
                t = g_target;
            }
        }
        commitQuest = qNow;
        if (t.key != g_target.key && !g_target.key.empty()) leftAt[g_target.key] = g_now;
        const bool changed = t.key != g_target.key;
        if (changed) {
            if (t.kind == TKind::None && !t.name.empty()) {
                Log("autopilot: %s (hidden story item nearby)", t.name.c_str());
            } else if (t.kind == TKind::None) {
                Log("autopilot: no objective (no GPS/quest arrow; %s) on %s", g_set.explore ? "nothing left to explore" : "explore off",
                    g_map.c_str());
            } else {
                LogObjective(p, t);
            }
            g_target = t;
            g_targetSince = g_now;
            g_bestDist = 1e9f;
            g_bestAt = g_now;
            ClearPath();
            ResetStuck(p.location);
        } else if (t.kind != TKind::None) {
            g_target.loc = t.loc;  // a moving target (actor) keeps its identity
        }
        // Give up on a target after 4 minutes without reaching it.
        if (g_target.kind != TKind::None && g_target.kind != TKind::Manual && g_now - g_targetSince > 240.f) {
            Blacklist(g_target.key, 300.f, "not reached in 4 min");
            if (g_target.key == g_explKey) g_explKey.clear();
            g_target = Target{};
            ClearPath();
            return;
        }
    }
    if (g_target.kind == TKind::None) {
        if (g_now - g_useScanAt > 0.5f && g_target.key.rfind("escort:", 0) != 0) {
            g_useScanAt = g_now;
            if (void* u = NearbyUsable(p, g_set.useRadius, false)) StartUse(u, "nearby");
        }
        return;
    }
    if (Arrived(p, g_target)) {
        OnArrive(p, g_target);
        return;
    }
    // No real progress for 25 s (walking into a wall, a path that does not exist, oscillating between
    // waypoints): ghost straight to the target.
    {
        const float dT = Dist(p.location, g_target.loc);
        if (dT < g_bestDist - 100.f) {
            g_bestDist = dT;
            g_bestAt = g_now;
        } else if (g_now - g_bestAt > 25.f) {
            g_bestAt = g_now;
            g_bestDist = 1e9f;
            if (DropOptionalTarget("no progress for 25 s")) return;
            if (StartFly(p, Up(g_target.loc, 30.f), ("no progress to " + g_target.name + " for 25 s").c_str())) return;
        }
    }
    if (g_path.empty() || Dist(g_pathGoal, g_target.loc) > 250.f || (g_now - g_planAt > 30.f && g_stuckTime == 0.f)) {
        Plan(p, g_target, g_path.empty() ? "new" : "refresh");
        // Shift 13 (user: the host ran to the door, then walked back to a Little Sister on a 4,848 uu route that was 812 uu
        // straight): optional targets (sisters, loot, vending) are short detours only. Over 1500 uu of route: set aside.
        const bool optional = g_target.key.rfind("sister:", 0) == 0 || g_target.key.rfind("loot:", 0) == 0;
        if (Blacklisted(g_target.key)) {  // set aside by Plan (no nav path)
            g_target = Target{};
            ClearPath();
            return;
        }
        if (optional && g_pathLen > 1500.f) {
            Blacklist(g_target.key, g_target.key.rfind("sister:", 0) == 0 ? 600.f : 900.f, "detour over 1500 uu of route");
            g_target = Target{};
            ClearPath();
            return;
        }
    }
    if (g_now - g_useScanAt > 0.5f && g_stuckTime == 0.f) {
        g_useScanAt = g_now;
        if (void* u = NearbyUsable(p, g_set.useRadius, false)) {
            StartUse(u, "on the way");
            return;
        }
    }
    FollowPath(p, dt);
}

void TickGuarded(float dt) {
    __try {
        Tick(dt);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        static int n = 0;
        if (n++ < 20) Log("autopilot: exception %08lx in update (continuing)", GetExceptionCode());
    }
}

void Status(const LocalPlayer& p) {
    QuestInfo q = p.pawn ? ReadQuest(p) : QuestInfo{};
    Target gps;
    const bool hasGps = p.pawn && ReadGps(p, gps);
    Log("autopilot: status %s role=%s map=%s pos=%s target=[%s] %s at %s dist=%.0f path=%s %u/%u nodes=%u cands=%u "
        "usables=%u used=%u stuckEvents=%d uses=%d levels=%d move=%s",
        g_on ? "ON" : "off", g_role == Role::Follow ? "follow" : "objective", g_map.c_str(), V3(p.location).c_str(),
        KindName(g_target.kind), g_target.name.c_str(), V3(g_target.loc).c_str(), Dist(p.location, g_target.loc),
        g_pathSrc.c_str(), static_cast<unsigned>(g_wp), static_cast<unsigned>(g_path.size()),
        static_cast<unsigned>(g_nodes.size()), static_cast<unsigned>(g_cands.size()), static_cast<unsigned>(g_usables.size()),
        static_cast<unsigned>(g_used.size()), g_stuckEvents, g_uses, g_levels, g_set.move ? "step" : "walk");
    Log("autopilot:   quest '%s' \"%s\" / \"%s\" arrow '%s' level '%s'", q.id.c_str(), q.title.c_str(),
        q.objective.c_str(), q.arrow.c_str(), q.arrowLevel.c_str());
    Log("autopilot:   gps %s %s at %s (GPSPathList %u)", hasGps ? "set" : "not set", gps.name.c_str(), V3(gps.loc).c_str(),
        p.pawn ? static_cast<unsigned>(ObjArray(p.pawn, "GPSPathList").size()) : 0u);
}

void SetOn(bool on) {
    if (on) SteamStatsNoteTesting("autopilot on");
    LocalPlayer p = ReadLocalPlayer();
    if (!on && g_ghosting) EndGhost(p.pawn);
    if (!on && g_crouchLeft > 0.f && p.pawn) SetCrouch(p.pawn, p.controller, false);
    g_on = on;
    g_crouchLeft = 0.f;
    g_use = UseState{};
    g_target = Target{};
    ClearPath();
    if (on) {
        PickRole();
        g_surviveAt = g_visionAt = -1e9f;
        ResetStuck(p.location);
    }
    Log("autopilot: %s (role %s)", on ? "ON" : "off", g_role == Role::Follow ? "follow" : "objective");
}
}  // namespace

std::string AutopilotDamageActor(void* o, const char* setName, float atten) {
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn) return "no pawn";
    return DamageActor(p, o, setName, atten);
}
void StartAutopilot() {
    LoadSettings();
    g_on = g_set.enabled;
    if (g_on) Log("autopilot: enabled from coop.ini (role decided when the first level is up)");
}

void UpdateAutopilot(float dt) {
    g_now += dt;
    if (g_camWatch.a || !g_keypadLoot.empty()) {
        LocalPlayer lp = ReadLocalPlayer();
        if (lp.pawn && g_camWatch.a) CamWatchTick(lp);
        if (lp.pawn && lp.controller && !g_keypadLoot.empty()) KeypadLootTick(lp);
    }
    if (!g_on && g_rh.obj) {  // "!autopilot hack <actor>" with the autopilot off
        LocalPlayer lp = ReadLocalPlayer();
        if (lp.pawn) EscortHackTick(lp);
    }
    if (!g_on) return;
    static bool roleSet = false;
    if (!roleSet) {
        roleSet = true;
        PickRole();
        Log("autopilot: role %s", g_role == Role::Follow ? "follow" : "objective");
    }
    // Shift 21: during the ending (ActionEndGame, credits) the 240 s no-control fallback put the
    // pawns back to walking and they kept fighting for the drain marker (6 CHEAT 400 uu teleports on
    // the host, ghosts on the followers, behind the credits). Nothing to play: stand down.
    if (StoryEndGameActive()) {
        static bool logged = false;
        if (!logged) Log("autopilot: end-game active: autopilot idle until the next map");
        logged = true;
        return;
    }
    TickGuarded(dt);
}

// "unstuck" (any copy, autopilot on or off; shift 11, user stuck in a wall by a Vita-Chamber): a logged CHEAT
// move of the local player to the nearest nav node within 400 uu with no pawn within 70 uu and no door-like
// actor within 300 uu of the line, collision-checked.
bool HumanUnstuck() {
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn) {
        Log("unstuck: no local pawn");
        return false;
    }
    static std::string builtFor;
    const std::string map = CurrentMapName();
    if (g_nodes.empty() || builtFor != map) {
        if (map != g_map) ResetForMap(map);
        BuildGraph(p);
        builtFor = map;
    }
    std::vector<void*> pawns;
    for (auto& [d, a] : FindNearestActors("Pawn", p.location, 64))
        if (a != p.pawn && d < 600.f && GetBoolProp(a, "bDeleteMe") != 1) pawns.push_back(a);
    for (int i : NearestNodes(p.location, 24, 400.f, 200.f)) {
        const FVector at = g_nodes[i].p;
        if (Dist(at, p.location) < 60.f) continue;
        bool clear = true;
        for (void* a : pawns)
            if (Dist(ActorLoc(a), at) < 70.f) clear = false;
        if (!clear || DoorishNearSegment(p.location, at, 300.f)) continue;
        const FVector from = p.location;
        if (!ApMove(p.pawn, Up(at, 40.f), false)) continue;
        const FVector now = ActorLoc(p.pawn);
        Log("unstuck: CHEAT moved the local player %.0f uu from %s to %s (nav node %s)", Dist(from, now), V3(from).c_str(), V3(now).c_str(),
            g_nodes[i].ref.Valid() ? ObjectName(g_nodes[i].ref.a).c_str() : "?");
        if (g_on) CheatSpent(Dist(from, now));
        return true;
    }
    Log("unstuck: no free nav node within 400 uu of %s (none clear of pawns/doors, or every placement blocked)", V3(p.location).c_str());
    return false;
}

const std::string& AutopilotLeaderName() { return g_leader; }

// Shift 19: an escort quest is on (the host keeps by the escorted pawn); autocombat makes no console kills then.
bool AutopilotEscortActive() { return g_escortActive; }

bool AutopilotCommand(const char* line) {
    if (AutoCombatCommand(line)) return true;
    if (VendingCommand(line)) return true;
    if (strcmp(line, "unstuck") == 0 || strcmp(line, "!unstuck") == 0) {
        HumanUnstuck();
        return true;
    }
    if (strncmp(line, "autopilot", 9) != 0) return false;
    const char* a = line + 9;
    while (*a == ' ') ++a;
    LocalPlayer p = ReadLocalPlayer();
    if (!*a || strcmp(a, "status") == 0) {
        Status(p);
    } else if (strcmp(a, "on") == 0) {
        g_set.role = 0;  // auto: the host follows objectives, a client follows the host
        SetOn(true);
    } else if (strcmp(a, "off") == 0) {
        SetOn(false);
    } else if (strncmp(a, "god ", 4) == 0) {  // "!autopilot god off": stop re-enabling god mode (death / Vita-Chamber tests)
        g_set.god = strcmp(a + 4, "on") == 0;
        Log("autopilot: keep god mode %s", g_set.god ? "on" : "off (the player can die)");
    } else if (strncmp(a, "testgod ", 8) == 0) {
        g_testGod = strcmp(a + 8, "on") == 0;
        g_surviveAt = -100.f;  // apply on the next frame
        Log("autopilot: CHEAT testgod %s (test copies: god mode %s in PvP/Horde)", g_testGod ? "on" : "off",
            g_testGod ? "kept on" : "back to the PvP rule (off)");
    } else if (strcmp(a, "toleader") == 0) {
        // Shift 13, user request only (21:33 "Can you tp me to the bot?", a one-way vent, the leader waiting on the far
        // side): one move next to the leader, outside the cheat budget. Never used by the autopilot itself.
        PlayerState l;
        if (g_leader.empty() || !p.pawn || !HostState(l) || l.map != g_map) {
            Log("autopilot: toleader: no leader here (leader '%s')", g_leader.c_str());
        } else {
            FVector to = l.location;
            bool node = false;
            for (int i : NearestNodes(l.location, 6, 150.f, 100.f))
                if (Dist(g_nodes[i].p, l.location) > 60.f) {
                    to = g_nodes[i].p;
                    node = true;
                    break;
                }
            if (!node) {
                const float off = IsHost() ? 90.f : -90.f;
                to.X += off;
            }
            const FVector from = p.location;
            const bool ok = ApMove(p.pawn, Up(to, 40.f), false) || ApMove(p.pawn, Up(l.location, 60.f), false);
            ClearPath();
            g_target = Target{};
            ResetStuck(ActorLoc(p.pawn));
            Log("autopilot: CHEAT (user request 21:33: one-way vent, leader waiting): toleader %s -> %s (%s, %.0f uu) -> %d, now %.0f uu from %s",
                V3(from).c_str(), V3(to).c_str(), node ? "nav node" : "beside the leader", Dist(from, to), ok, Dist(ActorLoc(p.pawn), l.location),
                g_leader.c_str());
        }
    } else if (strncmp(a, "leader", 6) == 0) {
        const char* n = a + 6;
        while (*n == ' ') ++n;
        g_leader = (!*n || EqI(n, "off")) ? std::string() : std::string(n);
        if (!g_on) SetOn(true);
        PickRole();
        g_target = Target{};
        ClearPath();
        TrailClear();
        g_trailMap.clear();
        Log("autopilot: leader %s (role %s)", g_leader.empty() ? "off" : g_leader.c_str(), g_role == Role::Follow ? "follow" : "objective");
    } else if (strcmp(a, "guest") == 0 || strcmp(a, "follow") == 0) {
        g_set.role = 2;
        if (!g_on) SetOn(true);
        g_role = Role::Follow;
        g_target = Target{};
        ClearPath();
        Log("autopilot: role follow (stay within %.0f uu of the host, walk to the host beyond %.0f, no teleport)", g_set.followNear, g_set.followFar);
    } else if (strcmp(a, "objective") == 0) {
        g_set.role = 1;
        if (!g_on) SetOn(true);
        g_role = Role::Objective;
        g_target = Target{};
        ClearPath();
        Log("autopilot: role objective");
    } else if (strncmp(a, "sisters ", 8) == 0) {  // test aid: "!autopilot sisters rescue|harvest|alternate" (this copy)
        g_set.sisters = EqI(a + 8, "harvest") ? 1 : EqI(a + 8, "alternate") ? 2 : 0;
        Log("autopilot: Little Sister choice on this copy: %s", g_set.sisters == 1 ? "harvest" : g_set.sisters == 2 ? "alternate" : "rescue");
    } else if (strncmp(a, "noteleport ", 11) == 0) {
        g_noTeleport = strcmp(a + 11, "on") == 0;
        if (g_noTeleport) g_set.followLeash = 0.f;
        Log("autopilot: noteleport %d (leash %.0f)", g_noTeleport, g_set.followLeash);
    } else if (strncmp(a, "whoruns ", 8) == 0) {
        // 2026-12-25 (4-Recreation SpawnCobb): every ActionExecuteScript / ActionExitScript (nested ones too, e.g. in an
        // ActionIf) whose targetScript is this script label, with the script that holds it (Action.parentScript).
        int n = 0;
        for (const char* cls : {"ActionExecuteScript", "ActionExitScript"})
            for (void* act : FindObjectsOfClass(cls, "", 100000)) {
                const std::string tgt = FullNameProp(act, "targetScript");
                if (_stricmp(tgt.c_str(), a + 8) != 0) continue;
                void* ps = GetObjectProp(act, "parentScript");
                if (p.pawn && ps && ActorLevel(ps) != ActorLevel(p.pawn)) continue;
                ++n;
                Log("autopilot: whoruns %s: %s (%s) in %s '%s' msg %s", a + 8, ObjectName(act).c_str(), ClassName(act).c_str(),
                    ps ? ObjectName(ps).c_str() : "?", ps ? FullNameProp(ps, "Label").c_str() : "?",
                    ps ? ObjectName(GetObjectProp(ps, "scriptMessageClass")).c_str() : "?");
            }
        Log("autopilot: whoruns %s: %d action(s)", a + 8, n);
    } else if (strncmp(a, "escortcheat", 11) == 0) {
        g_escortCheat = strstr(a, "on") != nullptr;
        if (g_escortCheat) Log("autopilot: CHEAT escort cheat (bCannotDie + top-up for the escorted sister) ON");
        else Log("autopilot: escort cheat (bCannotDie + top-up for the escorted sister) off");
    } else if (strncmp(a, "tp ", 3) == 0) {
        // tp x y z: test CHEAT, logged: move the pawn there (collision checked by MoveActorTo); for a hard stop the
        // route cannot pass (2-Fisheries research camera), within the ~2 min unstick rule
        FVector to{};
        if (p.pawn && sscanf_s(a + 3, "%f %f %f", &to.X, &to.Y, &to.Z) == 3) {
            const FVector from = p.location;
            const bool ok = MoveActorTo(p.pawn, to, true);
            ClearPath();
            Log("autopilot: CHEAT tp (test command): %s -> %s -> %d", V3(from).c_str(), V3(to).c_str(), ok);
        }
    } else if (strncmp(a, "goto", 4) == 0) {
        FVector v{};
        if (strstr(a, "off")) {
            g_manual = false;
            Log("autopilot: goto cleared");
        } else if (sscanf_s(a + 4, "%f %f %f", &v.X, &v.Y, &v.Z) == 3) {
            g_manual = true;
            g_manualLoc = v;
            g_target = Target{};
            ClearPath();
            if (!g_on) SetOn(true);
            g_role = Role::Objective;
            Log("autopilot: goto %s", V3(v).c_str());
        } else {
            Log("autopilot: usage: !autopilot goto x y z | goto off");
        }
    } else if (strncmp(a, "equipplasmid ", 13) == 0) {
        // test aid (2026-12-24, Telekinesis parity): equip a plasmid the player owns (AvailablePlasmids), unlocking a
        // slot of its track when full. Logged CHEAT.
        LocalPlayer p = ReadLocalPlayer();
        Log("autopilot: CHEAT equipplasmid '%s'", a + 13);
        if (p.pawn) EquipStoredPlasmids(p, a + 13);
    } else if (strcmp(a, "use") == 0 || strncmp(a, "use ", 4) == 0) {
        // Shift 20: "use <actor name>" uses that actor (within 400 uu); plain "use" the nearest usable.
        void* u = nullptr;
        if (p.pawn && a[3] == ' ') {
            // Coordinator: only within a player's use reach and with a line of sight to it, never remote.
            u = FindActorByName(p, a + 4);
            if (!u) Log("autopilot: use %s: not found", a + 4);
            else if (GetBoolProp(u, "bHidden") == 1 && !IsA(u, "Pawn")) {
                // 2026-12-25: a key another player had taken (hidden, collision off here) was still taken by this command.
                Log("autopilot: use %s: hidden here (taken or not active): not used", a + 4);
                u = nullptr;
            } else if (Dist(ActorLoc(u), EyeOf(p)) > g_set.useRadius + 60.f) {
                Log("autopilot: use %s: %.0f uu from the eye, beyond use reach (%.0f): not used", a + 4, Dist(ActorLoc(u), EyeOf(p)), g_set.useRadius + 60.f);
                u = nullptr;
            } else if (!Visible(p.pawn, EyeOf(p), ActorLoc(u)) && !TraceClear(p.pawn, EyeOf(p), ActorLoc(u), u)) {
                Log("autopilot: use %s: no line of sight from the eye: not used", a + 4);
                u = nullptr;
            }
        } else if (p.pawn) {
            u = NearbyUsable(p, 400.f, true);
        }
        Log("autopilot: use -> %s", u ? ObjectPath(u).c_str() : "nothing usable within 400 uu");
        if (u) {
            g_use = UseState{};
            StartUse(u, "command");
            if (!g_on) {  // run the use now (aim + use) even when the autopilot is off
                void* obj = u;
                const bool ok = CallFunction(p.controller, L"DispatchOnUsedEvents", &obj, sizeof(obj));
                g_used.insert(u);
                g_use = UseState{};
                Log("autopilot: used %s directly -> %d", ObjectPath(u).c_str(), ok);
            }
        }
    } else if (strncmp(a, "doorcode ", 9) == 0) {
        void* k = p.pawn ? FindActorByName(p, a + 9) : nullptr;
        if (k) g_used.erase(k);
        if (g_doorCodeByLabel.empty()) ScanDoorKeypads();  // the autopilot may never have run on this level
        Log("autopilot: doorcode %s -> %s", a + 9, k ? (EnterDoorCode(k) ? "sent" : "failed") : "not found");
    } else if (strcmp(a, "scan") == 0) {
        if (p.pawn) {
            Scan(p);
            for (auto& c : g_cands)
                Log("autopilot:   cand %s %s at %s (%.0f uu)", c.kind == 0 ? "trigger" : c.kind == 1 ? "usable" : "exit",
                    c.name.c_str(), V3(c.p).c_str(), Dist(p.location, c.p));
        }
    } else if (strcmp(a, "record") == 0) {
        FILE* f = nullptr;
        if (p.pawn && _wfopen_s(&f, RoutePath(g_map).c_str(), L"a") == 0 && f) {
            fprintf(f, "%.0f %.0f %.0f\n", p.location.X, p.location.Y, p.location.Z);
            fclose(f);
            Log("autopilot: recorded route waypoint %s for %s", V3(p.location).c_str(), g_map.c_str());
        }
    } else if (strcmp(a, "route") == 0) {
        LoadRoute();
    } else if (strncmp(a, "explore ", 8) == 0) {
        g_set.explore = strcmp(a + 8, "on") == 0;
        Log("autopilot: explore %s", g_set.explore ? "on" : "off");
    } else if (strncmp(a, "notarget ", 9) == 0) {
        g_set.noTarget = strcmp(a + 9, "on") == 0;
        if (!g_set.noTarget) ExecConsole(L"EnableVision");
        Log("autopilot: no-target %s", g_set.noTarget ? "on" : "off (EnableVision)");
    } else if (strncmp(a, "camtest ", 8) == 0) {
        if (p.pawn) CamTest(p, a + 8);
    } else if (strncmp(a, "camwatch ", 9) == 0) {
        char nm[128] = {};
        float secs = 40.f;
        sscanf_s(a + 9, "%127s %f", nm, static_cast<unsigned>(sizeof(nm)), &secs);
        void* c = p.pawn ? FindActorByName(p, nm) : nullptr;
        g_camWatch = MakeRef(c);
        g_camWatchUntil = g_now + secs;
        Log("autopilot: camwatch %s for %.0f s -> %s", nm, secs, c ? "watching" : "not found");
    } else if (strncmp(a, "move ", 5) == 0) {
        g_set.move = strcmp(a + 5, "step") == 0 ? 1 : 0;
        Log("autopilot: move %s", g_set.move ? "step" : "walk");
    } else if (strncmp(a, "dump", 4) == 0) {
        // dump pawn|ctrl|qm|quest|quests|<actor name> [filter]
        char what[96] = {}, filt[96] = {};
        sscanf_s(a + 4, "%95s %95s", what, static_cast<unsigned>(sizeof(what)), filt, static_cast<unsigned>(sizeof(filt)));
        void* qm = p.pawn ? GetObjectProp(p.pawn, "QuestManager") : nullptr;
        std::vector<void*> objs;
        if (!_stricmp(what, "pawn")) objs.push_back(p.pawn);
        else if (!_stricmp(what, "ctrl")) objs.push_back(p.controller);
        else if (!_stricmp(what, "qm")) objs.push_back(qm);
        else if (!_stricmp(what, "quest")) objs.push_back(qm ? GetObjectProp(qm, "ActiveQuest") : nullptr);
        else if (!_stricmp(what, "quests")) {
            for (void* q : ObjArray(qm, "TopLevelQuests")) {
                objs.push_back(q);
                for (void* c : ObjArray(q, "Children")) objs.push_back(c);
            }
            if (!*filt) strcpy_s(filt, "ArrowActor");
        } else if (*what && p.pawn) {
            void* o = FindActorByName(p, what);
            if (!o)  // any object (a Script's actions, a quest): exact name
                for (void* c : FindObjectsOfClass("Object", what, 400))
                    if (_stricmp(ObjectName(c).c_str(), what) == 0) { o = c; break; }
            objs.push_back(o);
        }
        Log("autopilot: dump %s (filter '%s'): %u objects", what, filt, static_cast<unsigned>(objs.size()));
        for (void* o : objs) {
            if (!o) {
                Log("autopilot:   (null)");
                continue;
            }
            Log("autopilot:   == %s (%s)", ObjectPath(o).c_str(), ClassName(o).c_str());
            if (!_stricmp(what, "quests"))
                Log("autopilot:      Active=%d Completed=%d Hidden=%d", GetBoolProp(o, "Active"), GetBoolProp(o, "Completed"),
                    GetBoolProp(o, "Hidden"));
            for (auto& l : DescribeProperties(o, filt)) Log("autopilot:      %s", l.c_str());
        }
    } else if (strncmp(a, "scriptref ", 10) == 0) {
        // Every level script whose action properties mention this text (a label): script, action, message.
        const std::string want = Lower(a + 10);
        int n = 0;
        for (void* sc : FindObjectsOfClass("Script", "", 2000)) {
            if (p.pawn && ActorLevel(sc) != ActorLevel(p.pawn)) continue;
            int i = 0;
            for (void* act : ObjArray(sc, "Actions")) {
                std::vector<void*> stack{act};
                for (void* sub : ObjArray(act, "trueActions")) stack.push_back(sub);
                for (void* sub : ObjArray(act, "elseActions")) stack.push_back(sub);
                for (void* x : stack) {
                    std::string props;
                    for (auto& l : DescribeProperties(x, ClassName(x).c_str())) props += " | " + l;
                    if (Lower(props).find(want) == std::string::npos) continue;
                    ++n;
                    Log("autopilot: scriptref %s '%s' enabled %d msg %s filter %s: #%d %s%s", ObjectName(sc).c_str(), FullNameProp(sc, "Label").c_str(),
                        GetBoolProp(sc, "bEnabled"), ObjectName(GetObjectProp(sc, "scriptMessageClass")).c_str(),
                        ObjectName(GetObjectProp(sc, "messageFilter")).c_str(), i, ClassName(x).c_str(), props.substr(0, 400).c_str());
                }
                ++i;
            }
        }
        Log("autopilot: scriptref '%s': %d action(s)", a + 10, n);
    } else if (strncmp(a, "metro ", 6) == 0) {
        MetroTravel(p, a + 6);
    } else if (strncmp(a, "atlassafe ", 10) == 0) {
        // Shift 39 test aid: Fontaine is never approached, drained, fought, wanted or hit by staged hits (7-BossFight)
        AutoCombatSetAtlasSafe(_stricmp(a + 10, "on") == 0);
        Log("autopilot: atlassafe %s (test aid: Fontaine is not approached, drained, fought or hit)", AutoCombatAtlasSafe() ? "on" : "off");
    } else if (strncmp(a, "stallkills ", 11) == 0) {
        g_stallKillsOff = _stricmp(a + 11, "off") == 0;
        Log("autopilot: stall kills (quest stuck: console-kill its blockers) %s (test aid)", g_stallKillsOff ? "off" : "on");
    } else if (strncmp(a, "classes ", 8) == 0) {
        // classes <substr>: test aid, the loaded classes whose name contains <substr> (what spawnenemy can use here).
        std::string all;
        const auto v = FindLoadedClasses(a + 8, 60);
        for (const auto& n : v) all += " " + n;
        Log("autopilot: classes '%s': %d:%s", a + 8, static_cast<int>(v.size()), all.c_str());
    } else if (strncmp(a, "spawnat ", 8) == 0) {
        // spawnat <Class> <x> <y> <z>: test CHEAT, logged (host): one enemy of a loaded class at the nav node nearest
        // that point (stress tests: enemies by a far-away guest).
        char cls[96] = {};
        FVector want{};
        // Shift 42: a test script passed a projectile class (SpawnedGrenadierMolotovWeaponProjectile); spawned as an
        // "enemy" it was streamed as a grenade with no thrower and the host faulted 2 s later. Pawn classes only.
        const auto notPawnClass = [](const char* n) {
            return strstr(n, "Projectile") || strstr(n, "Ammo") || strstr(n, "Message") || strstr(n, "DeadBody") || strstr(n, "Swarm");
        };
        if (notPawnClass(a + 8)) {
            Log("autopilot: spawnat refused: '%s' is not an enemy (pawn) class", a + 8);
        } else if (IsHost() && p.pawn && sscanf_s(a + 8, "%95s %f %f %f", cls, static_cast<unsigned>(sizeof(cls)), &want.X, &want.Y, &want.Z) == 4) {
            void* c = nullptr;
            for (void* o : FindObjectsOfClass("Pawn", "", 8192))
                if (o && ClassName(o) == cls) { c = ClassOf(o); break; }
            if (!c) c = FindLoadedClass(cls);
            if (g_nodes.empty() && !g_graphTried) BuildGraph(p);
            const std::vector<int> nn = NearestNodes(want, 1, 1500.f, 200.f);
            FVector at = nn.empty() ? want : g_nodes[nn[0]].p;
            at.Z += 60.f;
            void* e = c ? SpawnActorOfClass(c, at, FRotator{0, 0, 0}) : nullptr;
            Log("autopilot: CHEAT spawnat (test command): %s at %s, %.0f uu from me -> %s", cls, V3(at).c_str(), Dist(at, p.location),
                e ? ObjectName(e).c_str() : c ? "failed" : "class not loaded");
        }
    } else if (strncmp(a, "spawnenemy ", 11) == 0) {
        // spawnenemy <Class> [dist]: test CHEAT, logged (host): spawn one enemy of a class already loaded in this level
        // (e.g. SpawnedGrenadier) at the nav node nearest <dist> uu (default 900) ahead of the player, same floor.
        // For grenade-catch tests (2026-12-25: no grenadier engaged on the route).
        char cls[96] = {};
        float dist = 900.f;
        if (IsHost() && p.pawn && sscanf_s(a + 11, "%95s %f", cls, static_cast<unsigned>(sizeof(cls)), &dist) >= 1) {
            void* c = nullptr;
            for (void* o : FindObjectsOfClass("Pawn", "", 8192))
                if (o && ClassName(o) == cls) { c = ClassOf(o); break; }
            // No instance here: a class cooked into this level's package is loaded too (e.g. the alarm's security bot).
            if (!c) c = FindLoadedClass(cls);
            if (!c) {
                Log("autopilot: spawnenemy: no %s in memory to copy the class from", cls);
            } else {
                if (g_nodes.empty() && !g_graphTried) BuildGraph(p);
                const float yaw = p.rotation.Yaw * (3.14159265f / 32768.f);
                const FVector want{p.location.X + cosf(yaw) * dist, p.location.Y + sinf(yaw) * dist, p.location.Z};
                const std::vector<int> nn = NearestNodes(want, 1, 1500.f, 200.f);
                FVector at = nn.empty() ? want : g_nodes[nn[0]].p;
                at.Z += 60.f;
                const int32_t ry = static_cast<int32_t>(atan2f(p.location.Y - at.Y, p.location.X - at.X) * (32768.f / 3.14159265f)) & 0xFFFF;
                void* e = SpawnActorOfClass(c, at, FRotator{0, ry, 0});
                Log("autopilot: CHEAT spawnenemy (test command): %s at %s, %.0f uu from me -> %s", cls, V3(at).c_str(), Dist(at, p.location),
                    e ? ObjectName(e).c_str() : "failed");
            }
        }
    } else if (strncmp(a, "hack ", 5) == 0) {
        // "!autopilot hack <actor>": this player hacks it the game's way (hack focus, Hack exec, the screen's Auto-Hack,
        // then buyout), from within use reach. Test aid for gates any player must be able to complete.
        void* o = FindActorByName(p, a + 5);
        const float d = o ? Dist(p.location, ActorLoc(o)) : -1.f;
        if (o && d < 400.f && p.pawn) StartRealHack(p, o, d);
        Log("autopilot: hack %s (%.0f uu): %s", a + 5, d, !o ? "not found" : d >= 400.f ? "too far (over 400 uu)" : "started");
    } else if (strncmp(a, "hackfail ", 9) == 0) {
        // "!autopilot hackfail <actor>": start the game's hack of it as above but leave the pipe puzzle alone, so the
        // game fails it (OnHackFailed: the shock and the security alarm, as for a player who loses the minigame).
        char nm[128] = {}, how[16] = {};
        sscanf_s(a + 9, "%127s %15s", nm, static_cast<unsigned>(sizeof(nm)), how, static_cast<unsigned>(sizeof(how)));
        void* o = FindActorByName(p, nm);
        const float d = o ? Dist(p.location, ActorLoc(o)) : -1.f;
        const bool go = o && d < 400.f && p.pawn && !g_rh.obj;
        if (go) {
            StartRealHack(p, o, d);
            g_rh.letFail = true;
            g_rh.alarmEnd = _stricmp(how, "alarm") == 0;
        }
        Log("autopilot: hackfail %s%s (%.0f uu): %s", nm, _stricmp(how, "alarm") == 0 ? " (alarm ending)" : "", d, !o ? "not found" : d >= 400.f ? "too far (over 400 uu)" : go ? "started, puzzle left alone" : "busy");
    } else if (strncmp(a, "loot ", 5) == 0) {
        // "!autopilot loot <actor>": opens a container / body within use reach the game's way, takes every slot, closes
        void* o = FindActorByName(p, a + 5);
        std::string how = "not found";
        const float d = o ? Dist(p.location, ActorLoc(o)) : -1.f;
        if (o && d < 300.f) LootNow(p, o, how);
        else if (o) how = "too far (over 300 uu)";
        Log("autopilot: loot %s (%.0f uu): %s", a + 5, d, how.c_str());
    } else if (strncmp(a, "state ", 6) == 0) {
        // "!autopilot state <actor>": its script state (GetStateName), health and physics ("me" = own pawn)
        void* o = EqI(a + 6, "me") ? p.pawn : FindActorByName(p, a + 6);
        FNameValue n{};
        const bool ok = o && FunctionParmsSize(o, L"GetStateName") == 8 && CallFunction(o, L"GetStateName", &n, sizeof(n));
        Log("autopilot: state of %s (%s): %s, health %.1f, physics %d", a + 6, o ? ObjectName(o).c_str() : "not found",
            ok ? NameEntryText(n).c_str() : "?", o ? FloatProp(o, "Health", -1.f) : -1.f, o ? static_cast<int>(*(static_cast<const uint8_t*>(o) + 0x90)) : -1);  // Actor.Physics @0x90
    } else if (strncmp(a, "props ", 6) == 0) {
        // "!autopilot props <object> [text]": the properties of any object (an actor too) whose line holds text.
        std::string nm = a + 6, want;
        const size_t sp = nm.find(' ');
        if (sp != std::string::npos) want = Lower(nm.substr(sp + 1)), nm = nm.substr(0, sp);
        int shown = 0;
        for (void* o : FindObjectsOfClass("Object", nm.c_str(), 64))
            if (_stricmp(ObjectName(o).c_str(), nm.c_str()) == 0) {
                std::string props;
                for (auto& l : DescribeProperties(o, ""))
                    if (want.empty() || Lower(l).find(want) != std::string::npos) props += " | " + l;
                Log("autopilot: props %s (%s):%s", nm.c_str(), ClassName(o).c_str(), props.substr(0, 1500).c_str());
                if (++shown >= 2) break;
            }
        if (!shown) Log("autopilot: props %s: not found", nm.c_str());
    } else if (strncmp(a, "actions ", 8) == 0) {
        // Every action of a level script, with the properties its own class declares.
        void* sc = p.pawn ? FindActorByName(p, a + 8) : nullptr;
        if (!sc) {
            // 2026-12-25 (4-Recreation SpawnCobb): any other object by exact name (an ActionIf's BooleanStatement, a
            // nested action): every property of its class chain, so a condition can be read.
            for (void* o : FindObjectsOfClass("Object", a + 8, 64))
                if (_stricmp(ObjectName(o).c_str(), a + 8) == 0) {
                    std::string props;
                    for (auto& l : DescribeProperties(o, "")) {
                        if (l.find("Object.") == 0) continue;
                        props += " | " + l;
                    }
                    Log("autopilot: object %s (%s):%s", a + 8, ClassName(o).c_str(), props.substr(0, 1500).c_str());
                    return true;
                }
        }
        auto acts = ObjArray(sc, "Actions");
        Log("autopilot: actions of %s (%s): %u", a + 8, sc ? ClassName(sc).c_str() : "not found", static_cast<unsigned>(acts.size()));
        int i = 0;
        for (void* act : acts) {
            std::string props;
            for (auto& l : DescribeProperties(act, ClassName(act).c_str())) {
                const size_t dot = l.find('.');
                props += " | " + (dot == std::string::npos ? l : l.substr(dot + 1));
            }
            Log("autopilot:   #%d %s%s", i++, ClassName(act).c_str(), props.substr(0, 1500).c_str());
        }
    } else if (strncmp(a, "floorgrid ", 10) == 0) {
        // floorgrid x0 y0 x1 y1 step [ztop zbot]: the first surface below ztop at each grid point (binary search with
        // TraceClear), to map unpathed areas (0-Lighthouse: the swim and the steps have no nav nodes). '-' = none.
        float x0 = 0, y0 = 0, x1 = 0, y1 = 0, st = 200, zt = 1500, zb = -500;
        sscanf_s(a + 10, "%f %f %f %f %f %f %f", &x0, &y0, &x1, &y1, &st, &zt, &zb);
        if (p.pawn && st >= 20.f && fabsf(x1 - x0) / st <= 40 && fabsf(y1 - y0) / st <= 40) {
            for (float y = (std::max)(y0, y1); y >= (std::min)(y0, y1) - 0.1f; y -= st) {
                std::string row;
                for (float x = (std::min)(x0, x1); x <= (std::max)(x0, x1) + 0.1f; x += st) {
                    const FVector top{x, y, zt};
                    float lo = zb, hi = zt;  // surface between lo (blocked) and hi (clear)
                    char cell[16];
                    if (Visible(p.pawn, top, FVector{x, y, zb})) {
                        snprintf(cell, sizeof(cell), "%6s", "-");
                    } else {
                        for (int i = 0; i < 18; ++i) {
                            const float m = (lo + hi) * 0.5f;
                            if (Visible(p.pawn, top, FVector{x, y, m})) hi = m; else lo = m;
                        }
                        snprintf(cell, sizeof(cell), "%6.0f", hi);
                    }
                    row += cell;
                }
                Log("autopilot: floorgrid y=%6.0f:%s", y, row.c_str());
            }
            Log("autopilot: floorgrid x from %.0f step %.0f", (std::min)(x0, x1), st);
        }
    } else if (strncmp(a, "near", 4) == 0 && (a[4] == 0 || a[4] == ' ')) {
        // near [radius] [x y z]: actors that react to damage (debris, ice, crates) or to use, around
        // the pawn or a point. Which object does a quest step like "Destroy the debris" mean?
        float r = 1500.f;
        FVector c = p.location;
        sscanf_s(a + 4, "%f %f %f %f", &r, &c.X, &c.Y, &c.Z);
        int n = 0;
        for (void* o : FindObjectsOfClass("ReactiveActor", "", 100000)) {
            if (!p.pawn || ActorLevel(o) != ActorLevel(p.pawn) || Dist(ActorLoc(o), c) > r) continue;
            const size_t dmg = ObjArray(o, "DamagedReactions").size(), died = ObjArray(o, "DiedReactions").size(),
                         des = ObjArray(o, "DestroyedReactions").size(), used = ObjArray(o, "UsedReactions").size();
            if (!dmg && !died && !des && !used) continue;
            auto des0 = ObjArray(o, "DestroyedReactions");
            Log("autopilot:   near %s (%s) at %s (%.0f uu) label '%s' hidden %d health %.0f reactions dmg %u died %u destroyed %u (%s) used %u breakable %d",
                ObjectName(o).c_str(), ClassName(o).c_str(), V3(ActorLoc(o)).c_str(), Dist(ActorLoc(o), c),
                FullNameProp(o, "Label").c_str(), GetBoolProp(o, "bHidden"), FloatProp(o, "Health", -1.f), (unsigned)dmg, (unsigned)died,
                (unsigned)des, des0.empty() ? "" : (ClassName(des0[0]) + "/" + ObjectName(des0[0])).c_str(), (unsigned)used,
                (int)g_breakable.count(o));
            if (++n >= 60) break;
        }
        Log("autopilot: near %.0f uu of %s: %d reactive actors", r, V3(c).c_str(), n);
    } else if (strncmp(a, "nodes", 5) == 0 && (a[5] == 0 || a[5] == ' ')) {
        // nodes [radius] [x y z]: nav nodes near the pawn or a point, with their edges (shift 16 diagnosis).
        float r = 600.f;
        FVector c = p.location;
        sscanf_s(a + 5, "%f %f %f %f", &r, &c.X, &c.Y, &c.Z);
        int n = 0;
        for (size_t i = 0; i < g_nodes.size() && n < 40; ++i) {
            if (Dist(g_nodes[i].p, c) > r) continue;
            std::string es;
            for (auto& e : g_nodes[i].e) {
                auto f = g_edgeFlags.find({static_cast<int>(i), e.first});
                char b[160];
                snprintf(b, sizeof(b), " -> #%d %s %s f%x", e.first,
                         g_nodes[e.first].ref.Valid() ? ObjectName(g_nodes[e.first].ref.a).c_str() : "?", V3(g_nodes[e.first].p).c_str(),
                         f == g_edgeFlags.end() ? 0 : f->second);
                es += b;
            }
            Log("autopilot:   node #%zu %s %s (%.0f uu)%s", i, g_nodes[i].ref.Valid() ? ObjectName(g_nodes[i].ref.a).c_str() : "?",
                V3(g_nodes[i].p).c_str(), Dist(g_nodes[i].p, c), es.substr(0, 900).c_str());
            ++n;
        }
        Log("autopilot: nodes within %.0f uu of %s: %d", r, V3(c).c_str(), n);
    } else if (strncmp(a, "pawns", 5) == 0) {
        float r = 3000.f;
        FVector c = p.location;
        sscanf_s(a + 5, "%f %f %f %f", &r, &c.X, &c.Y, &c.Z);
        int n = 0;
        for (void* o : HostilesNear(p, c, r)) {
            Log("autopilot:   pawn %s (%s) at %s (%.0f uu) label '%s' health %.0f", ObjectName(o).c_str(), ClassName(o).c_str(),
                V3(ActorLoc(o)).c_str(), Dist(ActorLoc(o), c), FullNameProp(o, "Label").c_str(), FloatProp(o, "Health", -1.f));
            if (++n >= 40) break;
        }
        Log("autopilot: pawns within %.0f uu of %s: %d", r, V3(c).c_str(), n);
    } else if (strncmp(a, "kill ", 5) == 0) {
        // "kill me": test CHEAT (logged), the local player dies by a normal bullet hit (staged host/guest death rows).
        void* o = _stricmp(a + 5, "me") == 0 ? p.pawn : FindActorByName(p, a + 5);
        Log("autopilot: kill %s (%p) -> %d", a + 5, o, o ? CombatKillPawn(o, "StandardBulletStimuliSet") : 0);
    } else if (strncmp(a, "funcs ", 6) == 0) {
        char who[128] = {}, filt[64] = {};
        sscanf_s(a + 6, "%127s %63s", who, (unsigned)sizeof(who), filt, (unsigned)sizeof(filt));
        void* o = FindActorByName(p, who);
        std::string line;
        int n = 0;
        for (auto& f : DescribeFunctions(o, filt)) {
            line += " " + f;
            if (++n % 12 == 0) {
                Log("autopilot:   funcs%s", line.c_str());
                line.clear();
            }
        }
        if (!line.empty()) Log("autopilot:   funcs%s", line.c_str());
        Log("autopilot: funcs of %s (%p) filter '%s': %d", who, o, filt, n);
    } else if (strncmp(a, "damage ", 7) == 0) {
        // damage <actor> [stimuli set] [amount scale]: Actor.TakeDamage as a weapon hit would
        // (debris that a TK-thrown grenade must destroy: TKFragGrenadeStimuliSet).
        // Shift 43: an optional 4th word names the damager (another actor): stages an enemy's hit on an enemy.
        char who[128] = {}, set[96] = "TKFragGrenadeStimuliSet", by[128] = {};
        float atten = 1.f;
        sscanf_s(a + 7, "%127s %95s %f %127s", who, (unsigned)sizeof(who), set, (unsigned)sizeof(set), &atten, by, (unsigned)sizeof(by));
        void* o = FindActorByName(p, who);
        void* dmg = by[0] ? FindActorByName(p, by) : nullptr;
        if (by[0] && !dmg) Log("autopilot: damage: damager %s not found", by);
        else Log("autopilot: damage %s (%p) with %s x%.2f%s%s: %s", who, o, set, atten, by[0] ? " by " : "", by,
                 DamageActor(p, o, set, atten, dmg).c_str());
    } else if (strncmp(a, "find ", 5) == 0) {
        int n = 0;
        std::vector<void*> hits = FindObjectsOfClass("Actor", a + 5, 60);
        for (void* o : FindObjectsOfClass("Actor", "", 100000))  // and by Label
            if (hits.size() < 80 && LabelHas(o, a + 5) && std::find(hits.begin(), hits.end(), o) == hits.end())
                hits.push_back(o);
        for (void* o : hits) {
            if (p.pawn && ActorLevel(o) != ActorLevel(p.pawn)) continue;
            Log("autopilot:   find %s (%s) at %s (%.0f uu) label '%s' usable %d hidden %d hud %d", ObjectName(o).c_str(),
                ClassName(o).c_str(), V3(ActorLoc(o)).c_str(), Dist(p.location, ActorLoc(o)), FullNameProp(o, "Label").c_str(),
                IsUsableObject(o), GetBoolProp(o, "bHidden"), GetBoolProp(o, "bShowHudElements"));
            ++n;
        }
        Log("autopilot: find '%s': %d actors", a + 5, n);
    } else if (strcmp(a, "skip") == 0) {
        if (!g_target.key.empty()) Blacklist(g_target.key, 600.f, "command");
        if (g_target.key == g_explKey) g_explKey.clear();
        g_target = Target{};
        ClearPath();
    } else if (strncmp(a, "log ", 4) == 0) {
        g_set.verbose = strcmp(a + 4, "on") == 0;
        Log("autopilot: verbose %d", g_set.verbose);
    } else if (strncmp(a, "params ", 7) == 0) {
        char who[128] = {}, fn[64] = {};
        sscanf_s(a + 7, "%127s %63s", who, (unsigned)sizeof(who), fn, (unsigned)sizeof(fn));
        void* o = !_stricmp(who, "pawn") ? p.pawn : !_stricmp(who, "ctrl") ? p.controller : FindActorByName(p, who);
        std::wstring wfn(fn, fn + strlen(fn));
        Log("autopilot: params %s.%s:%s", who, fn, o ? DescribeParams(o, wfn.c_str()).c_str() : " (no object)");
    } else if (strncmp(a, "follownear ", 11) == 0) {
        // test aid: how close a follower stays (AutopilotFollowNear at runtime; 80-2000 uu)
        const float v = static_cast<float>(atof(a + 11));
        if (v >= 80.f && v <= 2000.f) g_set.followNear = v;
        Log("autopilot: follow near %.0f uu", g_set.followNear);
    } else if (strncmp(a, "setb ", 5) == 0) {
        // Test CHEAT (logged): write a bool property of an actor ("setb ActivePlasmidPickup1 bShowHudElements 1"), to
        // stage a story state a staged run cannot reach in time (Shift 42: the 1-Welcome plasmid the story shows later).
        char who[128] = {}, prop[64] = {};
        int v = 0;
        if (sscanf_s(a + 5, "%127s %63s %d", who, (unsigned)sizeof(who), prop, (unsigned)sizeof(prop), &v) == 3) {
            void* o = FindActorByName(p, who);
            const int was = o ? GetBoolProp(o, prop) : -1;
            Log("autopilot: CHEAT setb %s.%s %d -> %d: %d", who, prop, was, v, o ? SetBoolProp(o, prop, v != 0) : 0);
        }
    } else if (strncmp(a, "setf ", 5) == 0) {
        // Testing aid: write a float property on the pawn or controller ("setf pawn GroundSpeed 1").
        char who[16] = {}, prop[64] = {};
        float v = 0.f;
        if (sscanf_s(a + 5, "%15s %63s %f", who, (unsigned)sizeof(who), prop, (unsigned)sizeof(prop), &v) == 3) {
            void* o = strcmp(who, "ctrl") == 0 ? p.controller : p.pawn;
            const float was = FloatProp(o, prop, -1.f);
            Log("autopilot: setf %s.%s %.3f -> %.3f: %d", who, prop, was, v, SetFloatPropAp(o, prop, v));
        }
    } else if (strncmp(a, "giveitem ", 9) == 0) {
        // CHEAT (logged): give an item through the game's own ShockPlayer.GiveItemClass, so the
        // inventory message and the level's quest scripts run as for a found item.
        char cls[96] = {};
        int n = 1;
        sscanf_s(a + 9, "%95s %d", cls, (unsigned)sizeof(cls), &n);
        void* c = FindLoadedClass(cls);
        bool ok = false;
        if (c && p.pawn && FunctionParmsSize(p.pawn, L"GiveItemClass") == 8) {
            for (int i = 0; i < n && i < 20; ++i) {
                uint8_t gp[8] = {};
                const int32_t one = 1;
                memcpy(gp, &one, 4);
                memcpy(gp + 4, &c, 4);
                ok = CallFunction(p.pawn, L"GiveItemClass", gp, sizeof(gp));
            }
        }
        Log("autopilot: CHEAT giveitem %s x%d (class %s) -> %d", cls, n, c ? "found" : "NOT loaded", ok);
    } else if (strncmp(a, "runspeed ", 9) == 0) {
        g_runGs = static_cast<float>(atof(a + 9));
        Log("autopilot: runspeed: GroundSpeed %.2f while steering", g_runGs);
    } else if (strncmp(a, "velset ", 7) == 0) {
        g_velSet = static_cast<float>(atof(a + 7));
        Log("autopilot: velset: horizontal velocity %.0f uu/s written before physics while steering (0 = off)", g_velSet);
    } else if (strcmp(a, "save") == 0) {
        g_saveCmdAt = g_now;  // SaveProgress saves at its next tick (host only)
        Log("autopilot: progress save requested%s", IsHost() ? "" : " (ignored: only the host saves)");
    } else {
        Log("autopilot: usage: !autopilot on|off|status|guest|follow|objective|goto x y z|goto off|use|scan|skip|save|record|"
            "route|explore on|off|notarget on|off|move walk|step|log on|off");
    }
    return true;
}
}  // namespace coop
