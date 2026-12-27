// M5: AI targets every player, damage reaches the right player, enemy deaths stay in sync.
// RE: re/m5_ai_damage.md (all RVAs below are build 29852 and are checked before use).
//
// 1. Targeting. Every hostility predicate reads virtual "what am I" functions on the TARGET
//    (ShouldPerceiveAsPlayer etc.). Each puppet gets a per-instance copy of its class vtable with:
//      +0x40C ShouldPerceiveAsPlayer -> 1 (0 while that player is dead)   (like ShockPlayer)
//      +0x414 ShouldPerceiveAsAggressor -> 0, +0x3F0 IsAggressor -> 0     (like ShockPlayer)
//      +0x41C IsEnemy(T) -> 0, except while the puppet is the Damager of a hit on T (so Big
//             Daddies/turrets/bots count a remote player's hit as intentional and retaliate)
//      +0x394 ShouldConsiderForVision / +0x4A8 IsInterestedIn -> 0 (the puppet itself never targets)
//    IsPlayer (+0x128) stays 0: code that sees IsPlayer()==1 casts to ShockPlayer.
//    The aggro weight lookup (0x2FBC50) sees a puppet as a ShockPlayer (weight 1, not splicer 3).
//    AI within 2500 uu of a puppet is kept at normal AI LOD (NormalAILODOverrideTime).
// 2. Damage. AShockPawn::TakeDamage (0x246890) is the single choke point; it is detoured.
// 3. Authority ("host" mode, default):
//    - Enemies run independently on every machine (no AI movement replication in M5).
//    - Damage to a player from an enemy counts only from the HOST's simulation: when a host
//      enemy hits the puppet of player N, the raw hit (stimuli set name + stimuli, crit,
//      attenuation, hit vectors, bones, attacker path) goes to N, whose game applies it to its
//      real pawn through the original TakeDamage (armor, difficulty, HUD, death all run).
//    - On a client, damage from local enemies (Damager, or its Instigator/Owner, is a ShockAI) to
//      the local player is dropped while the host is in the same map. If the host is elsewhere,
//      the client's own enemies are authoritative for it. Non-AI damage (fire, falling, traps,
//      own explosions) is always local.
//    - Clients ignore hits on puppets (cosmetic only; puppets never lose health).
//    "local" mode (!ai auth local): every player is hurt only by the enemies of its own game;
//    nothing is forwarded. The host's choice is sent to all clients.
//    While M9 enemy replication is active (rep.cpp: the host runs the enemies, clients show frozen
//    replicas) the "host" rules apply whatever the mode (HostAuth()); replicas are named on the wire
//    by the host's path (RepWirePath / RepFindByHostPath) and get RepBeforeDamage/RepAfterDamage
//    around TakeDamage.
// 4. Enemy deaths: when a ShockAI dies on any machine (Health crosses 0 in TakeDamage) its object
//    path, class, location and killing stimuli go to everyone; the others kill their copy with a
//    lethal TakeDamage (same stimuli types, damager = the killer's body there). Puppets are never
//    matched. First death wins; a death is never undone.
#include "autocombat.h"
#include "ai.h"
#include "combat.h"
#include "tkprops.h"
#include "grenades.h"
#include "pvpmodes.h"

#include <windows.h>
#include <MinHook.h>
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
#include "net.h"
#include "puppets.h"
#include "rep.h"      // M9 enemy replication: host paths of replicas, damage scope, authority
#include "scaling.h"  // difficulty scaling: PlayerDamageScale (see PreDamage / OnPuppetHit)
#include "scripthook.h"
#include "wire_policy.h"

namespace coop {
namespace {
// --- RE constants ---------------------------------------------------------------------------------
constexpr uintptr_t kRvaTakeDamage = 0x246890;     // AShockPawn::TakeDamage, thiscall, ret 0x40
constexpr uintptr_t kRvaAggroWeight = 0x2FBC50;    // AEcologyFighter::GetAggroTargetTypeWeight
constexpr uintptr_t kRvaGetStimuliSet = 0x4200A0;  // cdecl(FName) -> fresh DamageStimuliSet copy
constexpr uintptr_t kRvaStimulusAdd = 0x24F4F0;    // TArray<DamageStimulus>::AddItem, thiscall ret 4
constexpr uintptr_t kRvaGNames = 0x1897F14;
// Expected contents of the puppet class vtable (any ShockAI subclass).
constexpr uintptr_t kRvaIsPlayerNo = 0x1FFAA0;     // +0x128
constexpr uintptr_t kRvaRet0 = 0x1FFAC0;           // +0x40C default ShouldPerceiveAsPlayer
constexpr uintptr_t kRvaShockAIDamaged = 0x2E4600; // +0x434
constexpr uintptr_t kSlotIsPlayer = 0x128, kSlotConsiderVision = 0x394, kSlotIsAggressor = 0x3F0,
                    kSlotPerceivePlayer = 0x40C, kSlotPerceiveAggressor = 0x414, kSlotIsEnemy = 0x41C,
                    kSlotDamaged = 0x434, kSlotIsInterestedIn = 0x4A8;
// DamageStimuliSet (non-actor, classdump offsets are exact)
constexpr uintptr_t kSetStimulus = 0x4C;  // TArray<DamageStimulus> {Data, Num, Max}
constexpr uintptr_t kSetName = 0x68;      // name StimuliSetName
constexpr uintptr_t kActLocation = 0x1D8;
constexpr uintptr_t kActLevel = 0xF8;

constexpr uint8_t kMsgHit = 32, kMsgKill = 33, kMsgHealth = 34, kMsgAuth = 35;
constexpr uint8_t kWire = 1;
constexpr int kMaxStims = 12;
constexpr float kLodRadius = 2500.f;
constexpr float kKillMaxDist = 5000.f;  // a synced kill farther than this from our copy is refused

struct RawName {
    int32_t index, number;
};
struct Stim {
    uint8_t type, pad[3];
    float amount, chance;
};
static_assert(sizeof(Stim) == 12, "DamageStimulus is 12 bytes");

using TakeDamage_t = void(__thiscall*)(void* self, void* stimuli, float crit, void* damager, const FVector* loc,
                                       const FVector* nrm, const FVector* imp, RawName effect, float atten,
                                       RawName hiBone, RawName loBone, int32_t melee, RawName extra);
using GetStimuliSet_t = void*(__cdecl*)(RawName name);
using StimulusAdd_t = int(__thiscall*)(void* array, const Stim* s);
using AggroWeight_t = float(__thiscall*)(void* self, void* target);
using Pred1_t = int(__thiscall*)(void* self, void* target);

// --- state (game thread only) --------------------------------------------------------------------
enum class Auth : uint8_t { Host = 0, Local = 1 };
Auth g_auth = Auth::Local;  // until host-run enemy replication lands
// rep.cpp: while enemy replication is active, enemy damage is host-authoritative whatever g_auth says.
bool HostAuth() { return g_auth == Auth::Host || EnemyReplicationActive(); }
bool g_loopback = true;        // hits on a puppet with no real player (!puppettest) hurt us
bool g_targetPuppets = true;   // !ai ignore: puppets not perceived (A/B testing)
bool g_hooksTried = false, g_hookOk = false, g_aggroOk = false, g_helpersOk = false;
TakeDamage_t g_takeDamage = nullptr;  // trampoline (or the raw function if not hooked)
AggroWeight_t g_origAggro = nullptr;
void* g_clsShockAI = nullptr;
void* g_clsShockPlayer = nullptr;
alignas(16) uint8_t g_fakePlayer[0x40] = {};  // only +0x30 (Class = ShockPlayer) is read
bool g_fakePlayerOk = false;

std::map<void*, uint8_t> g_puppetIds;       // puppet pawn -> player id (refreshed every frame)
std::map<void**, void**> g_clones;          // class vtable -> our copy (nullptr: refused)
std::set<void**> g_cloneSet;
std::set<uint8_t> g_remoteIds;              // real remote players right now
bool g_hostSameMap = false;
std::string g_map;
struct RemoteHealth {
    float hp;
    DWORD tick;
};
std::map<uint8_t, RemoteHealth> g_remoteHealth;
void* g_intentPuppet = nullptr;  // IsEnemy override: true for exactly this (puppet, victim) pair
void* g_intentVictim = nullptr;
int g_suppressKillSend = 0;
struct PathEntry {
    void* obj;
    DWORD tick;
};
std::map<std::string, PathEntry> g_pathCache;
float g_healthTimer = 0.f, g_lodTimer = 0.f, g_watchTime = 0.f, g_watchTick = 0.f, g_classRetry = 0.f;
float g_lastSentHp = -1.f;
void* g_spawned = nullptr;
struct Stats {
    unsigned forwarded = 0, received = 0, blocked = 0, killsSent = 0, killsApplied = 0, lodBumps = 0;
} g_stats;

// --- small helpers -------------------------------------------------------------------------------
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
uintptr_t P(uintptr_t a) {
    uintptr_t v = 0;
    return Rd(a, v) ? v : 0;
}
uintptr_t U(const void* p) { return reinterpret_cast<uintptr_t>(p); }

bool Every(DWORD& last, DWORD ms) {
    DWORD now = GetTickCount();
    if (now - last < ms) return false;
    last = now;
    return true;
}

bool InheritsFrom(const void* obj, const void* cls) {
    if (!obj || !cls) return false;
    uintptr_t c = P(U(obj) + 0x30);
    for (int d = 0; c && d < 32; ++d) {
        if (c == U(cls)) return true;
        c = P(c + 0x40);
    }
    return false;
}
bool IsPuppet(const void* a) { return a && g_puppetIds.count(const_cast<void*>(a)) != 0; }
bool IsEnemyPawn(const void* a) { return a && !IsPuppet(a) && InheritsFrom(a, g_clsShockAI); }

float Health(void* pawn) {
    const int off = pawn ? FindPropertyOffset(pawn, "Health") : -1;
    float h = 0.f;
    return (off >= 0 && Rd(U(pawn) + off, h)) ? h : 0.f;
}
FVector Loc(const void* a) {
    FVector v{};
    Rd(U(a) + kActLocation, v);
    return v;
}
float Dist(const FVector& a, const FVector& b) {
    const float dx = a.X - b.X, dy = a.Y - b.Y, dz = a.Z - b.Z;
    return sqrtf(dx * dx + dy * dy + dz * dz);
}
void* ActorRef(void* a, const char* prop) {
    const int off = a ? FindPropertyOffset(a, prop) : -1;
    return off >= 0 ? reinterpret_cast<void*>(P(U(a) + off)) : nullptr;
}
bool Deleted(void* a) {
    const int off = FindPropertyOffset(a, "bDeleteMe");  // Actor, bit 0x200
    uint32_t v = 0;
    return off >= 0 && Rd(U(a) + off, v) && (v & 0x200);
}

std::string NameStr(RawName n) {
    if (n.index <= 0) return std::string();  // None
    const uintptr_t gn = ExeBase() + kRvaGNames;
    int32_t num = 0;
    if (!Rd(gn + 4, num) || n.index >= num) return std::string();
    const uintptr_t e = P(P(gn) + static_cast<uintptr_t>(n.index) * 4);
    std::string s;
    for (int i = 0; e && i < 126; ++i) {
        wchar_t c = 0;
        if (!Rd(e + 0x10 + i * 2, c) || !c) break;
        s.push_back(c < 128 ? static_cast<char>(c) : '?');
    }
    if (n.number > 0) s += std::to_string(n.number - 1);  // engine style: no separator
    return s;
}
RawName NameFromStr(const std::string& s) {
    RawName r{0, 0};
    if (s.empty()) return r;
    std::wstring w(s.begin(), s.end());
    FNameValue v;
    if (LookupName(w.c_str(), v)) r = RawName{v.index, v.number};
    return r;
}

// Which player a damager stands for: the local player or a puppet (directly, or as the
// Instigator/Owner of a weapon/projectile). -1 if none.
int PlayerOf(void* damager, void* localPawn) {
    void* cands[3] = {damager, nullptr, nullptr};
    if (damager) {
        cands[1] = ActorRef(damager, "Instigator");
        cands[2] = ActorRef(damager, "Owner");
    }
    for (void* c : cands) {
        if (!c) continue;
        if (c == localPawn) return LocalPlayerId();
        auto it = g_puppetIds.find(c);
        if (it != g_puppetIds.end()) return it->second;
    }
    return -1;
}
void* PuppetOf(void* damager) {
    void* cands[3] = {damager, damager ? ActorRef(damager, "Instigator") : nullptr,
                      damager ? ActorRef(damager, "Owner") : nullptr};
    for (void* c : cands)
        if (IsPuppet(c)) return c;
    return nullptr;
}
// The enemy pawn behind a hit (the Damager itself, or the Instigator/Owner of its weapon or
// projectile), or nullptr when the hit does not come from an enemy.
void* AiAttacker(void* damager) {
    if (!damager) return nullptr;
    if (IsEnemyPawn(damager)) return damager;
    for (const char* prop : {"Instigator", "Owner"}) {
        void* a = ActorRef(damager, prop);
        if (IsEnemyPawn(a)) return a;
    }
    return nullptr;
}

// Pawns of the local level (LevelInfo.PawnList).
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
void* NearestEnemy(void* localPawn, const FVector& at, float maxDist, const std::string& wantClass = "") {
    void* best = nullptr;
    float bestD = maxDist;
    for (void* p : LevelPawns(localPawn)) {
        if (!IsEnemyPawn(p) || Health(p) <= 0.f || Deleted(p)) continue;
        if (!wantClass.empty() && ClassName(p) != wantClass) continue;
        const float d = Dist(Loc(p), at);
        if (d < bestD) {
            bestD = d;
            best = p;
        }
    }
    return best;
}

// Object path lookup with a small cache (FindObjectByPath scans every object).
void* ResolvePath(const std::string& path) {
    if (path.empty()) return nullptr;
    if (void* r = RepFindByHostPath(path)) return r;  // rep.cpp: a replica of that host object
    const DWORD now = GetTickCount();
    auto it = g_pathCache.find(path);
    if (it != g_pathCache.end()) {
        void* o = it->second.obj;
        if (o && ObjectPath(o) == path && !Deleted(o)) return o;
        if (!o && now - it->second.tick < 5000) return nullptr;  // recently not found
    }
    void* o = FindObjectByPath(path);
    if (o && Deleted(o)) o = nullptr;
    if (it == g_pathCache.end()) CapMap(g_pathCache, 8192);  // paths come from the wire
    g_pathCache[path] = PathEntry{o, now};
    return o;
}

// --- engine calls (guarded) ----------------------------------------------------------------------
bool CheckBytes(uintptr_t rva, const uint8_t* bytes, size_t n, size_t at = 0) {
    for (size_t i = 0; i < n; ++i) {
        uint8_t b = 0;
        if (!Rd(ExeBase() + rva + at + i, b) || b != bytes[i]) return false;
    }
    return true;
}
void* CallGetSet(RawName n) {
    if (!g_helpersOk) return nullptr;
    __try {
        return reinterpret_cast<GetStimuliSet_t>(ExeBase() + kRvaGetStimuliSet)(n);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}
bool CallStimAdd(void* set, const Stim* s) {
    __try {
        reinterpret_cast<StimulusAdd_t>(ExeBase() + kRvaStimulusAdd)(reinterpret_cast<void*>(U(set) + kSetStimulus), s);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
struct DamageArgs {
    void* self;
    void* stimuli;
    float crit;
    void* damager;
    FVector loc, nrm, imp;
    RawName effect;
    float atten;
    RawName hi, lo;
    int32_t melee;
    RawName extra;
};
bool CallTakeDamageRaw(const DamageArgs& a) {
    __try {
        g_takeDamage(a.self, a.stimuli, a.crit, a.damager, &a.loc, &a.nrm, &a.imp, a.effect, a.atten, a.hi, a.lo,
                     a.melee, a.extra);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("ai: exception %08lx in TakeDamage", GetExceptionCode());
        return false;
    }
}
const char* g_modDamageKind = nullptr;
}  // namespace
ModDamageScope::ModDamageScope(const char* kind) : prev(g_modDamageKind) {
    if (!g_modDamageKind) g_modDamageKind = kind;
}
ModDamageScope::~ModDamageScope() { g_modDamageKind = prev; }
const char* ModDamageKind() { return g_modDamageKind; }
namespace {
bool CallTakeDamage(const DamageArgs& a) {
    if (!g_takeDamage) return false;
    ModDamageScope scope("applied by the mod");
    RepBeforeDamage(a.self);  // rep.cpp: a frozen replica dies like a normal enemy (the trampoline skips our detour)
    const bool ok = CallTakeDamageRaw(a);
    RepAfterDamage(a.self);
    return ok;
}
// FFA/TDM damage table helpers (defined with PreDamage).
bool BotLike(void* a);
float TableDamage(const char* setName, const Stim* st, int n, RawName hi, RawName lo, bool fromBot, float atten, bool* head,
                  std::string* basis);
void WriteHealth(void* v, float hp);
void FinishTableDamage(void* v, float before, float desired, const DamageArgs* again, void* damager, const char* what,
                       bool head);
extern int g_tableLethalDepth;
// A fresh stimuli set named `name` (so MomentumScale/DamageType come from the game's config) with
// exactly these stimuli.
void* BuildSet(const std::string& name, const std::vector<Stim>& stims) {
    void* set = CallGetSet(NameFromStr(name));
    if (!set) return nullptr;
    if (!Wr<int32_t>(U(set) + kSetStimulus + 4, 0)) return nullptr;  // Num = 0, keeps the buffer
    for (const Stim& s : stims)
        if (!CallStimAdd(set, &s)) return nullptr;
    return set;
}
void ReadSet(void* set, RawName& name, Stim* out, int& n) {
    n = 0;
    name = RawName{0, 0};
    if (!set) return;
    Rd(U(set) + kSetName, name);
    uintptr_t data = P(U(set) + kSetStimulus);
    int32_t num = 0;
    if (!data || !Rd(U(set) + kSetStimulus + 4, num) || num <= 0) return;
    if (num > kMaxStims) num = kMaxStims;
    for (int32_t i = 0; i < num; ++i)
        if (Rd(data + i * sizeof(Stim), out[n])) ++n;
}
std::string StimList(const std::vector<Stim>& v) {
    std::string s;
    char b[48];
    for (auto& x : v) {
        snprintf(b, sizeof(b), "%s%u:%.1f", s.empty() ? "" : " ", x.type, x.amount);
        s += b;
    }
    return s.empty() ? "-" : s;
}

// --- wire -----------------------------------------------------------------------------------------
struct Writer {
    std::vector<uint8_t> b;
    template <typename T>
    void put(const T& v) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(&v);
        b.insert(b.end(), p, p + sizeof(T));
    }
    void str(const std::string& s) {
        // 9 strings in a hit message: keep it under the 1000-byte module payload limit.
        const uint8_t n = static_cast<uint8_t>(s.size() > 100 ? 100 : s.size());
        put(n);
        b.insert(b.end(), s.begin(), s.begin() + n);
    }
    void stims(const std::vector<Stim>& v) {
        put(static_cast<uint8_t>(v.size()));
        for (auto& s : v) {
            put(s.type);
            put(s.amount);
            put(s.chance);
        }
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
    std::vector<Stim> stims() {
        std::vector<Stim> v;
        const uint8_t c = get<uint8_t>();
        for (uint8_t k = 0; ok && k < c && k < kMaxStims; ++k) {
            Stim s{};
            s.type = get<uint8_t>();
            s.amount = get<float>();
            s.chance = get<float>();
            // Only the engine's stimulus types, and real numbers (indexes and damage maths use them).
            if (s.type >= kWireStimTypes || !std::isfinite(s.amount) || !std::isfinite(s.chance)) continue;
            v.push_back(s);
        }
        return v;
    }
};

struct HitMsg {
    uint8_t target = 0;
    float crit = 0.f, atten = 1.f;
    int32_t melee = 0;
    FVector loc{}, nrm{}, imp{}, attackerLoc{};
    std::string setName, effect, hi, lo, extra, damagerPath, damagerClass, attackerPath, attackerClass;
    std::vector<Stim> stims;
};
std::vector<uint8_t> Encode(const HitMsg& m) {
    Writer w;
    w.put(kWire);
    w.put(m.target);
    w.put(m.crit);
    w.put(m.atten);
    w.put(static_cast<uint8_t>(m.melee ? 1 : 0));
    w.put(m.loc);
    w.put(m.nrm);
    w.put(m.imp);
    w.put(m.attackerLoc);
    for (auto* s : {&m.setName, &m.effect, &m.hi, &m.lo, &m.extra, &m.damagerPath, &m.damagerClass, &m.attackerPath,
                    &m.attackerClass})
        w.str(*s);
    w.stims(m.stims);
    return w.b;
}
bool Decode(const uint8_t* p, size_t n, HitMsg& m) {
    Reader r{p, n};
    if (r.get<uint8_t>() != kWire) return false;
    m.target = r.get<uint8_t>();
    m.crit = r.get<float>();
    m.atten = r.get<float>();
    m.melee = r.get<uint8_t>();
    m.loc = r.get<FVector>();
    m.nrm = r.get<FVector>();
    m.imp = r.get<FVector>();
    m.attackerLoc = r.get<FVector>();
    for (auto* s : {&m.setName, &m.effect, &m.hi, &m.lo, &m.extra, &m.damagerPath, &m.damagerClass, &m.attackerPath,
                    &m.attackerClass})
        *s = r.str();
    m.stims = r.stims();
    return r.ok;
}

struct KillMsg {
    std::string path, cls, setName, killerPath;
    FVector loc{};
    uint8_t killerPlayer = 255;  // 255: not a player
    std::vector<Stim> stims;
};
std::vector<uint8_t> Encode(const KillMsg& k) {
    Writer w;
    w.put(kWire);
    w.str(k.path);
    w.str(k.cls);
    w.put(k.loc);
    w.str(k.setName);
    w.put(k.killerPlayer);
    w.str(k.killerPath);
    w.stims(k.stims);
    return w.b;
}
bool Decode(const uint8_t* p, size_t n, KillMsg& k) {
    Reader r{p, n};
    if (r.get<uint8_t>() != kWire) return false;
    k.path = r.str();
    k.cls = r.str();
    k.loc = r.get<FVector>();
    k.setName = r.str();
    k.killerPlayer = r.get<uint8_t>();
    k.killerPath = r.str();
    k.stims = r.stims();
    return r.ok;
}

// --- applying remote events ----------------------------------------------------------------------
std::deque<HitMsg> g_loopbackHits;

float g_meleeReach = 320.f;  // !ai reach <uu>
void ApplyHit(const HitMsg& m, int from) {
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn) return;
    const float before = Health(lp.pawn);
    if (before <= 0.f) {
        Log("ai: hit from player %d's enemies ignored, we are dead", from);
        return;
    }
    // Melee reach check (LAN test: melee hits from several metres away). The host judged the hit on
    // our body there (~100 ms old); if the attacker is clearly out of reach of where we really are,
    // drop it. Generous limit to allow for lag and lunges.
    if (m.melee) {
        const float dx = m.attackerLoc.X - lp.location.X, dy = m.attackerLoc.Y - lp.location.Y,
                    dz = m.attackerLoc.Z - lp.location.Z;
        const float dist = sqrtf(dx * dx + dy * dy + dz * dz);
        if (dist > g_meleeReach) {
            Log("ai: melee hit from player %d's %s dropped: attacker %.0f uu from us (reach %.0f)", from,
                m.attackerClass.c_str(), dist, g_meleeReach);
            return;
        }
    }
    void* set = BuildSet(m.setName, m.stims);
    if (!set) {
        Log("ai: hit from player %d: could not build stimuli set '%s'", from, m.setName.c_str());
        return;
    }
    // Damager: the same weapon/projectile if it exists here, else our copy of the attacker, else
    // the nearest enemy of that class (HUD direction indicator), else None.
    void* damager = ResolvePath(m.damagerPath);
    if (damager && ClassName(damager) != m.damagerClass) damager = nullptr;
    const char* how = "same object";
    if (!damager) {
        damager = ResolvePath(m.attackerPath);
        if (damager && ClassName(damager) != m.attackerClass) damager = nullptr;
        how = "attacker";
    }
    if (!damager) {
        damager = NearestEnemy(lp.pawn, m.attackerLoc, 3000.f, m.attackerClass);
        how = "stand-in";
    }
    if (!damager) how = "none";
    DamageArgs a{};
    a.self = lp.pawn;
    a.stimuli = set;
    a.crit = m.crit;
    a.damager = damager;
    a.loc = m.loc;
    a.nrm = m.nrm;
    a.imp = m.imp;
    a.effect = NameFromStr(m.effect);
    a.atten = m.atten;
    a.hi = NameFromStr(m.hi);
    a.lo = NameFromStr(m.lo);
    a.melee = m.melee;
    a.extra = NameFromStr(m.extra);
    const bool exact = m.extra == "PvpExactDamage";
    float exactDmg = 0.f;
    if (exact) {
        for (auto& s2 : m.stims) exactDmg += s2.amount;
        exactDmg *= m.atten > 0.f ? m.atten : 1.f;
        a.extra = NameFromStr("None");
        WriteHealth(lp.pawn, before + 100000.f);
    }
    bool ok;
    {
        ModDamageScope scope("a hit forwarded from another copy (its enemy)");
        ok = CallTakeDamage(a);
    }
    if (exact) {
        char what[128];
        snprintf(what, sizeof(what), "bot %s -> me (client), set %s, bone %s", m.attackerClass.c_str(), m.setName.c_str(),
                 m.hi.c_str());
        FinishTableDamage(lp.pawn, before, exactDmg, &a, damager, what, false);
    }
    ++g_stats.received;
    AutoCombatNoteHit(damager, -1, m.setName.c_str());
    Log("ai: hit from player %d's %s (%s): set '%s' [%s] crit %.2f att %.2f, damager %s (%s) -> %d, health %.1f -> %.1f",
        from, m.attackerClass.c_str(), m.attackerPath.c_str(), m.setName.c_str(), StimList(m.stims).c_str(), m.crit,
        m.atten, damager ? ObjectName(damager).c_str() : "None", how, ok, before, Health(lp.pawn));
}

// Returns true if this copy killed the enemy now; `enemy` = the enemy it names here (nullptr if none).
bool ApplyKill(const KillMsg& k, uint8_t from, void** enemy = nullptr) {
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn) return false;
    void* obj = ResolvePath(k.path);
    if (!obj || !IsEnemyPawn(obj) || ClassName(obj) != k.cls) {
        Log("ai: kill from player %u: %s (%s) not here%s", from, k.path.c_str(), k.cls.c_str(),
            obj ? " (different object with that path)" : "");
        return false;
    }
    if (enemy) *enemy = obj;
    const float hp = Health(obj);
    if (hp <= 0.f || Deleted(obj)) {  // idempotent: combat.cpp may already have killed it
        Log("ai: kill from player %u: %s already dead here", from, k.path.c_str());
        return false;
    }
    const float d = Dist(Loc(obj), k.loc);
    if (d > kKillMaxDist) {
        Log("ai: kill from player %u: %s is %.0f uu from where it died there; refusing (likely a different spawn)",
            from, k.path.c_str(), d);
        return false;
    }
    void* damager = nullptr;
    if (k.killerPlayer != 255) {
        if (k.killerPlayer == LocalPlayerId()) damager = lp.pawn;
        for (auto& kv : g_puppetIds)
            if (kv.second == k.killerPlayer) damager = kv.first;
    } else {
        damager = ResolvePath(k.killerPath);
    }
    std::vector<Stim> stims = k.stims;
    if (stims.empty()) stims.push_back(Stim{8 /*GenericPiercing*/, {}, 0.f, 1.f});
    for (auto& s : stims) {
        s.amount = 1e6f;
        s.chance = 1.f;
    }
    void* set = BuildSet(k.setName, stims);
    DamageArgs a{};
    a.self = obj;
    a.stimuli = set;
    a.damager = damager;
    a.loc = Loc(obj);
    a.atten = 1.f;
    const bool ok = set && CallTakeDamage(a);
    float after = Health(obj);
    if (after > 0.f) {
        // Resisted (immunity to that stimulus type): plain lethal piercing damage instead.
        struct {
            uint8_t type, pad[3];
            float amount, chance;
            void* damager;
        } sp{8, {}, 1e6f, 1.f, damager};
        ++g_suppressKillSend;
        if (FunctionParmsSize(obj, L"TakeSimpleDamage") == sizeof(sp)) CallFunction(obj, L"TakeSimpleDamage", &sp, sizeof(sp));
        --g_suppressKillSend;
        after = Health(obj);
    }
    ++g_stats.killsApplied;
    Log("ai: kill from player %u: %s (%s) set '%s' killer %s -> %d, health %.1f -> %.1f%s", from, k.path.c_str(),
        k.cls.c_str(), k.setName.c_str(), damager ? ObjectName(damager).c_str() : "None", ok, hp, after,
        after > 0.f ? "  STILL ALIVE" : "");
    return true;
}

void OnHitMsg(uint8_t from, const uint8_t* p, size_t n) {
    HitMsg m;
    if (!Decode(p, n, m)) {
        Log("ai: bad hit message from player %u", from);
        return;
    }
    if (from != 0) {
        Log("ai: hit message from player %u ignored (only the host forwards hits)", from);
        return;
    }
    if (m.target != LocalPlayerId()) return;
    ApplyHit(m, from);
}
void OnKillMsg(uint8_t from, const uint8_t* p, size_t n) {
    KillMsg k;
    if (!Decode(p, n, k)) {
        Log("ai: bad kill message from player %u", from);
        return;
    }
    void* enemy = nullptr;
    const bool killedHere = ApplyKill(k, from, &enemy);
    // Horde kill credit (host): only for the sender itself, and only for an enemy this copy saw it fight: alive here
    // until this kill, or damaged by that player in the last 15 s (combat.cpp's own record, not the message).
    if (k.killerPlayer != 255) {
        const bool credit = k.killerPlayer == from && enemy && (killedHere || CombatDamagedRecently(enemy, from, 15000));
        if (credit) {
            PvpModesOnAiKill(k.killerPlayer);
        } else if (IsHost()) {
            static RejectLog rejects;
            uint32_t cnt = 0;
            if (rejects.Note(from, GetTickCount(), cnt))
                Log("ai: no kill credit for %u claim(s) from player %u (credit for player %u, enemy %s)", cnt, from, k.killerPlayer,
                    enemy ? "not fought by that player here" : "not here");
        }
    }
}
void OnHealthMsg(uint8_t from, const uint8_t* p, size_t n) {
    if (n < 5 || p[0] != kWire) return;
    float hp = 0.f;
    memcpy(&hp, p + 1, 4);
    auto it = g_remoteHealth.find(from);
    const bool wasDead = it != g_remoteHealth.end() && it->second.hp <= 0.f;
    if ((hp <= 0.f) != wasDead) Log("ai: player %u is now %s (health %.1f)", from, hp <= 0.f ? "dead" : "alive", hp);
    g_remoteHealth[from] = RemoteHealth{hp, GetTickCount()};
}
void OnAuthMsg(uint8_t from, const uint8_t* p, size_t n) {
    if (from != 0 || n < 2 || p[0] != kWire) return;
    const Auth a = p[1] == 1 ? Auth::Local : Auth::Host;
    if (a != g_auth) Log("ai: host set authority mode '%s'", a == Auth::Host ? "host" : "local");
    g_auth = a;
}

// --- puppet vtables ------------------------------------------------------------------------------
bool PuppetTargetable(void* self) {
    if (!g_targetPuppets) return false;
    auto it = g_puppetIds.find(self);
    if (it == g_puppetIds.end()) return false;  // a retired body still on the cloned vtable: never a target
    auto h = g_remoteHealth.find(it->second);
    if (h == g_remoteHealth.end() || GetTickCount() - h->second.tick > 3000) return true;
    return h->second.hp > 0.f;
}
int __fastcall PuppetPerceiveAsPlayer(void* self, void*) { return PuppetTargetable(self) ? 1 : 0; }
int __fastcall PuppetNo(void*, void*) { return 0; }
int __fastcall PuppetNoArg(void*, void*, void*) { return 0; }
int __fastcall PuppetIsEnemy(void* self, void*, void* t) {
    return (t && self == g_intentPuppet && t == g_intentVictim) ? 1 : 0;
}

bool InText(uintptr_t va) {
    static uintptr_t lo = 0, hi = 0;
    if (!lo) {
        const uintptr_t b = ExeBase();
        auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(b);
        auto nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(b + dos->e_lfanew);
        auto sec = IMAGE_FIRST_SECTION(nt);
        for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
            if (memcmp(sec->Name, ".text", 5) == 0) {
                lo = b + sec->VirtualAddress;
                hi = lo + sec->Misc.VirtualSize;
            }
        }
        if (!lo) lo = hi = 1;
    }
    return va >= lo && va < hi;
}

void** MakeClone(void** vt) {
    const uintptr_t b = ExeBase();
    auto slot = [&](uintptr_t off) { return P(U(vt) + off); };
    if (slot(kSlotIsPlayer) != b + kRvaIsPlayerNo || slot(kSlotPerceivePlayer) != b + kRvaRet0 ||
        slot(kSlotDamaged) != b + kRvaShockAIDamaged) {
        Log("ai: puppet vtable %p is not the expected ShockAI layout (+128=%p +40C=%p +434=%p); not patching", vt,
            reinterpret_cast<void*>(slot(kSlotIsPlayer)), reinterpret_cast<void*>(slot(kSlotPerceivePlayer)),
            reinterpret_cast<void*>(slot(kSlotDamaged)));
        return nullptr;
    }
    size_t n = 0;
    while (n < 0x400 && InText(slot(n * 4))) ++n;
    if (n * 4 <= kSlotIsInterestedIn) {
        Log("ai: puppet vtable %p has only %u slots; not patching", vt, static_cast<unsigned>(n));
        return nullptr;
    }
    void** mem = new void*[n + 1];
    mem[0] = reinterpret_cast<void*>(P(U(vt) - 4));  // RTTI complete object locator
    for (size_t i = 0; i < n; ++i) mem[i + 1] = reinterpret_cast<void*>(slot(i * 4));
    void** c = mem + 1;
    c[kSlotPerceivePlayer / 4] = reinterpret_cast<void*>(&PuppetPerceiveAsPlayer);
    c[kSlotPerceiveAggressor / 4] = reinterpret_cast<void*>(&PuppetNo);
    c[kSlotIsAggressor / 4] = reinterpret_cast<void*>(&PuppetNo);
    c[kSlotIsEnemy / 4] = reinterpret_cast<void*>(&PuppetIsEnemy);
    c[kSlotConsiderVision / 4] = reinterpret_cast<void*>(&PuppetNoArg);
    c[kSlotIsInterestedIn / 4] = reinterpret_cast<void*>(&PuppetNoArg);
    Log("ai: cloned puppet vtable %p (%u slots) -> %p", vt, static_cast<unsigned>(n), c);
    return c;
}

void PatchPuppet(void* pawn) {
    void** vt = reinterpret_cast<void**>(P(U(pawn)));
    if (!vt || g_cloneSet.count(vt)) return;
    auto it = g_clones.find(vt);
    void** c = it != g_clones.end() ? it->second : (g_clones[vt] = MakeClone(vt));
    if (c) {
        g_cloneSet.insert(c);
        if (Wr(U(pawn), c))
            Log("ai: puppet %s (player %u) is now a hostile target", ObjectName(pawn).c_str(), g_puppetIds[pawn]);
    }
}

// --- the TakeDamage detour -----------------------------------------------------------------------
struct DamageCall {
    void* self;
    void* stimuli;
    float crit;
    void* damager;
    const FVector *loc, *nrm, *imp;
    RawName effect;
    float atten;
    RawName hi, lo;
    int32_t melee;
    RawName extra;
    // filled by PreDamage
    bool trackDeath;
    float hpBefore;
    bool setIntent;
    void *prevIntentP, *prevIntentV;
    RawName setName;
    Stim stims[kMaxStims];
    int nStims;
    int puppetId;  // >= 0: the victim is this player's puppet (PvP observer is told after the call)
    // FFA/TDM damage table (pvpmodes): the native damage runs on a raised health, then Health = before - enfDesired.
    bool enforce;
    float enfBefore, enfDesired;
    bool enfHead;
    char enfWhat[96];
};
TakeDamage_t g_origTakeDamage = nullptr;
PuppetHitObserver g_puppetObserver = nullptr;
DamageObserver g_damageObserver = nullptr;
void NotifyDamageObserver(void* victim, void* damager) {
    __try {
        g_damageObserver(victim, damager);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Calls the PvP observer (pvp.cpp) for a hit on a puppet.
bool NotifyPuppetObserver(const DamageCall& c, bool before) {
    if (!g_puppetObserver || c.puppetId < 0 || ScriptHooksSuppressed()) return false;
    PuppetHit h{};
    h.puppet = c.self;
    h.playerId = static_cast<uint8_t>(c.puppetId);
    h.stimuli = c.stimuli;
    h.crit = c.crit;
    h.damager = c.damager;
    if (c.loc) h.loc = *c.loc;
    if (c.nrm) h.nrm = *c.nrm;
    if (c.imp) h.imp = *c.imp;
    h.effect = FNameValue{c.effect.index, c.effect.number};
    h.atten = c.atten;
    h.hi = FNameValue{c.hi.index, c.hi.number};
    h.lo = FNameValue{c.lo.index, c.lo.number};
    h.melee = c.melee;
    __try {
        return g_puppetObserver(h, before);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
DWORD g_logBlock = 0, g_logNonAi = 0;

std::vector<Stim> StimVec(const DamageCall& c) { return std::vector<Stim>(c.stims, c.stims + c.nStims); }

// Shift 14: hit coalescing (see OnPuppetHit).
struct PendHit {
    HitMsg msg;  // stim amounts = what was merged since the last send
    DWORD sentAt = 0;
    unsigned merged = 0;
};
std::map<std::string, PendHit> g_hitPend;
void FlushHit(PendHit& ph) {
    if (!ph.merged) return;
    auto bytes = Encode(ph.msg);
    SendMsg(kMsgHit, bytes.data(), bytes.size(), ph.msg.target, true);
    for (auto& s : ph.msg.stims) s.amount = 0.f;
    ph.merged = 0;
    ph.sentAt = GetTickCount();
}
void FlushHits() {
    const DWORD now = GetTickCount();
    for (auto it = g_hitPend.begin(); it != g_hitPend.end();) {
        if (it->second.merged && now - it->second.sentAt >= 100) FlushHit(it->second);
        if (!it->second.merged && now - it->second.sentAt > 5000) it = g_hitPend.erase(it);
        else ++it;
    }
}

void OnPuppetHit(DamageCall& c, uint8_t id) {
    if (!HostAuth() || !IsHost()) return;  // clients: cosmetic only
    void* attacker = AiAttacker(c.damager);
    if (!attacker) {
        if (Every(g_logNonAi, 2000))
            Log("ai: non-enemy damage to puppet of player %u (damager %s) not forwarded", id,
                c.damager ? ClassName(c.damager).c_str() : "None");
        return;
    }
    // 2026-12-25 plasmid tests: a player's Insect Swarm (owner set) is the players' own: its hits on another player's
    // body are not forwarded (rep.cpp also turns such a swarm onto a real enemy).
    if (ClassName(attacker).find("InsectSwarm") != std::string::npos && GetObjectProp(attacker, "SwarmPlayerOwner")) {
        static DWORD logSwarm = 0;
        if (Every(logSwarm, 2000)) Log("ai: a player's insect swarm %s hit puppet of player %u: not forwarded (players' own swarm)", ObjectPath(attacker).c_str(), id);
        return;
    }
    // Shift 11 (user: "I hacked turrets and they are still shooting me"): a hacked turret/camera/bot on the
    // host shoots the players' splicer-bodied puppets as enemies. Those hits are not the player's: not forwarded.
    if (AutoCombatIsPlayersFriend(attacker) || (c.damager && c.damager != attacker && AutoCombatIsPlayersFriend(c.damager))) {
        static DWORD logFriend = 0;
        if (Every(logFriend, 2000))
            Log("ai: hacked %s hit puppet of player %u: not forwarded (friend of the players)", ObjectPath(attacker).c_str(), id);
        return;
    }
    HitMsg m;
    m.target = id;
    m.crit = c.crit;
    // scaling.cpp: the host scales enemy damage to remote players before forwarding (the client
    // applies the hit through the trampoline, so it is never scaled twice).
    m.atten = c.atten * PlayerDamageScale(true, false);
    m.melee = c.melee;
    if (c.loc) m.loc = *c.loc;
    if (c.nrm) m.nrm = *c.nrm;
    if (c.imp) m.imp = *c.imp;
    m.attackerLoc = Loc(attacker);
    m.setName = NameStr(c.setName);
    m.effect = NameStr(c.effect);
    m.hi = NameStr(c.hi);
    m.lo = NameStr(c.lo);
    m.extra = NameStr(c.extra);
    m.damagerPath = c.damager ? ObjectPath(c.damager) : std::string();
    m.damagerClass = c.damager ? ClassName(c.damager) : std::string();
    m.attackerPath = ObjectPath(attacker);
    m.attackerClass = ClassName(attacker);
    m.stims = StimVec(c);
    if (PvpModesDamageTableOn() && BotLike(attacker)) {
        // The table's number for this hit; the client applies exactly this (ApplyHit, extra = PvpExactDamage).
        bool head = false;
        std::string basis;
        const float d = TableDamage(m.setName.c_str(), c.stims, c.nStims, c.hi, c.lo, true, c.atten, &head, &basis);
        if (d > 0.f) {
            m.stims.assign(1, Stim{8 /*GenericPiercing*/, {}, d, 1.f});
            m.atten = 1.f;
            m.extra = "PvpExactDamage";
            static DWORD s_logAt = 0;
            if (Every(s_logAt, 1000))
                Log("pvpdmg: bot %s -> player %u: set %s (%s), bone %s%s: %.1f (exact, sent)", ObjectName(attacker).c_str(), id,
                    m.setName.c_str(), basis.c_str(), m.hi.c_str(), head ? " HEADSHOT" : "", d);
        }
    }
    const bool real = g_remoteIds.count(id) != 0;
    if (real && !m.melee) {
        // Shift 43: a blast of one of our enemy grenades on a Telekinesis-ready player's body waits for that player's
        // late catch of it (grenades.cpp, kLateCatchWindow); sent then unless the catch was granted.
        auto bytes = Encode(m);
        if (GrenadeHoldPuppetHit(id, Loc(c.self), [bytes, id]() { SendMsg(kMsgHit, bytes.data(), bytes.size(), id, true); })) {
            ++g_stats.forwarded;
            return;
        }
    }
    if (real) {
        // Shift 14 (6-Resi 21:51:08: msg 32 sent 780 KB / 3,889 packets in 10 s to the laptop; a Molotov
        // Grenadier's fire hit a player's puppet 14,447 times in 61 s, once per host frame at ~480 fps): non-melee hits
        // of the same attacker, set and stim types are summed (amount x atten) over 100 ms and sent as one.
        const std::string key = std::to_string(id) + "|" + m.attackerPath + "|" + m.setName;
        auto it = g_hitPend.find(key);
        const DWORD now = GetTickCount();
        bool merged = false;
        if (!m.melee && it != g_hitPend.end() && now - it->second.sentAt < 100) {
            HitMsg& p = it->second.msg;
            if (p.stims.size() == m.stims.size()) {
                bool same = true;
                for (size_t i = 0; i < m.stims.size(); ++i) same &= p.stims[i].type == m.stims[i].type;
                if (same) {
                    const float k = p.atten != 0.f ? m.atten / p.atten : 1.f;
                    for (size_t i = 0; i < m.stims.size(); ++i) {
                        p.stims[i].amount += m.stims[i].amount * k;
                        p.stims[i].chance = (std::max)(p.stims[i].chance, m.stims[i].chance);
                    }
                    p.crit = (std::max)(p.crit, m.crit);
                    p.loc = m.loc;
                    ++it->second.merged;
                    merged = true;
                }
            }
        }
        if (!merged) {
            if (it != g_hitPend.end() && it->second.merged) FlushHit(it->second);
            auto bytes = Encode(m);
            SendMsg(kMsgHit, bytes.data(), bytes.size(), id, true);
            PendHit& ph = g_hitPend[key];
            ph.msg = m;
            ph.msg.stims.assign(m.stims.size(), Stim{});
            for (size_t i = 0; i < m.stims.size(); ++i) {
                ph.msg.stims[i] = m.stims[i];
                ph.msg.stims[i].amount = 0.f;  // what is merged from here on
            }
            ph.sentAt = now;
            ph.merged = 0;
        }
    } else if (g_loopback) {
        g_loopbackHits.push_back(m);
    }
    ++g_stats.forwarded;
    AutoCombatNoteHit(attacker, static_cast<int>(id), m.setName.c_str());
    // Shift 14: this ran 2,000+ times a minute in fights. One line per second at most, with the count of hits
    // not logged since the last line.
    static DWORD logHit = 0;
    static unsigned hitsQuiet = 0;
    if (!Every(logHit, 1000)) {
        ++hitsQuiet;
        return;
    }
    Log("ai: %s hit puppet of player %u: set '%s' [%s] damager %s -> %s (+%u hits not logged)", m.attackerPath.c_str(), id,
        m.setName.c_str(), StimList(m.stims).c_str(), m.damagerClass.c_str(),
        real ? "forwarded" : g_loopback ? "no such player, applying to us (loopback)" : "dropped (no such player)",
        hitsQuiet);
    hitsQuiet = 0;
}

// ---- FFA/TDM damage table (user 2026-12-22: bots and players, same health and same damage) ----------
// Bots are host-run splicers. The host knows them exactly; a client treats any ShockAI in an FFA/TDM round as a
// bot (the arena removes the level's own enemies there).
bool BotLike(void* a) {
    if (!a || IsPuppet(a)) return false;
    if (IsHost()) return PvpModesIsBot(a);
    return InheritsFrom(a, g_clsShockAI);
}
float TableDamage(const char* setName, const Stim* st, int n, RawName hi, RawName lo, bool fromBot, float atten, bool* head,
                  std::string* basis) {
    unsigned char types[kMaxStims];
    float am[kMaxStims], ch[kMaxStims];
    const int k = n < kMaxStims ? n : kMaxStims;
    for (int i = 0; i < k; ++i) types[i] = st[i].type, am[i] = st[i].amount, ch[i] = st[i].chance;
    const std::string h = NameStr(hi), l = NameStr(lo);
    return PvpModesTableDamage(setName, types, am, ch, k, h.c_str(), l.c_str(), fromBot, head, basis) *
           (atten > 0.f ? atten : 1.f);
}
void WriteHealth(void* v, float hp) {
    const int off = FindPropertyOffset(v, "Health");
    if (off >= 0) Wr(U(v) + off, hp);
}
// Native damage ran on before + 100000; now the table's number. Lethal: health 0.01 and the same hit again (the
// game's own death: ragdoll, kill credit to the damager), plain lethal damage if that was resisted.
// 2026-12-22 test: the lethal repeat ran through the TakeDamage detour, which began a new table pass on it (health
// +100000, then lethal again, repeat again ...): stack overflow at +0x725939 when a bot killed the host. Depth > 0: the
// repeat is not table-adjusted.
int g_tableLethalDepth = 0;
void FinishTableDamage(void* v, float before, float desired, const DamageArgs* again, void* damager, const char* what,
                       bool head) {
    if (!v || Deleted(v)) return;
    if (before - desired > 0.f) {
        WriteHealth(v, before - desired);
    } else {
        WriteHealth(v, 0.01f);
        ++g_tableLethalDepth;
        if (again) CallTakeDamage(*again);
        if (Health(v) > 0.f) {
            struct {
                uint8_t type, pad[3];
                float amount, chance;
                void* damager;
            } sp{8, {}, 1e6f, 1.f, damager};
            if (FunctionParmsSize(v, L"TakeSimpleDamage") == sizeof(sp)) CallFunction(v, L"TakeSimpleDamage", &sp, sizeof(sp));
        }
        --g_tableLethalDepth;
        if (Health(v) > 0.f) WriteHealth(v, 0.f);
    }
    static DWORD s_logAt = 0;
    static unsigned s_quiet = 0;
    if (GetTickCount() - s_logAt < 250) {
        ++s_quiet;
        return;
    }
    s_logAt = GetTickCount();
    Log("pvpdmg: %s%s: %.1f -> %.1f (table %.1f) (+%u not logged)", what, head ? " HEADSHOT" : "", before, Health(v), desired,
        s_quiet);
    s_quiet = 0;
}
void BeginTableDamage(DamageCall& c, bool fromBot, const char* who) {
    if (g_tableLethalDepth > 0) return;  // the lethal repeat of a table hit: the game's own death, no second table pass
    bool head = false;
    std::string basis;
    const std::string set = NameStr(c.setName);
    const float d = TableDamage(set.c_str(), c.stims, c.nStims, c.hi, c.lo, fromBot, c.atten, &head, &basis);
    if (d <= 0.f) return;  // statuses only (shock, freeze, fire start): the game's own handling
    c.enforce = true;
    c.enfBefore = Health(c.self);
    c.enfDesired = d;
    c.enfHead = head;
    snprintf(c.enfWhat, sizeof(c.enfWhat), "%s, set %s (%s), bone %s", who, set.c_str(), basis.c_str(), NameStr(c.hi).c_str());
    WriteHealth(c.self, c.enfBefore + 100000.f);
}

int PreDamage(DamageCall& c) {
    if (!c.self) return 0;
    if (GrenadeDmgTrace(c.self)) {
        ReadSet(c.stimuli, c.setName, c.stims, c.nStims);
        void* inst = c.damager ? ActorRef(c.damager, "Instigator") : nullptr;
        void* dd = c.damager ? ActorRef(c.damager, "Damager") : nullptr;
        Log("ai: dmgtrace %s hp %.0f: damager %s (%s) instigator %s, its Damager %s, set '%s', mirror %d, suppressed %d",
            ObjectName(c.self).c_str(), Health(c.self), c.damager ? ObjectName(c.damager).c_str() : "None",
            c.damager ? ClassName(c.damager).c_str() : "-", inst ? ObjectName(inst).c_str() : "None", dd ? ObjectName(dd).c_str() : "None",
            NameStr(c.setName).c_str(), GrenadeHitIsMirrors(c.self, c.damager) ? 1 : 0, ScriptHooksSuppressed() ? 1 : 0);
    }
    // 2026-12-24 (TK parity): a prop another copy's Telekinesis threw is only moved here (tkprops); its impact
    // damage is the thrower's copy's, which sends the hit. Its collision here would hurt the victim a second time.
    if (GrenadeHitIsMirrors(c.self, c.damager)) {
        static DWORD s_logG = 0;
        if (Every(s_logG, 2000))
            Log("ai: hit on %s by %s (a grenade mirrored from another copy) dropped here: its owner sends it",
                ObjectName(c.self).c_str(), c.damager ? ObjectName(c.damager).c_str() : "None");
        return 1;
    }
    if (c.damager && TkPropRemoteControlled(c.damager)) {
        static DWORD s_log = 0;
        if (Every(s_log, 2000))
            Log("ai: hit on %s by %s (another player's Telekinesis prop) dropped here: the thrower's copy sends it",
                ObjectName(c.self).c_str(), ObjectName(c.damager).c_str());
        return 1;
    }
    // 2026-12-25 (3-Market, mortal guest died 7 times in 4 min): BeeDamageVolume (ShockDamageVolume, 20/s) kept hurting the
    // guest after a CHEAT move (leash, Vita-Chamber exit) had taken it out: a teleport does not untouch the volume, so
    // its pain timer ran on, past death. Damage from a volume that does not encompass the pawn is dropped (and the
    // stale touch ended).
    if (c.damager && IsA(c.damager, "Volume") && FunctionParmsSize(c.damager, L"Encompasses") == 8) {
        uint8_t ep[8] = {};
        void* self = c.self;
        memcpy(ep, &self, 4);
        if (CallFunction(c.damager, L"Encompasses", ep, sizeof(ep)) && !(ep[4] & 1)) {
            static DWORD s_logVol = 0;
            if (Every(s_logVol, 2000))
                Log("ai: damage to %s from %s dropped: not inside the volume (stale touch after a move); untouching it",
                    ObjectName(c.self).c_str(), ObjectName(c.damager).c_str());
            if (FunctionParmsSize(c.damager, L"UnTouch") == 4) {
                void* other = c.self;
                CallFunction(c.damager, L"UnTouch", &other, sizeof(other));
            }
            return 1;
        }
    }
    auto it = g_puppetIds.find(c.self);
    const bool puppet = it != g_puppetIds.end();
    const bool enemy = !puppet && InheritsFrom(c.self, g_clsShockAI);
    if (puppet || enemy) ReadSet(c.stimuli, c.setName, c.stims, c.nStims);
    if (puppet) {
        c.puppetId = it->second;
        // pvp.cpp: a hit by the local player (weapon, plasmid, thrown object, swarm...) is PvP damage.
        if (!NotifyPuppetObserver(c, true)) OnPuppetHit(c, it->second);
        // 2026-12-24 (pass 2, 3-Arcadia 23:35:39, host crash): the guest died, its body's kill did not take (health 0.5,
        // hidden), and Rosie's grenade then hit the body: the original TakeDamage on a dead, controllerless body faulted
        // at exe+0xb55e74 reading 0xC8 (the known OnKilled fault), uncaught, and the host died. A dead body takes no hit.
        if (Health(c.self) <= 1.f) {
            static DWORD s_logDead = 0;
            if (Every(s_logDead, 2000))
                Log("ai: hit on the dead body of player %u (health %.1f) dropped: no TakeDamage on a dead body", it->second, Health(c.self));
            return 1;
        }
        return 0;  // run the original: hit effects play, bDoNotTakeAnyDamage keeps Health
    }
    if (enemy) {
        // 2026-12-26 (Shift 41, 4-Recreation and 3-Arcadia): on a client, a replica Assassin's fire or fireball killed
        // another replica, and that kill went to all ("kill from player 2 ... set 'KeroseneStimuliSet' killer
        // SpawnedAssassin8"), so the host killed its real enemy to match. The host's enemies fight each other on the
        // host: a client drops an enemy's hit on a replica (a player's hit, a hacked machine of the host's, a burn
        // with no attacker still pass).
        if (HostAuth() && g_hostSameMap && !IsHost() && !ScriptHooksSuppressed() && IsEnemyReplica(c.self)) {
            void* atk = AiAttacker(c.damager);
            if (atk && atk != c.self && PuppetOwnerOf(atk) < 0 && GetBoolProp(atk, "bIsHacked") != 1) {
                static DWORD s_logEnemyOnEnemy = 0;
                static unsigned s_n = 0;
                ++s_n;
                if (Every(s_logEnemyOnEnemy, 2000))
                    Log("ai: local hit by enemy %s on replica %s dropped (the host's enemies fight on the host; %u so far)",
                        ObjectName(atk).c_str(), ObjectName(c.self).c_str(), s_n);
                return 1;
            }
        }
        c.trackDeath = true;
        c.hpBefore = Health(c.self);
        // combat.cpp: the local player's hits that skip ProcessEvent (Telekinesis throws, projectiles) are sent too.
        if (c.hpBefore > 0.f && !ScriptHooksSuppressed())
            CombatNativeHit(c.self, c.stimuli, c.crit, c.damager, c.loc, c.nrm, c.imp, c.effect.index, c.effect.number, c.atten,
                            c.hi.index, c.hi.number, c.lo.index, c.lo.number, c.melee);
        // A bot hit on the copy where the hit really happens (replays of remote hits run with hooks suppressed).
        if (c.hpBefore > 0.f && !ScriptHooksSuppressed() && PvpModesDamageTableOn() && BotLike(c.self)) {
            void* atk = AiAttacker(c.damager);
            const bool fromBot = atk && atk != c.self && BotLike(atk);
            BeginTableDamage(c, fromBot, fromBot ? "bot -> bot" : "player -> bot");
        }
        if (void* p = PuppetOf(c.damager)) {  // a remote player hit this enemy: intentional, like the player
            c.setIntent = true;
            c.prevIntentP = g_intentPuppet;
            c.prevIntentV = g_intentVictim;
            g_intentPuppet = p;
            g_intentVictim = c.self;
        }
        return 0;
    }
    if (HostAuth() && g_hostSameMap && !IsHost() && !ScriptHooksSuppressed()) {
        LocalPlayer lp = ReadLocalPlayer();
        if (c.self == lp.pawn) {
            // 2026-12-25 (3-Market, mortal guest: 100 -> 0 health in 7 s near the beehives, no forwarded hit): every
            // local hit on us, rate-limited, with its damager and set, to find what the host does not see.
            static DWORD s_logLocal = 0;
            if (Every(s_logLocal, 1000)) {
                ReadSet(c.stimuli, c.setName, c.stims, c.nStims);
                void* inst = c.damager ? ActorRef(c.damager, "Instigator") : nullptr;
                Log("ai: local hit on us: damager %s (instigator %s), set '%s', health %.0f", c.damager ? ObjectName(c.damager).c_str() : "None",
                    inst ? ObjectName(inst).c_str() : "None", NameStr(c.setName).c_str(), Health(c.self));
            }
            if (void* attacker = AiAttacker(c.damager)) {
                ++g_stats.blocked;
                if (Every(g_logBlock, 2000))
                    Log("ai: local hit by %s on us dropped (the host's enemies are authoritative; %u so far)",
                        ObjectName(attacker).c_str(), g_stats.blocked);
                return 1;
            }
        }
    }
    // scaling.cpp (difficulty by player count): multiply DamageAttenuation of hits on the local
    // player. Enemy hits use the damage curve; player damagers (PvP, own explosives) are never
    // scaled; anything else is environmental. HookTakeDamage passes c.atten to the original.
    {
        LocalPlayer lp = ReadLocalPlayer();
        if (lp.pawn && c.self == lp.pawn && Health(lp.pawn) > 0.f && !ScriptHooksSuppressed() && PvpModesDamageTableOn() &&
            BotLike(AiAttacker(c.damager))) {
            ReadSet(c.stimuli, c.setName, c.stims, c.nStims);
            BeginTableDamage(c, true, "bot -> me (host)");
            if (c.enforce) return 0;  // no difficulty scaling on top of the table
        }
        if (lp.pawn && c.self == lp.pawn) {
            const bool fromEnemy = AiAttacker(c.damager) != nullptr;
            const bool fromPlayer = !fromEnemy && c.damager && PlayerOf(c.damager, lp.pawn) >= 0;
            c.atten *= PlayerDamageScale(fromEnemy, fromPlayer);
        }
    }
    return 0;
}

void PostDamage(DamageCall& c) {
    if (c.enforce) {
        DamageArgs a{};
        a.self = c.self;
        a.stimuli = c.stimuli;
        a.crit = c.crit;
        a.damager = c.damager;
        if (c.loc) a.loc = *c.loc;
        if (c.nrm) a.nrm = *c.nrm;
        if (c.imp) a.imp = *c.imp;
        a.effect = c.effect;
        a.atten = c.atten;
        a.hi = c.hi;
        a.lo = c.lo;
        a.melee = c.melee;
        a.extra = c.extra;
        FinishTableDamage(c.self, c.enfBefore, c.enfDesired, &a, c.damager, c.enfWhat, c.enfHead);
    }
    if (c.puppetId >= 0) NotifyPuppetObserver(c, false);
    if (c.setIntent) {
        g_intentPuppet = c.prevIntentP;
        g_intentVictim = c.prevIntentV;
    }
    // Replays of a remote event (combat.cpp, under ScopedNoScriptHooks) do not re-announce deaths:
    // the machine where the hit really happened already sent the kill.
    if (!c.trackDeath || c.hpBefore <= 0.f || g_suppressKillSend || ScriptHooksSuppressed()) return;
    const float after = Health(c.self);
    if (after > 0.f) return;
    LocalPlayer lp = ReadLocalPlayer();
    KillMsg k;
    k.path = RepWirePath(c.self);  // rep.cpp: the host's path for a replica
    k.cls = ClassName(c.self);
    k.loc = Loc(c.self);
    k.setName = NameStr(c.setName);
    k.stims = StimVec(c);
    const int kp = PlayerOf(c.damager, lp.pawn);
    if (kp >= 0) {
        k.killerPlayer = static_cast<uint8_t>(kp);
        PvpModesOnAiKill(k.killerPlayer);  // Horde kills per player (the host counts; others ignore)
    } else {
        void* a = AiAttacker(c.damager);
        k.killerPath = ObjectPath(a ? a : c.damager);
    }
    auto bytes = Encode(k);
    SendMsg(kMsgKill, bytes.data(), bytes.size(), kToAll, true);
    ++g_stats.killsSent;
    Log("ai: %s (%s) died here (killer %s, set '%s') -> kill sent to all", k.path.c_str(), k.cls.c_str(),
        kp >= 0 ? ("player " + std::to_string(kp)).c_str() : k.killerPath.c_str(), k.setName.c_str());
}

int PreDamageSafe(DamageCall& c) {
    __try {
        return PreDamage(c);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}
void PostDamageSafe(DamageCall& c) {
    __try {
        PostDamage(c);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// 2026-12-24 (coordinator, after the 3-Arcadia host crash): the engine's TakeDamage on a remote player's body (direct
// hits, HurtRadius splash, fire and other damage over time all come through here) runs under SEH: a fault is logged
// and the hit dropped, never the host.
bool CallTakeDamageGuarded(void* self, void* stimuli, float crit, void* damager, const FVector* loc, const FVector* nrm,
                           const FVector* imp, RawName effect, float atten, RawName hi, RawName lo, int32_t melee, RawName extra,
                           DWORD* code) {
    __try {
        g_origTakeDamage(self, stimuli, crit, damager, loc, nrm, imp, effect, atten, hi, lo, melee, extra);
        return true;
    } __except (*code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
void __fastcall HookTakeDamage(void* self, void* /*edx*/, void* stimuli, float crit, void* damager,
                               const FVector* loc, const FVector* nrm, const FVector* imp, RawName effect,
                               float atten, RawName hi, RawName lo, int32_t melee, RawName extra) {
    DamageCall c{};
    c.puppetId = -1;
    c.self = self;
    c.stimuli = stimuli;
    c.crit = crit;
    c.damager = damager;
    c.loc = loc;
    c.nrm = nrm;
    c.imp = imp;
    c.effect = effect;
    c.atten = atten;
    c.hi = hi;
    c.lo = lo;
    c.melee = melee;
    c.extra = extra;
    if (g_damageObserver && stimuli) NotifyDamageObserver(self, damager);  // pvpmodes: Horde contact
    const bool puppetBody = g_puppetIds.count(self) != 0;
    // A dead or hidden remote body takes nothing (splash, fire and DOT too, with or without a stimuli set).
    if (puppetBody && (Health(self) <= 1.f || !stimuli)) {
        static DWORD s_logDead = 0;
        if (Every(s_logDead, 2000))
            Log("ai: damage to the body of player %d dropped (health %.1f, stimuli %s)", static_cast<int>(g_puppetIds[self]), Health(self),
                stimuli ? "set" : "none");
        return;
    }
    if (stimuli && PreDamageSafe(c) == 1) return;
    RepBeforeDamage(self);  // rep.cpp: unfreeze a replica for the duration of the hit
    // c.atten: DamageAttenuation, possibly scaled by PreDamage (scaling.cpp)
    if (puppetBody) {
        DWORD code = 0;
        if (!CallTakeDamageGuarded(self, stimuli, crit, damager, loc, nrm, imp, effect, c.atten, hi, lo, melee, extra, &code)) {
            Log("ai: FAULT %08lx in the engine's TakeDamage on the body of player %d (damager %s): caught, hit dropped",
                static_cast<unsigned long>(code), static_cast<int>(g_puppetIds[self]), damager ? ClassName(damager).c_str() : "None");
            RepAfterDamage(self);
            return;
        }
    } else
        g_origTakeDamage(self, stimuli, crit, damager, loc, nrm, imp, effect, c.atten, hi, lo, melee, extra);
    RepAfterDamage(self);
    if (stimuli) PostDamageSafe(c);
}

float __fastcall HookAggro(void* self, void* /*edx*/, void* target) {
    if (target && g_fakePlayerOk && g_puppetIds.count(target)) target = g_fakePlayer;  // weigh as the player
    return g_origAggro(self, target);
}

void InstallHooks() {
    g_hooksTried = true;
    const uintptr_t b = ExeBase();
    const uint8_t tdA[] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF, 0x68};
    const uint8_t tdB[] = {0x64, 0xA1, 0x00, 0x00, 0x00, 0x00, 0x50, 0x64, 0x89, 0x25};
    const uint8_t ag[] = {0x55, 0x8B, 0xEC, 0x51, 0x56, 0x57, 0x8B, 0xF9, 0x33, 0xF6};
    const uint8_t gs[] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8, 0x83, 0xEC, 0x0C, 0xA1};
    const uint8_t sa[] = {0x55, 0x8B, 0xEC, 0x56, 0x8B, 0xF1, 0x57, 0x8B, 0x7E, 0x04};
    g_helpersOk = CheckBytes(kRvaGetStimuliSet, gs, sizeof(gs)) && CheckBytes(kRvaStimulusAdd, sa, sizeof(sa));
    MH_STATUS st = MH_Initialize();
    const bool mh = st == MH_OK || st == MH_ERROR_ALREADY_INITIALIZED;
    void* td = reinterpret_cast<void*>(b + kRvaTakeDamage);
    if (mh && CheckBytes(kRvaTakeDamage, tdA, sizeof(tdA)) && CheckBytes(kRvaTakeDamage, tdB, sizeof(tdB), 10) &&
        MH_CreateHook(td, reinterpret_cast<void*>(&HookTakeDamage), reinterpret_cast<void**>(&g_origTakeDamage)) ==
            MH_OK &&
        MH_EnableHook(td) == MH_OK) {
        g_hookOk = true;
        g_takeDamage = g_origTakeDamage;
    }
    void* ag0 = reinterpret_cast<void*>(b + kRvaAggroWeight);
    if (mh && CheckBytes(kRvaAggroWeight, ag, sizeof(ag)) &&
        MH_CreateHook(ag0, reinterpret_cast<void*>(&HookAggro), reinterpret_cast<void**>(&g_origAggro)) == MH_OK &&
        MH_EnableHook(ag0) == MH_OK)
        g_aggroOk = true;
    Log("ai: hooks: TakeDamage %s, aggro weight %s, stimuli helpers %s", g_hookOk ? "ok" : "FAILED",
        g_aggroOk ? "ok" : "FAILED", g_helpersOk ? "ok" : "FAILED (no forwarded damage)");
}

// --- per frame -----------------------------------------------------------------------------------
void BumpLod(void* localPawn) {
    if (g_puppetIds.empty()) return;
    std::vector<FVector> at;
    for (auto& kv : g_puppetIds) at.push_back(Loc(kv.first));
    for (void* p : LevelPawns(localPawn)) {
        if (!IsEnemyPawn(p)) continue;
        const FVector l = Loc(p);
        bool close = false;
        for (auto& x : at) close |= Dist(l, x) < kLodRadius;
        if (!close) continue;
        const int off = FindPropertyOffset(p, "NormalAILODOverrideTime");
        float cur = 0.f;
        if (off >= 0 && Rd(U(p) + off, cur) && cur < 0.5f && Wr(U(p) + off, 0.5f)) ++g_stats.lodBumps;
    }
}

std::string Who(void* pawn, void* localPawn) {
    if (!pawn) return "None";
    if (pawn == localPawn) return "LOCAL PLAYER";
    auto it = g_puppetIds.find(pawn);
    if (it != g_puppetIds.end()) return "PUPPET of player " + std::to_string(it->second);
    return ObjectName(pawn);
}

int CallPred(void* self, uintptr_t slot, void* arg) {
    uintptr_t fn = P(P(U(self)) + slot);
    if (!InText(fn)) return -1;
    __try {
        return reinterpret_cast<Pred1_t>(fn)(self, arg);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -2;
    }
}

void LogTargets() {
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn) return;
    void* puppet = g_puppetIds.empty() ? nullptr : g_puppetIds.begin()->first;
    int shown = 0;
    for (void* p : LevelPawns(lp.pawn)) {
        if (!IsEnemyPawn(p)) continue;
        float d = Dist(Loc(p), lp.location);
        if (puppet) d = std::fmin(d, Dist(Loc(p), Loc(puppet)));
        if (d > 4000.f) continue;
        void* target = nullptr;
        if (FunctionParmsSize(p, L"GetAttackTarget") == 4) CallFunction(p, L"GetAttackTarget", &target, sizeof(target));
        const int offLod = FindPropertyOffset(p, "AI_LOD_Level");
        uint8_t lod = 255;
        if (offLod >= 0) Rd(U(p) + offLod, lod);
        Log("ai:  %-34s hp %6.1f lod %u dist %5.0f  target=%s  interested(local)=%d interested(puppet)=%d",
            ObjectName(p).c_str(), Health(p), lod, d, Who(target, lp.pawn).c_str(),
            CallPred(p, kSlotIsInterestedIn, lp.pawn), puppet ? CallPred(p, kSlotIsInterestedIn, puppet) : -9);
        if (++shown >= 24) break;
    }
    if (!shown) Log("ai:  no enemies within 4000 uu of the player or the first puppet");
}

void SendHealth(void* pawn) {
    const float hp = Health(pawn);
    uint8_t b[5] = {kWire};
    memcpy(b + 1, &hp, 4);
    // Unreliable at 2 Hz, reliable on a death/revival edge.
    const bool edge = (hp <= 0.f) != (g_lastSentHp <= 0.f);
    SendMsg(kMsgHealth, b, sizeof(b), kToAll, edge);
    g_lastSentHp = hp;
}
}  // namespace

void SetPuppetHitObserver(PuppetHitObserver fn) { g_puppetObserver = fn; }
void SetDamageObserver(DamageObserver fn) { g_damageObserver = fn; }
bool AiDamageHookActive() { return g_hookOk; }

bool AiApplyStimuli(void* victim, const char* setName, const AiStim* stims, int n, float crit, void* damager,
                    const FVector& loc, const FVector& nrm, const FVector& imp, FNameValue effect, float atten,
                    FNameValue hi, FNameValue lo, bool melee) {
    if (!victim || !g_helpersOk || n < 0 || n > kMaxStims) return false;
    if (!g_takeDamage) g_takeDamage = reinterpret_cast<TakeDamage_t>(ExeBase() + kRvaTakeDamage);
    std::vector<Stim> v;
    for (int i = 0; i < n; ++i) {
        Stim s{};
        s.type = stims[i].type;
        s.amount = stims[i].amount;
        s.chance = stims[i].chance;
        v.push_back(s);
    }
    void* set = (setName && *setName && _stricmp(setName, "None") != 0) ? BuildSet(setName, v) : nullptr;
    if (!set) set = BuildSet("DefaultStimuliSet", v);
    if (!set) return false;
    DamageArgs a{};
    a.self = victim;
    a.stimuli = set;
    a.crit = crit;
    a.damager = damager;
    a.loc = loc;
    a.nrm = nrm;
    a.imp = imp;
    a.effect = RawName{effect.index, effect.number};
    a.atten = atten;
    a.hi = RawName{hi.index, hi.number};
    a.lo = RawName{lo.index, lo.number};
    a.melee = melee ? 1 : 0;
    return CallTakeDamage(a);
}

void UpdateAi(float dt) {
    static bool registered = false;
    if (!registered) {
        registered = true;
        RegisterMsgHandler(kMsgHit, &OnHitMsg);
        RegisterMsgHandler(kMsgKill, &OnKillMsg);
        RegisterMsgHandler(kMsgHealth, &OnHealthMsg);
        RegisterMsgHandler(kMsgAuth, &OnAuthMsg);
    }
    const std::string map = CurrentMapName();
    static uintptr_t s_lvlSwap2 = 0;  // same-map reloads too (see LevelSwapped)
    if (LevelSwapped(s_lvlSwap2) | (map != g_map)) {
        g_map = map;
        g_pathCache.clear();
        g_loopbackHits.clear();
        g_spawned = nullptr;
        g_hitPend.clear();
    }
    if (!g_hitPend.empty()) FlushHits();
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn) return;
    if (!g_clsShockAI || !g_clsShockPlayer) {
        g_classRetry -= dt;
        if (g_classRetry > 0.f) return;
        g_classRetry = 2.f;
        if (!g_clsShockAI) g_clsShockAI = FindLoadedClass("ShockAI");
        if (!g_clsShockPlayer) g_clsShockPlayer = FindLoadedClass("ShockPlayer");
        if (g_clsShockPlayer) {
            *reinterpret_cast<void**>(g_fakePlayer + 0x30) = g_clsShockPlayer;
            g_fakePlayerOk = true;
        }
        if (!g_clsShockAI || !g_clsShockPlayer) return;
        Log("ai: classes ShockAI %p ShockPlayer %p", g_clsShockAI, g_clsShockPlayer);
    }
    if (!g_hooksTried) InstallHooks();
    if (!g_takeDamage) g_takeDamage = reinterpret_cast<TakeDamage_t>(ExeBase() + kRvaTakeDamage);

    g_puppetIds.clear();
    for (auto& [id, pawn] : PuppetBodies()) g_puppetIds[pawn] = id;
    for (auto& kv : g_puppetIds) PatchPuppet(kv.first);

    g_remoteIds.clear();
    g_hostSameMap = false;
    for (auto& r : RemotePlayers()) {
        g_remoteIds.insert(r.id);
        if (r.id == 0 && r.map == map && r.ageMs < 3000) g_hostSameMap = true;
    }

    if ((g_healthTimer -= dt) <= 0.f) {
        g_healthTimer = 0.5f;
        SendHealth(lp.pawn);
    } else if ((Health(lp.pawn) <= 0.f) != (g_lastSentHp <= 0.f)) {
        SendHealth(lp.pawn);
    }
    if ((g_lodTimer -= dt) <= 0.f) {
        g_lodTimer = 0.25f;
        BumpLod(lp.pawn);
    }
    while (!g_loopbackHits.empty()) {
        HitMsg m = g_loopbackHits.front();
        g_loopbackHits.pop_front();
        ApplyHit(m, -1);
    }
    if (g_watchTime > 0.f) {
        g_watchTime -= dt;
        if ((g_watchTick -= dt) <= 0.f) {
            g_watchTick = 1.f;
            Log("ai: --- targets (watch, %.0f s left) ---", g_watchTime);
            LogTargets();
        }
    }
}

bool HandleAiCommand(const char* line) {
    if (strncmp(line, "ai", 2) != 0 || (line[2] != 0 && line[2] != ' ')) return false;
    const char* arg = line[2] ? line + 3 : "";
    LocalPlayer lp = ReadLocalPlayer();
    auto firstPuppet = []() -> std::pair<void*, int> {
        if (g_puppetIds.empty()) return {nullptr, -1};
        return {g_puppetIds.begin()->first, g_puppetIds.begin()->second};
    };
    if (!*arg || strcmp(arg, "status") == 0) {
        Log("ai: auth=%s host=%d hostSameMap=%d hooks td=%d aggro=%d helpers=%d puppets=%u clones=%u loopback=%d "
            "targetPuppets=%d",
            g_auth == Auth::Host ? "host" : "local", IsHost(), g_hostSameMap, g_hookOk, g_aggroOk, g_helpersOk,
            static_cast<unsigned>(g_puppetIds.size()), static_cast<unsigned>(g_cloneSet.size()), g_loopback,
            g_targetPuppets);
        Log("ai: hits forwarded %u received %u blocked %u, kills sent %u applied %u, lod bumps %u", g_stats.forwarded,
            g_stats.received, g_stats.blocked, g_stats.killsSent, g_stats.killsApplied, g_stats.lodBumps);
        for (auto& kv : g_puppetIds) {
            auto h = g_remoteHealth.find(kv.second);
            Log("ai:  puppet %s player %u vtable %s, remote health %s", ObjectName(kv.first).c_str(), kv.second,
                g_cloneSet.count(reinterpret_cast<void**>(P(U(kv.first)))) ? "patched" : "NOT patched",
                h == g_remoteHealth.end() ? "?" : std::to_string(h->second.hp).c_str());
        }
    } else if (strncmp(arg, "auth ", 5) == 0) {
        const bool local = strcmp(arg + 5, "local") == 0;
        if (!IsHost()) {
            Log("ai: only the host sets the authority mode");
            return true;
        }
        g_auth = local ? Auth::Local : Auth::Host;
        uint8_t b[2] = {kWire, static_cast<uint8_t>(local ? 1 : 0)};
        SendMsg(kMsgAuth, b, sizeof(b), kToAll, true);
        Log("ai: authority mode '%s' (sent to clients)", local ? "local" : "host");
    } else if (strncmp(arg, "loopback ", 9) == 0) {
        g_loopback = strcmp(arg + 9, "on") == 0;
        Log("ai: loopback %s", g_loopback ? "on" : "off");
    } else if (strncmp(arg, "ignore ", 7) == 0) {
        g_targetPuppets = strcmp(arg + 7, "on") != 0;
        Log("ai: puppets are %s by enemies", g_targetPuppets ? "perceived" : "ignored");
    } else if (strncmp(arg, "reach", 5) == 0) {
        if (arg[5]) g_meleeReach = static_cast<float>(atof(arg + 6));
        Log("ai: melee reach for forwarded hits %.0f uu", g_meleeReach);
    } else if (strcmp(arg, "targets") == 0) {
        LogTargets();
    } else if (strcmp(arg, "watch") == 0) {
        g_watchTime = g_watchTime > 0.f ? 0.f : 15.f;
        g_watchTick = 0.f;
        Log("ai: watch %s", g_watchTime > 0.f ? "on for 15 s" : "off");
    } else if (strncmp(arg, "spawn", 5) == 0) {
        const char* cls = arg[5] == ' ' ? arg + 6 : "SpawnedRangedAggressorPistol";
        void* c = FindLoadedClass(cls);
        CameraView cam = ReadCamera();
        if (!c || !cam.valid || !lp.pawn) {
            Log("ai: spawn: class '%s' not loaded (try !classes Aggressor)", cls);
            return true;
        }
        const float yaw = (cam.rotation.Yaw & 0xFFFF) * (6.28318530718f / 65536.f);
        FVector at{lp.location.X + cosf(yaw) * 400.f, lp.location.Y + sinf(yaw) * 400.f, lp.location.Z + 20.f};
        void* a = SpawnActorOfClass(c, at, FRotator{0, (cam.rotation.Yaw + 32768) & 0xFFFF, 0});
        g_spawned = a;
        Log("ai: spawned %s -> %s %p (controller %s); use !ai watch to see whom it targets", cls,
            a ? ObjectName(a).c_str() : "(failed)", a, a ? ClassName(ActorRef(a, "Controller")).c_str() : "-");
    } else if (strncmp(arg, "hit", 3) == 0) {
        float amount = 10.f;
        int type = 18;  // STIMULUS_AIGenericPiercing
        if (arg[3] == ' ') sscanf_s(arg + 4, "%f %d", &amount, &type);
        auto [puppet, id] = firstPuppet();
        if (!puppet) {
            Log("ai: hit: no puppet (use !puppettest or connect a second copy)");
            return true;
        }
        void* attacker = NearestEnemy(lp.pawn, Loc(puppet), 1e9f);
        if (!attacker) {
            Log("ai: hit: no enemy in the level to blame (use !ai spawn)");
            return true;
        }
        struct {
            uint8_t type, pad[3];
            float amount, chance;
            void* damager;
        } sp{static_cast<uint8_t>(type), {}, amount, 1.f, attacker};
        const bool ok = FunctionParmsSize(puppet, L"TakeSimpleDamage") == sizeof(sp) &&
                        CallFunction(puppet, L"TakeSimpleDamage", &sp, sizeof(sp));
        Log("ai: hit: simulated %s hitting puppet of player %d (type %d, %.1f) -> %d, puppet health %.1f",
            ObjectName(attacker).c_str(), id, type, amount, ok, Health(puppet));
    } else if (strcmp(arg, "kill") == 0) {
        void* e = (g_spawned && IsEnemyPawn(g_spawned) && Health(g_spawned) > 0.f && !Deleted(g_spawned))
                      ? g_spawned
                      : NearestEnemy(lp.pawn, lp.location, 3000.f);
        if (!e) {
            Log("ai: kill: no live enemy within 3000 uu");
            return true;
        }
        struct {
            uint8_t type, pad[3];
            float amount, chance;
            void* damager;
        } sp{8, {}, 1e6f, 1.f, lp.pawn};
        const float before = Health(e);
        const bool ok = FunctionParmsSize(e, L"TakeSimpleDamage") == sizeof(sp) &&
                        CallFunction(e, L"TakeSimpleDamage", &sp, sizeof(sp));
        Log("ai: kill: %s (%s) -> %d, health %.1f -> %.1f", ObjectPath(e).c_str(), ClassName(e).c_str(), ok, before,
            Health(e));
    } else {
        Log("ai: commands: !ai [status] | auth host|local | loopback on|off | ignore on|off | targets | watch | "
            "spawn [class] | hit [amount] [type] | kill");
    }
    return true;
}
}  // namespace coop
