// M8: player-vs-player damage.
//
// Remote players are puppet Splicer pawns that never lose health (bDoNotTakeAnyDamage). With PvP on,
// when the LOCAL player's weapon or plasmid damages a puppet, the hit is caught on its way into the
// native ShockPawn.TakeDamage / TakeSimpleDamage / TakeScriptedDamage (script hook on
// AActor::ProcessRemoteFunction, which UObject::ProcessEvent calls for every FUNC_Native function:
// 0x725F81..0x725F9D), and its raw inputs are sent to the victim's machine. The victim re-applies
// them to its real pawn through the same native (ProcessEvent), so its own resistances, HUD,
// effects and death run exactly as for a local hit (re/m5_ai_damage.md section 3).
//
// Never blocks the original call: the attacker still sees blood/flinch on the puppet, whose health
// is restored by the engine.
//
// Capture: when ai.cpp's detour of AShockPawn::TakeDamage (0x246890) is installed, hits are taken
// from it (SetPuppetHitObserver) instead of the script hook. That also catches the C++ callers that
// never pass ProcessEvent: thrown objects (Telekinesis, TakeCollisionDamage 0x245EE0), the projectile
// path 0x262F70 and simple/scripted damage (0x2463D0). The script hook stays as the fallback.
//
// Why the engine dealt 0 damage (re/ini/Weapons.ini): the PLAYER's weapons and plasmids emit the
// "AI*" stimulus types (StandardBulletStimuliSet = STIMULUS_AIGenericPiercing 40, WrenchAmmo =
// AIBludgeoning 20, ...): damage meant for AIs. [PlayerResistanceSet] gives every AI* type
// AmountModification=0.0, and the state types (Shocked/Frozen/Burning/Berserk) ChanceModification=0.0.
// So TakeDamage on the player ran fine and dealt exactly 0. Enemies hurt the player through the
// plain types (RangedAggressorPistolWeaponStimuliSet = GenericPiercing 20 + AIGenericPiercing 15).
// The victim therefore remaps AI* -> plain type (AIGenericPiercing 18 -> GenericPiercing 8 ... AIFalling
// 26 -> Falling 17; dropped if the set already has the plain type) and applies the set through the
// original TakeDamage (AiApplyStimuli): resistances, HUD flash, hit direction (Damager = the attacker's
// body), OnDamaged and, at 0 health, the native death (OnKilled, Dying, Vita-Chamber) all run.
//
// Status effects (victim side, our own rules because the player resists every state stimulus):
//   Burning (Incinerate, kerosene...)  damage over time: Heat ticks every 0.5 s through TakeDamage
//   Shocked (Electro Bolt)              stun: movement/input locked, diminishing returns on repeats
//   Frozen (Winter Blast)               short freeze (same lock), own diminishing returns
//   AirBlast / SpringBoardTrap          knockback (Sonic Boom, Cyclone Trap) via Pawn.AddVelocity
// The victim broadcasts each status it actually applied (kMsgStatus); every copy shows it on the
// victim's body with ShockPawn.SetBurning/SetShocked/SetFrozen, cleared when it ends.
//
// Deaths: each machine watches its own pawn's Health. A death within 10 s of a PvP hit is a kill by
// the last attacker. Victims broadcast it; the host keeps the score table and broadcasts it.
// Respawn is the game's own Vita-Chamber flow (ShockPlayer.Dying/Teleporting/Dead); optionally the
// station chosen by PrepareToDie is swapped for a random activated one.
#include "pvp.h"

#include <windows.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#include <imgui.h>
#include "ai.h"
#include "arena.h"
#include "config.h"
#include "engine.h"
#include "hud.h"
#include "log.h"
#include "perf.h"
#include "net.h"
#include "overlay.h"
#include "player_cap.h"
#include "puppets.h"
#include "pvpmodes.h"
#include "scripthook.h"
#include "server.h"
#include "wire_policy.h"

namespace coop {
namespace {
// ---- Messages (M8 range 80-95) -------------------------------------------------------------------
constexpr uint8_t kMsgSession = 80;  // host -> all: PvP on/off, server player id
constexpr uint8_t kMsgHit = 81;      // attacker -> victim: one damage call to re-apply
constexpr uint8_t kMsgKill = 82;     // victim -> all: died (killer or 0xFF)
constexpr uint8_t kMsgScores = 83;   // host -> all: score table
constexpr uint8_t kMsgStatus = 84;   // victim -> all: a status effect applied (shown on its body)
constexpr uint8_t kNoPlayer = 0xFF;
constexpr uint8_t kWireVersion = 1;

enum HitKind : uint8_t { kHitFull = 0, kHitSimple = 1, kHitScripted = 2 };

#pragma pack(push, 1)
struct SessionMsg {
    uint8_t ver;
    uint8_t pvp;
    uint8_t serverId;  // player id of a server copy (no body on clients), or kNoPlayer
    uint8_t reserved;
};
struct WireName {
    char text[40];
    int32_t number;
};
struct WireStim {
    uint8_t type;
    float amount;
    float chance;
};
constexpr int kMaxStim = 8;
struct HitMsg {
    uint8_t ver;
    uint8_t kind;      // HitKind
    uint8_t victim;    // player id of the victim
    uint8_t attacker;  // player id of the attacker
    uint8_t simpleType;
    uint8_t melee;
    uint8_t nStim;
    uint8_t reserved;
    float amount, chance;  // simple/scripted damage
    float crit, attenuation;
    FVector hitLoc, hitNormal, impulse;
    WireStim stim[kMaxStim];
    WireName setName, effect, hiBone, loBone;
};
struct KillMsg {
    uint8_t ver;
    uint8_t victim;
    uint8_t killer;  // kNoPlayer = no PvP killer (fall, enemy, ...)
    uint8_t reserved;
    char weapon[40];
};
enum StatusKind : uint8_t { kStatusNone = 0, kStatusShock = 1, kStatusBurn = 2, kStatusFreeze = 3, kStatusKnock = 4 };
struct StatusMsg {
    uint8_t ver;
    uint8_t victim;
    uint8_t attacker;
    uint8_t kind;      // StatusKind
    float seconds;     // 0 = ends it now
    float strength;    // burn: dps; shock/freeze: diminishing-returns factor applied; knock: speed
};
struct ScoreEntry {
    uint8_t id;
    int16_t kills, deaths;
};
constexpr int kMaxScores = 32;
struct ScoresMsg {
    uint8_t ver;
    uint8_t n;
    ScoreEntry e[kMaxScores];
};
#pragma pack(pop)
static_assert(sizeof(HitMsg) < 1000, "HitMsg too big");

// DamageStimulusType enum (Engine.DamageStimuliSet; order of the names in AShockPawn::TakeDamage).
const char* const kStimNames[] = {
    "Shocked", "ShockedInWater", "Frozen", "FrozenInWater", "Burning", "Diseased", "Berserk", "LatentBerserk",
    "GenericPiercing", "ArmorPiercing", "AntiPersonnel", "Bludgeoning", "Heat", "Cold", "Electric",
    "ElectricInWater", "Explosive", "Falling", "AIGenericPiercing", "AIArmorPiercing", "AIAntiPersonnel",
    "AIBludgeoning", "AIHeat", "AICold", "AIElectric", "AIExplosive", "AIFalling", "SecurityBeacon",
    "AggressorIrritant", "OpenSecurityCrate", "LifeDrain", "Wrench", "AirBlast", "GathererSave",
    "SummonProtector", "SpringBoardTrap", "Scripted", "DesignerScripted"};
constexpr int kStimTypes = sizeof(kStimNames) / sizeof(kStimNames[0]);  // 38

// ---- State (game thread unless noted) ------------------------------------------------------------
// Tuning ([PvP] in coop.ini; !pvptune <key> <value> at runtime). Each victim uses its own values.
struct Tuning {
    float damageScale = 1.0f;    // DamageScale: multiplies every PvP hit (player weapons are tuned vs Splicers)
    bool directFallback = true;  // DirectFallback: write Health if the engine path still changed nothing
    float burnScale = 0.25f;     // BurnScale: burn dps = Burning stimulus amount (12/24/48) x this
    float burnSeconds = 4.f;     // BurnSeconds
    float burnTick = 0.5f;       // BurnTick: seconds between burn damage ticks
    float stunSeconds = 1.5f;    // StunSeconds: Electro Bolt stun at level 1 (x1.25 level 2, x1.5 level 3)
    float stunWindow = 10.f;     // StunWindow: repeats within this many seconds are diminished
    float stunDr2 = 0.5f;        // StunDR2: factor for the 2nd stun in the window
    float stunDr3 = 0.25f;       // StunDR3: factor for the 3rd; the 4th+ is immune until the window clears
    bool stunBlocksInput = true; // StunBlocksInput: PUSHINPUTCONTEXT NullInput while stunned/frozen
    float freezeSeconds = 2.f;   // FreezeSeconds (Winter Blast), same diminishing returns (own window)
    float knockSpeed = 900.f;    // KnockSpeed: AirBlast (Sonic Boom) push, uu/s
    float knockUp = 350.f;       // KnockUp: upward part of a push
    float trapLaunch = 1100.f;   // TrapLaunch: SpringBoardTrap (Cyclone Trap) upward launch, uu/s
};
Tuning g_tune;
bool g_loopback = true;           // hits on the fake test body (id 200, !puppettest) hit ourselves
constexpr uint8_t kFakePuppetId = 200;
bool g_pvp = false;               // effective setting (host: config/command; client: from host)
uint8_t g_serverId = kNoPlayer;   // as announced by the host
bool g_randomRespawn = false;
bool g_verbose = false;           // !pvplog: log every puppet hit seen
int g_inApply = 0;                // applying a received hit (never re-send)

struct Score {
    int kills = 0, deaths = 0;
};
std::map<uint8_t, Score> g_scores;  // host: authoritative; clients: last table from host

// Victim side: last PvP hit taken.
uint8_t g_lastAttacker = kNoPlayer;
DWORD g_lastHitTick = 0;
std::string g_lastWeapon;
constexpr DWORD kKillCreditMs = 10000;

// Death tracking of the local pawn.
void* g_trackedPawn = nullptr;
float g_prevHealth = 1.f;
bool g_deathPending = false;  // dead; PrepareToDie's station choice not handled yet
DWORD g_deathTick = 0;
bool g_deathWasPvp = false;

// Overlay data (render thread reads; guarded).
struct FeedEntry {
    std::string text;
    DWORD tick;
    bool involvesMe;
};
struct UiScore {
    std::string name;
    int kills, deaths;
    bool me;
};
std::mutex g_uiLock;
std::deque<FeedEntry> g_uiFeed;
std::vector<UiScore> g_uiScores;
bool g_uiPvp = false;
std::map<uint8_t, std::string> g_names;  // game thread: id -> display name

// ---- Safe memory helpers --------------------------------------------------------------------------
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

void* ObjProp(void* obj, const char* name) {
    const int off = obj ? FindPropertyOffset(obj, name) : -1;
    void* v = nullptr;
    return off >= 0 && Rd(U(obj) + off, v) ? v : nullptr;
}
float Health(void* pawn) {
    const int off = pawn ? FindPropertyOffset(pawn, "Health") : -1;
    float h = 0.f;
    return off >= 0 && Rd(U(pawn) + off, h) ? h : 0.f;
}
bool Finite(float f) { return std::isfinite(f) && fabsf(f) < 1e7f; }
bool Finite(const FVector& v) { return Finite(v.X) && Finite(v.Y) && Finite(v.Z); }

std::wstring Wide(const char* s) {
    std::wstring w;
    for (; *s; ++s) w += static_cast<wchar_t>(static_cast<unsigned char>(*s));
    return w;
}
void PutName(WireName& w, const FNameValue& n) {
    std::string t = NameEntryText(n);
    snprintf(w.text, sizeof(w.text), "%s", t.c_str());
    w.number = n.number;
}
FNameValue GetName(const WireName& w) {
    FNameValue n{};
    char t[sizeof(w.text) + 1] = {};
    memcpy(t, w.text, sizeof(w.text));
    if (!t[0] || _stricmp(t, "None") == 0 || !LookupName(Wide(t).c_str(), n)) return FNameValue{};
    n.number = w.number;
    return n;
}
std::string WeaponLabel(const char* setName) {
    std::string s = setName;
    const std::string suffix = "StimuliSet";
    if (s.size() > suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0)
        s.resize(s.size() - suffix.size());
    return s.empty() ? "?" : s;
}

// ---- UFunction parameter layouts (UStruct::Children +0x5C, UField::Next +0x44,
// UProperty::Offset +0x74, UFunction::ParmsSize +0xBA; re/engine_core.md) ------------------------
struct Params {
    int size = -1;
    std::map<std::string, int> off;
    int Off(const char* n, int width) const {
        auto it = off.find(n);
        return it != off.end() && it->second >= 0 && it->second + width <= size ? it->second : -1;
    }
};
const Params& ParamsOf(void* func) {
    static std::map<void*, Params> cache;
    auto it = cache.find(func);
    if (it != cache.end()) return it->second;
    Params p;
    uint16_t size = 0;
    if (func && Rd(U(func) + 0xBA, size)) {
        p.size = size;
        uintptr_t f = 0;
        Rd(U(func) + 0x5C, f);
        for (int guard = 0; f && guard < 64; ++guard) {
            int o = -1;
            if (Rd(f + 0x74, o)) p.off[ObjectName(reinterpret_cast<void*>(f))] = o;
            uintptr_t next = 0;
            if (!Rd(f + 0x44, next)) break;
            f = next;
        }
    }
    return cache[func] = p;
}

// ShockPawn.TakeDamage(DamageStimuli, CritChance, Damager, HitLocation, HitNormal, HitImpulseDirection,
//                      EffectEventName, DamageAttenuation, optional HitHighBone, HitLowBone, WasMeleeAttack)
struct TdLayout {
    bool ok = false;
    int size, stim, crit, damager, hitLoc, hitNormal, impulse, effect, atten, hiBone, loBone, melee;
};
TdLayout MakeTd(void* func) {
    const Params& p = ParamsOf(func);
    TdLayout l{};
    l.size = p.size;
    l.stim = p.Off("DamageStimuli", 4);
    l.crit = p.Off("CritChance", 4);
    l.damager = p.Off("Damager", 4);
    l.hitLoc = p.Off("HitLocation", 12);
    l.hitNormal = p.Off("HitNormal", 12);
    l.impulse = p.Off("HitImpulseDirection", 12);
    l.effect = p.Off("EffectEventName", 8);
    l.atten = p.Off("DamageAttenuation", 4);
    l.hiBone = p.Off("HitHighBone", 8);
    l.loBone = p.Off("HitLowBone", 8);
    l.melee = p.Off("WasMeleeAttack", 4);
    l.ok = l.size > 0 && l.stim >= 0 && l.crit >= 0 && l.damager >= 0 && l.hitLoc >= 0 && l.hitNormal >= 0 &&
           l.impulse >= 0 && l.effect >= 0 && l.atten >= 0;
    return l;
}
// ShockPawn.TakeSimpleDamage / TakeScriptedDamage(DamageType, DamageAmount, optional DamageChance, Damager)
struct SdLayout {
    bool ok = false;
    int size, type, amount, chance, damager;
};
SdLayout MakeSd(void* func) {
    const Params& p = ParamsOf(func);
    SdLayout l{};
    l.size = p.size;
    l.type = p.Off("DamageType", 1);
    l.amount = p.Off("DamageAmount", 4);
    l.chance = p.Off("DamageChance", 4);
    l.damager = p.Off("Damager", 4);
    l.ok = l.size > 0 && l.type >= 0 && l.amount >= 0 && l.chance >= 0 && l.damager >= 0;
    return l;
}

struct HookedFunc {
    HitKind kind;
    TdLayout td;
    SdLayout sd;
};
std::map<void*, HookedFunc> g_hooked;  // UFunction* -> layout

// ---- Attacker side --------------------------------------------------------------------------------
// True if `damager` is the local player or something it owns/instigated (weapon, projectile, ...).
bool IsLocalAttacker(void* damager, const LocalPlayer& lp) {
    void* x = damager;
    for (int depth = 0; x && depth < 4; ++depth) {
        if (x == lp.pawn || x == lp.controller) return true;
        if (!IsA(x, "Actor")) return false;
        void* inst = ObjProp(x, "Instigator");
        void* owner = ObjProp(x, "Owner");
        void* holder = IsA(x, "Holdable") ? ObjProp(x, "Holder") : nullptr;
        if (inst == lp.pawn || owner == lp.pawn || inst == lp.controller || owner == lp.controller ||
            (holder && holder == lp.pawn))
            return true;
        x = (inst && inst != x) ? inst : (owner && owner != x ? owner : nullptr);
    }
    return false;
}

// Reads the DamageStimuliSet object (StimuliSetName FName +0x68, Stimulus TArray +0x4C of
// {byte Type, float Amount, float Chance} = 12 bytes; offsets taken from reflection).
bool ReadStimuli(void* set, HitMsg& m) {
    if (!set || !IsA(set, "DamageStimuliSet")) return false;
    const int offName = FindPropertyOffset(set, "StimuliSetName");
    const int offArr = FindPropertyOffset(set, "Stimulus");
    if (offName < 0 || offArr < 0) return false;
    FNameValue n{};
    Rd(U(set) + offName, n);
    PutName(m.setName, n);
    uintptr_t data = 0;
    int32_t num = 0;
    if (!Rd(U(set) + offArr, data) || !Rd(U(set) + offArr + 4, num) || num < 0 || num > 64) return false;
    m.nStim = 0;
    for (int i = 0; i < num && m.nStim < kMaxStim; ++i) {
        uint8_t type = 0;
        float amount = 0.f, chance = 0.f;
        if (!Rd(data + i * 12, type) || !Rd(data + i * 12 + 4, amount) || !Rd(data + i * 12 + 8, chance)) return false;
        if (type >= kStimTypes || !Finite(amount) || !Finite(chance) || fabsf(amount) > 100000.f) return false;
        m.stim[m.nStim++] = WireStim{type, amount, chance};
    }
    return true;
}

int g_hitsSent = 0;
int g_hitsSentTo[256] = {};  // per victim (autocombat counts these as hits on a player's body)
int g_ignoredLogged = 0;
std::vector<HitMsg> g_loopbackHits;  // hits on the fake test body, applied to ourselves next frame
void ApplyHit(const HitMsg& m, bool test);
void NoteHitSeen(uint8_t attacker, uint8_t victim);
bool HitSeenRecently(uint8_t attacker, uint8_t victim, DWORD withinMs);

bool HasStim(const HitMsg& m, uint8_t type) {
    for (int i = 0; i < m.nStim; ++i)
        if (m.stim[i].type == type) return true;
    return false;
}

// Sends (or loops back) one captured hit.
void SendHit(HitMsg& m, void* damager) {
    ArenaNoteLocalAttack("hit a player");  // [arena hook] attacking ends spawn protection
    if (m.victim == kFakePuppetId) {
        if (!g_loopback) return;
        HitMsg l = m;
        l.attacker = kFakePuppetId;  // the fake body is the damager: direction indicator, kill credit
        l.victim = LocalPlayerId();
        g_loopbackHits.push_back(l);
        NoteHitSeen(l.attacker, l.victim);
    } else {
        SendMsg(kMsgHit, &m, sizeof(m), m.victim, true);
        if (IsHost()) NoteHitSeen(m.attacker, m.victim);
    }
    ++g_hitsSent;
    ++g_hitsSentTo[m.victim];
    if (g_verbose || g_hitsSent <= 20 || g_hitsSent % 50 == 0)
        Log("pvp: hit #%d -> player %d%s kind=%u set=%s nStim=%u amt=%.1f crit=%.2f atten=%.2f by %s (%s)", g_hitsSent,
            m.victim, m.victim == kFakePuppetId ? " (fake body: loopback)" : "", m.kind, m.setName.text, m.nStim,
            m.kind == kHitFull ? (m.nStim ? m.stim[0].amount : 0.f) : m.amount, m.crit, m.attenuation,
            ObjectName(damager).c_str(), damager ? ClassName(damager).c_str() : "-");
}

// ai.cpp TakeDamage detour observer: every hit on a puppet body, whatever the caller.
void* g_burnClearPuppet = nullptr;  // our hit set the AI burning state on this body: clear it after
bool OnPuppetHitObserved(const PuppetHit& h, bool before) {
    if (!before) {
        if (g_burnClearPuppet && g_burnClearPuppet == h.puppet) {
            // The body's own AI burn would tick damage credited to us and be re-forwarded. The
            // victim's status broadcast shows the burn on this body instead (instigator = itself).
            ScopedNoScriptHooks quiet;
            ++g_inApply;
            if (FindFunctionObject(h.puppet, L"ClearBurning")) CallFunction(h.puppet, L"ClearBurning");
            --g_inApply;
        }
        g_burnClearPuppet = nullptr;
        return false;
    }
    g_burnClearPuppet = nullptr;
    if (!g_pvp || g_inApply || !h.stimuli) return false;
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn) return false;
    if (!IsLocalAttacker(h.damager, lp)) {
        if (g_verbose || g_ignoredLogged < 10) {
            ++g_ignoredLogged;
            Log("pvp: body of player %u hit by %s (%s), not by us; ignored", h.playerId, ObjectName(h.damager).c_str(),
                h.damager ? ClassName(h.damager).c_str() : "-");
        }
        return false;
    }
    HitMsg m{};
    m.ver = kWireVersion;
    m.kind = kHitFull;
    m.victim = h.playerId;
    m.attacker = LocalPlayerId();
    if (!ReadStimuli(h.stimuli, m)) {
        Log("pvp: hit on player %u has an unreadable DamageStimuli %p; not sent", h.playerId, h.stimuli);
        return true;  // still ours: never forward it as an enemy hit
    }
    m.crit = h.crit;
    m.attenuation = h.atten;
    m.hitLoc = h.loc;
    m.hitNormal = h.nrm;
    m.impulse = h.imp;
    PutName(m.effect, h.effect);
    PutName(m.hiBone, h.hi);
    PutName(m.loBone, h.lo);
    m.melee = h.melee ? 1 : 0;
    if (!Finite(m.crit) || !Finite(m.attenuation) || !Finite(m.hitLoc) || !Finite(m.hitNormal) || !Finite(m.impulse)) {
        Log("pvp: hit on player %u has invalid numbers; not sent", h.playerId);
        return true;
    }
    if (m.nStim == 0) return true;
    if (ArenaPlayerProtected(h.playerId)) {  // [arena hook] the victim is under spawn protection
        ArenaNoteLocalAttack("hit a player");
        if (g_verbose || g_ignoredLogged < 10) {
            ++g_ignoredLogged;
            Log("pvp: hit on player %u not sent (spawn protection)", h.playerId);
        }
        return true;
    }
    if (HasStim(m, 4 /*Burning*/)) g_burnClearPuppet = h.puppet;
    SendHit(m, h.damager);
    return true;
}

// Script-hook callback for the three damage natives. Never blocks.
bool OnDamageCall(void* self, void* func, void* parms) {
    if (!g_pvp || g_inApply || !parms) return false;
    if (AiDamageHookActive()) return false;  // the TakeDamage detour observer sees (and sends) every hit
    const int victim = PuppetOwnerOf(self);
    if (victim < 0) return false;
    // [pvpmodes hook] teammates without friendly fire, countdown/results: no hit.
    if (!PvpModesAllowHit(LocalPlayerId(), static_cast<uint8_t>(victim))) return false;
    if (ArenaPlayerProtected(static_cast<uint8_t>(victim))) return false;  // [arena hook] spawn protection
    auto hf = g_hooked.find(func);
    if (hf == g_hooked.end()) return false;
    const uintptr_t p = U(parms);
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn) return false;

    HitMsg m{};
    m.ver = kWireVersion;
    m.kind = hf->second.kind;
    m.victim = static_cast<uint8_t>(victim);
    m.attacker = LocalPlayerId();
    void* damager = nullptr;
    if (m.kind == kHitFull) {
        const TdLayout& l = hf->second.td;
        void* stim = nullptr;
        Rd(p + l.damager, damager);
        Rd(p + l.stim, stim);
        if (!IsLocalAttacker(damager, lp)) {
            if (g_verbose || g_ignoredLogged < 10) {
                ++g_ignoredLogged;
                Log("pvp: puppet %d hit by %s (%s), not by us; ignored", victim, ObjectName(damager).c_str(),
                    damager ? ClassName(damager).c_str() : "-");
            }
            return false;
        }
        if (!ReadStimuli(stim, m)) {
            Log("pvp: hit on player %d has an unreadable DamageStimuli %p; not sent", victim, stim);
            return false;
        }
        FNameValue n{};
        Rd(p + l.crit, m.crit);
        Rd(p + l.atten, m.attenuation);
        Rd(p + l.hitLoc, m.hitLoc);
        Rd(p + l.hitNormal, m.hitNormal);
        Rd(p + l.impulse, m.impulse);
        if (Rd(p + l.effect, n)) PutName(m.effect, n);
        if (l.hiBone >= 0 && Rd(p + l.hiBone, n)) PutName(m.hiBone, n);
        if (l.loBone >= 0 && Rd(p + l.loBone, n)) PutName(m.loBone, n);
        uint32_t melee = 0;
        if (l.melee >= 0 && Rd(p + l.melee, melee)) m.melee = (melee & 1) ? 1 : 0;
        if (!Finite(m.crit) || !Finite(m.attenuation) || !Finite(m.hitLoc) || !Finite(m.hitNormal) ||
            !Finite(m.impulse)) {
            Log("pvp: hit on player %d has invalid numbers; not sent", victim);
            return false;
        }
    } else {
        const SdLayout& l = hf->second.sd;
        Rd(p + l.damager, damager);
        if (!IsLocalAttacker(damager, lp)) return false;
        Rd(p + l.type, m.simpleType);
        Rd(p + l.amount, m.amount);
        Rd(p + l.chance, m.chance);
        if (m.simpleType >= kStimTypes || !Finite(m.amount) || !Finite(m.chance) || fabsf(m.amount) > 100000.f) {
            Log("pvp: simple hit on player %d has invalid values; not sent", victim);
            return false;
        }
    }
    SendHit(m, damager);
    return false;
}

// Registers the damage natives found on `actor`'s class with the script hook.
void HookDamageFunctions(void* actor) {
    if (!actor || !ScriptHookInstalled()) return;
    static const struct {
        const wchar_t* name;
        HitKind kind;
    } kFuncs[] = {{L"TakeDamage", kHitFull}, {L"TakeSimpleDamage", kHitSimple}, {L"TakeScriptedDamage", kHitScripted}};
    for (auto& f : kFuncs) {
        void* func = FindFunctionObject(actor, f.name);
        if (!func || g_hooked.count(func)) continue;
        HookedFunc h{f.kind, {}, {}};
        bool ok;
        if (f.kind == kHitFull) {
            h.td = MakeTd(func);
            ok = h.td.ok;
            Log("pvp: %ls %p parms size=%#x stim=%d crit=%d damager=%d loc=%d normal=%d impulse=%d effect=%d "
                "atten=%d hi=%d lo=%d melee=%d -> %s",
                f.name, func, h.td.size, h.td.stim, h.td.crit, h.td.damager, h.td.hitLoc, h.td.hitNormal,
                h.td.impulse, h.td.effect, h.td.atten, h.td.hiBone, h.td.loBone, h.td.melee, ok ? "hooked" : "NOT hooked");
        } else {
            h.sd = MakeSd(func);
            ok = h.sd.ok;
            Log("pvp: %ls %p parms size=%#x type=%d amount=%d chance=%d damager=%d -> %s", f.name, func, h.sd.size,
                h.sd.type, h.sd.amount, h.sd.chance, h.sd.damager, ok ? "hooked" : "NOT hooked");
        }
        g_hooked[func] = h;  // remembered either way so a bad layout is only logged once
        if (ok) HookScriptFunction(func, &OnDamageCall);
    }
}

// ---- Victim side ----------------------------------------------------------------------------------
// Any DamageStimuliSet instance (needed as the ProcessEvent target for the static
// GetDamageStimuliSet): LevelInfo.DamageStimuliSetTemplateCache, which that function fills.
void* AnyStimuliSet(void* pawn) {
    void* level = ObjProp(pawn, "Level");
    const int off = level ? FindPropertyOffset(level, "DamageStimuliSetTemplateCache") : -1;
    uintptr_t data = 0;
    int32_t num = 0;
    if (off < 0 || !Rd(U(level) + off, data) || !Rd(U(level) + off + 4, num) || num <= 0 || num > 4096) return nullptr;
    for (int i = 0; i < num && i < 16; ++i) {
        void* s = nullptr;
        if (Rd(data + i * 4, s) && s && IsA(s, "DamageStimuliSet")) return s;
    }
    return nullptr;
}

// A private copy of the named stimuli set (TakeDamage edits the array it is given, so never pass
// the cached template itself).
void* MakeStimuli(void* pawn, const HitMsg& m, float& attenuation) {
    const FNameValue name = GetName(m.setName);
    if (!name.index) {
        Log("pvp: stimuli set '%s' unknown here", m.setName.text);
        return nullptr;
    }
    void* any = AnyStimuliSet(pawn);
    if (!any) {
        Log("pvp: no DamageStimuliSet instance to look up '%s'", m.setName.text);
        return nullptr;
    }
    void* getFn = FindFunctionObject(any, L"GetDamageStimuliSet");
    const Params& gp = ParamsOf(getFn);
    const int offN = gp.Off("DamageStimuliSetName", 8), offR = gp.Off("ReturnValue", 4);
    if (!getFn || offN < 0 || offR < 0 || gp.size > 64) {
        Log("pvp: GetDamageStimuliSet layout unexpected (size %d, name %d, ret %d)", gp.size, offN, offR);
        return nullptr;
    }
    uint8_t buf[64] = {};
    memcpy(buf + offN, &name, sizeof(name));
    if (!CallFunction(any, L"GetDamageStimuliSet", buf, sizeof(buf))) return nullptr;
    void* tmpl = nullptr;
    memcpy(&tmpl, buf + offR, sizeof(tmpl));
    if (!tmpl || !IsA(tmpl, "DamageStimuliSet")) {
        Log("pvp: GetDamageStimuliSet('%s') returned %p", m.setName.text, tmpl);
        return nullptr;
    }
    void* clone = nullptr;
    if (FunctionParmsSize(tmpl, L"Clone") != 4 || !CallFunction(tmpl, L"Clone", &clone, sizeof(clone)) || !clone ||
        !IsA(clone, "DamageStimuliSet")) {
        Log("pvp: Clone of '%s' failed (%p)", m.setName.text, clone);
        return nullptr;
    }
    // Make the copy carry the attacker's actual amounts (upgrades, ammo type...).
    const int offArr = FindPropertyOffset(clone, "Stimulus");
    uintptr_t data = 0;
    int32_t num = 0;
    if (offArr < 0 || !Rd(U(clone) + offArr, data) || !Rd(U(clone) + offArr + 4, num) || num < 0 || num > 64)
        return clone;
    bool same = num == m.nStim;
    float sumLocal = 0.f, sumSent = 0.f;
    for (int i = 0; i < num; ++i) {
        uint8_t t = 0;
        float a = 0.f;
        Rd(data + i * 12, t);
        Rd(data + i * 12 + 4, a);
        sumLocal += a;
        if (same && t != m.stim[i].type) same = false;
    }
    for (int i = 0; i < m.nStim; ++i) sumSent += m.stim[i].amount;
    if (same) {
        for (int i = 0; i < num; ++i) {
            Wr(data + i * 12 + 4, m.stim[i].amount);
            Wr(data + i * 12 + 8, m.stim[i].chance);
        }
    } else if (sumLocal > 0.01f && sumSent > 0.f) {
        float r = sumSent / sumLocal;
        attenuation *= r < 0.f ? 0.f : r > 20.f ? 20.f : r;
        Log("pvp: stimuli '%s' differ here (%d vs %u entries); scaling by %.2f", m.setName.text, num, m.nStim, r);
    }
    return clone;
}

bool ApplySimple(void* pawn, void* damager, const wchar_t* fn, uint8_t type, float amount, float chance) {
    void* func = FindFunctionObject(pawn, fn);
    const SdLayout l = MakeSd(func);
    if (!func || !l.ok || l.size > 64) return false;
    uint8_t buf[64] = {};
    buf[l.type] = type;
    memcpy(buf + l.amount, &amount, 4);
    memcpy(buf + l.chance, &chance, 4);
    memcpy(buf + l.damager, &damager, 4);
    return CallFunction(pawn, fn, buf, sizeof(buf));
}

// ---- Victim: status effects -----------------------------------------------------------------------
// Stimulus type ids (Engine.DamageStimuliSet.DamageStimulusType).
constexpr uint8_t kStShocked = 0, kStFrozen = 2, kStBurning = 4, kStHeat = 12, kStAirBlast = 32,
                  kStSpringBoard = 35;
bool IsAiDamageType(uint8_t t) { return t >= 18 && t <= 26; }
bool IsPlayerDamageType(uint8_t t) { return (t >= 8 && t <= 17) || t == 30 /*LifeDrain*/; }

// AI* (damage meant for AIs, what the player's weapons emit) -> the plain type the player's
// resistance set lets through. Dropped when the set already carries the plain type (e.g.
// FireStimuliSet has both AIHeat 6 and Heat 6) so nothing counts twice.
void RemapForPlayer(std::vector<AiStim>& v) {
    for (auto& s : v) {
        if (!IsAiDamageType(s.type)) continue;
        const uint8_t plain = static_cast<uint8_t>(s.type - 10);
        bool has = false;
        for (auto& o : v)
            if (&o != &s && o.type == plain && o.amount > 0.f) has = true;
        if (has) s.amount = 0.f;
        else s.type = plain;
    }
}

// Diminishing returns over a rolling window: full, then StunDR2, then StunDR3, then immune.
struct DimReturns {
    std::deque<DWORD> starts;
    float Factor(DWORD now) {
        const DWORD win = static_cast<DWORD>(g_tune.stunWindow * 1000.f);
        while (!starts.empty() && now - starts.front() > win) starts.pop_front();
        switch (starts.size()) {
            case 0: return 1.f;
            case 1: return g_tune.stunDr2;
            case 2: return g_tune.stunDr3;
            default: return 0.f;
        }
    }
};
DimReturns g_stunDr, g_freezeDr;

// Movement/input lock (stun, freeze). Pawn.GroundSpeed/JumpZ are zeroed and restored (only if
// still ours); optionally the game's own NullInput context is pushed, as the death sequence does
// (ShockPlayer.PrepareToResurrect pops it). Pushed and popped exactly once per lock.
struct InputLock {
    bool on = false;
    DWORD until = 0;
    void* pawn = nullptr;
    float ground = 0.f, jump = 0.f;
    bool pushed = false;
    uint8_t kind = kStatusNone;
} g_lock;

void* g_stateFn = nullptr;
float ReadF(void* o, const char* prop, float def) {
    const int off = o ? FindPropertyOffset(o, prop) : -1;
    float v = def;
    return off >= 0 && Rd(U(o) + off, v) ? v : def;
}
void WriteF(void* o, const char* prop, float v) {
    const int off = o ? FindPropertyOffset(o, prop) : -1;
    if (off >= 0) Wr(U(o) + off, v);
}

void ReleaseLock(const char* why) {
    if (!g_lock.on) return;
    if (g_lock.pawn && ReadLocalPlayer().pawn == g_lock.pawn) {
        if (ReadF(g_lock.pawn, "GroundSpeed", -1.f) == 0.f) WriteF(g_lock.pawn, "GroundSpeed", g_lock.ground);
        if (ReadF(g_lock.pawn, "JumpZ", -1.f) == 0.f) WriteF(g_lock.pawn, "JumpZ", g_lock.jump);
    }
    if (g_lock.pushed) ExecConsole(L"POPINPUTCONTEXT NullInput");
    Log("pvp: %s ended (%s)", g_lock.kind == kStatusFreeze ? "freeze" : "stun", why);
    g_lock = InputLock{};
}

void StartLock(void* pawn, float seconds, uint8_t kind) {
    const DWORD now = GetTickCount();
    const DWORD until = now + static_cast<DWORD>(seconds * 1000.f);
    if (g_lock.on) {  // never stacks: extend only
        if (static_cast<int32_t>(until - g_lock.until) > 0) g_lock.until = until;
        g_lock.kind = kind;
        return;
    }
    g_lock.on = true;
    g_lock.until = until;
    g_lock.pawn = pawn;
    g_lock.kind = kind;
    g_lock.ground = ReadF(pawn, "GroundSpeed", 0.f);
    g_lock.jump = ReadF(pawn, "JumpZ", 0.f);
    WriteF(pawn, "GroundSpeed", 0.f);
    WriteF(pawn, "JumpZ", 0.f);
    const int offVel = FindPropertyOffset(pawn, "Velocity");
    if (offVel >= 0) {
        FVector v{};
        if (Rd(U(pawn) + offVel, v)) Wr(U(pawn) + offVel, FVector{0.f, 0.f, v.Z});
    }
    if (g_tune.stunBlocksInput) g_lock.pushed = ExecConsole(L"PUSHINPUTCONTEXT NullInput");
}

// Camera shake on the local controller (PlayerController.ShakeView), for the stun.
void Shake(float seconds, float strength) {
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.controller) return;
    void* fn = FindFunctionObject(lp.controller, L"ShakeView");
    const Params& p = ParamsOf(fn);
    const int t = p.Off("shaketime", 4), rm = p.Off("RollMag", 4), om = p.Off("OffsetMag", 12),
              rr = p.Off("RollRate", 4), orr = p.Off("OffsetRate", 12), ot = p.Off("OffsetTime", 4);
    if (!fn || p.size <= 0 || p.size > 128 || t < 0 || rm < 0 || om < 0 || rr < 0 || orr < 0 || ot < 0) return;
    uint8_t buf[128] = {};
    const float roll = 300.f * strength, rollRate = 12000.f;
    const FVector mag{6.f * strength, 6.f * strength, 6.f * strength}, rate{1500.f, 1500.f, 1500.f};
    memcpy(buf + t, &seconds, 4);
    memcpy(buf + rm, &roll, 4);
    memcpy(buf + om, &mag, 12);
    memcpy(buf + rr, &rollRate, 4);
    memcpy(buf + orr, &rate, 12);
    memcpy(buf + ot, &seconds, 4);
    CallFunction(lp.controller, L"ShakeView", buf, p.size);
}

struct Burn {
    bool on = false;
    DWORD until = 0;
    float dps = 0.f;
    float tickIn = 0.f;
    uint8_t attacker = kNoPlayer;
} g_burn;

void BroadcastStatus(uint8_t attacker, uint8_t kind, float seconds, float strength) {
    StatusMsg s{kWireVersion, LocalPlayerId(), attacker, kind, seconds, strength};
    SendMsg(kMsgStatus, &s, sizeof(s), kToAll, true);
}

void ApplyStun(void* pawn, uint8_t attacker, float level, uint8_t kind) {
    DimReturns& dr = kind == kStatusFreeze ? g_freezeDr : g_stunDr;
    const DWORD now = GetTickCount();
    const float f = dr.Factor(now);
    const char* what = kind == kStatusFreeze ? "freeze" : "stun";
    if (f <= 0.f) {
        Log("pvp: %s from player %u resisted (diminishing returns: immune)", what, attacker);
        return;
    }
    float base = kind == kStatusFreeze ? g_tune.freezeSeconds : g_tune.stunSeconds;
    if (kind == kStatusShock) base *= level >= 4.f ? 1.5f : level >= 2.f ? 1.25f : 1.f;  // Electro Bolt 1/2/3
    const float secs = base * f;
    dr.starts.push_back(now);
    StartLock(pawn, secs, kind);
    if (kind == kStatusShock) Shake(secs, f);
    BroadcastStatus(attacker, kind, secs, f);
    Log("pvp: %s by player %u: %.2f s (factor %.2f, level %.0f)%s", what, attacker, secs, f, level,
        g_lock.pushed ? " input blocked" : "");
}

void ApplyBurn(uint8_t attacker, float stimAmount) {
    const float dps = stimAmount * g_tune.burnScale;
    if (dps <= 0.f) return;
    const DWORD now = GetTickCount();
    const bool fresh = !g_burn.on;
    if (fresh) g_burn.tickIn = g_tune.burnTick;
    g_burn.on = true;
    g_burn.until = now + static_cast<DWORD>(g_tune.burnSeconds * 1000.f);  // refresh, never stacks
    if (dps > g_burn.dps || g_burn.attacker != attacker) g_burn.dps = dps;
    g_burn.attacker = attacker;
    // Flame weapons hit many times a second: refresh the body visual at most once a second.
    static DWORD lastSent = 0;
    if (fresh || now - lastSent >= 1000) {
        lastSent = now;
        BroadcastStatus(attacker, kStatusBurn, g_tune.burnSeconds, g_burn.dps);
        Log("pvp: burning (player %u): %.1f dps for %.1f s%s", attacker, g_burn.dps, g_tune.burnSeconds,
            fresh ? "" : " (refreshed)");
    }
}

FVector PawnLoc(void* a) {
    FVector v{};
    Rd(U(a) + 0x1D8, v);  // Actor.Location
    return v;
}

void ApplyKnock(void* pawn, uint8_t attacker, const FVector& impulse, bool trap) {
    FVector dir = impulse;
    float len = sqrtf(dir.X * dir.X + dir.Y * dir.Y);
    if (len < 0.01f) {  // no impulse: away from the attacker's body
        void* body = PuppetActor(attacker);
        if (body) {
            const FVector a = PawnLoc(body), b = PawnLoc(pawn);
            dir = FVector{b.X - a.X, b.Y - a.Y, 0.f};
            len = sqrtf(dir.X * dir.X + dir.Y * dir.Y);
        }
    }
    FVector v{0.f, 0.f, trap ? g_tune.trapLaunch : g_tune.knockUp};
    if (len > 0.01f && !trap) {
        v.X = dir.X / len * g_tune.knockSpeed;
        v.Y = dir.Y / len * g_tune.knockSpeed;
    }
    const bool ok = FunctionParmsSize(pawn, L"AddVelocity") == 12 && CallFunction(pawn, L"AddVelocity", &v, sizeof(v));
    BroadcastStatus(attacker, kStatusKnock, 0.5f, trap ? g_tune.trapLaunch : g_tune.knockSpeed);
    Log("pvp: knocked %s by player %u: velocity (%.0f, %.0f, %.0f) -> %d", trap ? "up (trap)" : "back", attacker, v.X,
        v.Y, v.Z, ok);
}

// Status stimuli of a hit (amounts as sent, before remapping).
void ApplyStatuses(void* pawn, const HitMsg& m, const std::vector<AiStim>& raw) {
    for (const AiStim& s : raw) {
        if (s.chance <= 0.f && s.type != kStAirBlast && s.type != kStSpringBoard) continue;
        switch (s.type) {
            case kStShocked: if (s.amount > 0.f) ApplyStun(pawn, m.attacker, s.amount, kStatusShock); break;
            case kStFrozen: if (s.amount > 0.f) ApplyStun(pawn, m.attacker, s.amount, kStatusFreeze); break;
            case kStBurning: ApplyBurn(m.attacker, s.amount); break;
            case kStAirBlast: ApplyKnock(pawn, m.attacker, m.impulse, false); break;
            case kStSpringBoard: ApplyKnock(pawn, m.attacker, m.impulse, true); break;
            default: break;
        }
    }
}

// Stimuli to apply as damage: statuses removed (handled above), AI* remapped, scaled amounts kept
// as sent (DamageAttenuation carries the PvP scale).
std::vector<AiStim> DamageStims(const std::vector<AiStim>& raw) {
    std::vector<AiStim> v;
    for (const AiStim& s : raw) {
        if (s.type == kStShocked || s.type == 1 || s.type == kStFrozen || s.type == 3 || s.type == kStBurning ||
            s.type == kStAirBlast || s.type == kStSpringBoard)
            continue;
        v.push_back(s);
    }
    RemapForPlayer(v);
    return v;
}
float DamageSum(const std::vector<AiStim>& v) {
    float d = 0.f;
    for (const AiStim& s : v)
        if (IsPlayerDamageType(s.type) && s.amount > 0.f && s.chance > 0.f) d += s.amount;
    return d;
}

// Damage through the original TakeDamage (ai.cpp trampoline): full player reactions and death.
bool ApplyEngineDamage(void* pawn, void* damager, const HitMsg& m, const char* setName,
                       const std::vector<AiStim>& stims, float atten) {
    if (stims.empty()) return false;
    const FNameValue effect = GetName(m.effect), hi = GetName(m.hiBone), lo = GetName(m.loBone);
    if (AiApplyStimuli(pawn, setName, stims.data(), static_cast<int>(stims.size()), m.crit, damager, m.hitLoc,
                       m.hitNormal, m.impulse, effect, atten, hi, lo, m.melee != 0))
        return true;
    // ai.cpp helpers unavailable: simple damage per stimulus (same choke point, no hit info).
    bool ok = false;
    for (const AiStim& s : stims)
        if (s.amount > 0.f) ok |= ApplySimple(pawn, damager, L"TakeSimpleDamage", s.type, s.amount * atten, s.chance);
    return ok;
}

// Last resort when the engine path changed nothing although damage was expected.
void DirectDamage(void* pawn, void* damager, float before, float dmg) {
    if (before - dmg <= 0.f) {  // lethal: go through the engine so death/respawn run normally
        ApplySimple(pawn, damager, L"TakeSimpleDamage", 8, 100000.f, 1.f);
        if (Health(pawn) > 0.f) {
            const int off = FindPropertyOffset(pawn, "Health");
            if (off >= 0) Wr(U(pawn) + off, 0.f);
            // OnKilled params: Stimuli 0, TotalDamage 4, Damager 8, HitLocation 12, HitNormal 24,
            // Impulse 36, EffectEventName 48 (FName), bIsCriticalHit 56, Hi 60, Lo 68.
            uint8_t kb[128] = {};
            void* anyStim = AnyStimuliSet(pawn);
            memcpy(kb + 0, &anyStim, 4);
            memcpy(kb + 4, &dmg, 4);
            memcpy(kb + 8, &damager, 4);
            const bool fired = FindFunctionObject(pawn, L"OnKilled") && CallFunction(pawn, L"OnKilled", kb, sizeof(kb));
            Log("pvp: forced death: OnKilled fired=%d (stim %p)", fired, anyStim);
        }
    } else {
        const int off = FindPropertyOffset(pawn, "Health");
        if (off >= 0) Wr(U(pawn) + off, before - dmg);
    }
}

void NoteAttacker(uint8_t attacker, const std::string& weapon) {
    g_lastAttacker = attacker;
    g_lastHitTick = GetTickCount();
    g_lastWeapon = weapon;
}

void ApplyHit(const HitMsg& m, bool test) {
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn) return;
    const float before = Health(lp.pawn);
    if (before <= 0.f) return;  // already dead
    if (ServerModeActive()) return;
    void* damager = PuppetActor(m.attacker);  // the attacker's body here (HUD direction, reactions)
    std::vector<AiStim> raw;
    const char* setName = "DefaultStimuliSet";
    float atten = 1.f;
    if (m.kind == kHitFull) {
        for (int i = 0; i < m.nStim; ++i) raw.push_back(AiStim{m.stim[i].type, {}, m.stim[i].amount, m.stim[i].chance});
        setName = m.setName.text[0] ? m.setName.text : "DefaultStimuliSet";
        atten = m.attenuation > 0.f ? m.attenuation : 1.f;
    } else {
        raw.push_back(AiStim{m.simpleType, {}, m.amount, m.chance > 0.f ? m.chance : 1.f});
        setName = m.kind == kHitScripted ? "DefaultStimuliSet" : "DefaultStimuliSet";
    }
    const std::vector<AiStim> dmgStims = DamageStims(raw);
    float expected = DamageSum(dmgStims) * atten * g_tune.damageScale;
    // FFA/TDM damage table (user 2026-12-22): the same number a bot would take from this hit. The engine runs on a
    // raised health (reactions, effects), then Health = before - table.
    bool table = false, head = false;
    std::string basis;
    if (PvpModesDamageTableOn() && !raw.empty()) {
        std::vector<unsigned char> ty;
        std::vector<float> am, ch;
        for (const AiStim& s : raw) ty.push_back(s.type), am.push_back(s.amount), ch.push_back(s.chance);
        const float d = PvpModesTableDamage(setName, ty.data(), am.data(), ch.data(), static_cast<int>(ty.size()),
                                            m.hiBone.text, m.loBone.text, false /* pvp hits are always from players */, &head, &basis) *
                        atten * g_tune.damageScale;
        if (d > 0.f) {
            table = true;
            expected = d;
            const int off = FindPropertyOffset(lp.pawn, "Health");
            if (off >= 0) Wr(U(lp.pawn) + off, before + 100000.f);
        }
    }
    bool ok = false;
    const char* path = "none";
    {
        ScopedNoScriptHooks quiet;  // other modules must not treat this as a local AI/world hit
        ++g_inApply;
        if (table) {
            if (!dmgStims.empty()) ApplyEngineDamage(lp.pawn, damager, m, setName, dmgStims, atten * g_tune.damageScale);
            const int off = FindPropertyOffset(lp.pawn, "Health");
            if (off >= 0) Wr(U(lp.pawn) + off, before);
            DirectDamage(lp.pawn, damager, before, expected);
            ok = true;
            path = head ? "damage table, HEADSHOT" : "damage table";
        } else if (!dmgStims.empty()) {
            ok = ApplyEngineDamage(lp.pawn, damager, m, setName, dmgStims, atten * g_tune.damageScale);
            path = AiDamageHookActive() ? "TakeDamage (remapped)" : "TakeSimpleDamage";
            if (expected > 0.f && Health(lp.pawn) >= before && Health(lp.pawn) > 0.f && g_tune.directFallback) {
                path = "direct (engine dealt nothing)";
                DirectDamage(lp.pawn, damager, before, expected);
                ok = true;
            }
        }
        if (Health(lp.pawn) > 0.f) ApplyStatuses(lp.pawn, m, raw);
        --g_inApply;
    }
    const float after = Health(lp.pawn);
    std::string stimText;
    for (const AiStim& s : dmgStims) {
        char b[32];
        snprintf(b, sizeof(b), " %s:%.0f", kStimNames[s.type < kStimTypes ? s.type : 0], s.amount);
        stimText += b;
    }
    Log("pvp: %shit from player %u (%s, body %p) via %s [%s ] x%.2f: health %.1f -> %.1f%s%s%s", test ? "TEST " : "",
        m.attacker, m.kind == kHitFull ? m.setName.text : kStimNames[m.simpleType < kStimTypes ? m.simpleType : 0],
        damager, path, stimText.c_str(), atten * g_tune.damageScale, before, after, table ? " | table " : "",
        table ? basis.c_str() : "", table ? (std::string(", bone ") + m.hiBone.text).c_str() : "");
    if (!test || m.attacker != kNoPlayer) {
        if (ok || after < before || !raw.empty())
            NoteAttacker(m.attacker, m.kind == kHitFull ? WeaponLabel(m.setName.text)
                                                        : std::string(kStimNames[m.simpleType < kStimTypes ? m.simpleType : 0]));
    }
}

// Burn ticks and lock expiry (per frame).
void UpdateVictimStatus(const LocalPlayer& lp, float dt) {
    const DWORD now = GetTickCount();
    const bool alive = lp.pawn && Health(lp.pawn) > 0.f;
    if (g_lock.on && (!alive || lp.pawn != g_lock.pawn || static_cast<int32_t>(now - g_lock.until) >= 0))
        ReleaseLock(!alive ? "died" : lp.pawn != g_lock.pawn ? "pawn changed" : "timeout");
    if (!g_burn.on) return;
    if (!alive || static_cast<int32_t>(now - g_burn.until) >= 0) {
        Log("pvp: burning ended (%s)", alive ? "timeout" : "died");
        if (alive) BroadcastStatus(g_burn.attacker, kStatusBurn, 0.f, 0.f);
        g_burn = Burn{};
        return;
    }
    g_burn.tickIn -= dt;
    if (g_burn.tickIn > 0.f) return;
    g_burn.tickIn += g_tune.burnTick;
    if (g_burn.tickIn < 0.f) g_burn.tickIn = g_tune.burnTick;
    const float before = Health(lp.pawn);
    const AiStim heat{kStHeat, {}, g_burn.dps * g_tune.burnTick, 1.f};
    void* damager = PuppetActor(g_burn.attacker);
    const FVector at = PawnLoc(lp.pawn);
    {
        ScopedNoScriptHooks quiet;
        ModDamageScope scope("a burn tick mirrored from another copy");
        ++g_inApply;
        bool ok = AiApplyStimuli(lp.pawn, "FireStimuliSet", &heat, 1, 0.f, damager, at, FVector{0.f, 0.f, 1.f},
                                 FVector{0.f, 0.f, 0.f}, FNameValue{}, 1.f, FNameValue{}, FNameValue{}, false);
        if (!ok) ok = ApplySimple(lp.pawn, damager, L"TakeSimpleDamage", kStHeat, heat.amount, 1.f);
        if (Health(lp.pawn) >= before && g_tune.directFallback) DirectDamage(lp.pawn, damager, before, heat.amount);
        --g_inApply;
    }
    NoteAttacker(g_burn.attacker, "Incinerate");
    if (g_verbose) Log("pvp: burn tick %.1f: health %.1f -> %.1f", heat.amount, before, Health(lp.pawn));
}

// ---- Status visuals on bodies (every copy) ----------------------------------------------------------
struct BodyFx {
    DWORD until[5] = {};  // by StatusKind; 0 = off
};
std::map<uint8_t, BodyFx> g_bodyFx;

// ShockPawn.SetBurning/SetShocked/SetFrozen(optional float Effectiveness, optional Actor StateInstigator)
bool CallSetState(void* body, const wchar_t* fn, float eff) {
    void* f = FindFunctionObject(body, fn);
    const Params& p = ParamsOf(f);
    const int oe = p.Off("Effectiveness", 4), oi = p.Off("StateInstigator", 4);
    if (!f || p.size <= 0 || p.size > 32 || oe < 0) return false;
    uint8_t buf[32] = {};
    memcpy(buf + oe, &eff, 4);
    if (oi >= 0) memcpy(buf + oi, &body, 4);  // instigator = the body itself: its own ticks never count as ours
    return CallFunction(body, fn, buf, p.size);
}

const wchar_t* SetFnOf(uint8_t kind) {
    return kind == kStatusBurn ? L"SetBurning" : kind == kStatusShock ? L"SetShocked" : kind == kStatusFreeze ? L"SetFrozen" : nullptr;
}
const wchar_t* ClearFnOf(uint8_t kind) {
    return kind == kStatusBurn ? L"ClearBurning" : kind == kStatusShock ? L"ClearShocked" : kind == kStatusFreeze ? L"ClearFrozen" : nullptr;
}

void ShowBodyStatus(uint8_t id, uint8_t kind, float seconds) {
    void* body = PuppetActor(id);
    const wchar_t* setFn = SetFnOf(kind);
    if (!body || !setFn) return;
    ScopedNoScriptHooks quiet;
    ++g_inApply;
    bool ok;
    if (seconds <= 0.f) {
        ok = CallFunction(body, ClearFnOf(kind));
        g_bodyFx[id].until[kind] = 0;
    } else {
        ok = CallSetState(body, setFn, 1.f);
        g_bodyFx[id].until[kind] = GetTickCount() + static_cast<DWORD>(seconds * 1000.f) + 1;
    }
    --g_inApply;
    Log("pvp: body of player %u: %ls %.1f s -> %d", id, seconds <= 0.f ? ClearFnOf(kind) : setFn, seconds, ok);
}

void UpdateBodyFx() {
    const DWORD now = GetTickCount();
    for (auto& kv : g_bodyFx) {
        for (uint8_t k = kStatusShock; k <= kStatusFreeze; ++k) {
            DWORD& u = kv.second.until[k];
            if (!u || static_cast<int32_t>(now - u) < 0) continue;
            u = 0;
            if (void* body = PuppetActor(kv.first)) {
                ScopedNoScriptHooks quiet;
                ++g_inApply;
                CallFunction(body, ClearFnOf(k));
                --g_inApply;
            }
        }
    }
}

void OnStatusMsg(uint8_t from, const uint8_t* data, size_t len) {
    if (len < sizeof(StatusMsg)) return;
    StatusMsg s;
    memcpy(&s, data, sizeof(s));
    if (s.ver != kWireVersion || s.victim != from || !Finite(s.seconds) || s.seconds > 60.f) return;
    if (s.kind == kStatusKnock) return;  // the body follows the victim's real movement
    ShowBodyStatus(from, s.kind, s.seconds);
}

// ---- Scores, kill feed ----------------------------------------------------------------------------
std::string NameOf(uint8_t id) {
    if (const char* bot = PvpModesBotName(id)) return bot;
    auto it = g_names.find(id);
    if (it != g_names.end()) return it->second;
    return id == kNoPlayer ? std::string("?") : "Player " + std::to_string(id);
}

void RefreshUiScores() {
    std::vector<UiScore> v;
    const uint8_t me = LocalPlayerId();
    for (auto& kv : g_scores) {
        if (kv.first == g_serverId) continue;
        v.push_back(UiScore{NameOf(kv.first), kv.second.kills, kv.second.deaths, kv.first == me});
    }
    std::lock_guard<std::mutex> lk(g_uiLock);
    g_uiScores = v;
    g_uiPvp = g_pvp;
}

void BroadcastScores() {
    ScoresMsg s{};
    s.ver = kWireVersion;
    for (auto& kv : g_scores) {
        if (s.n >= kMaxScores) break;
        s.e[s.n++] = ScoreEntry{kv.first, static_cast<int16_t>(kv.second.kills), static_cast<int16_t>(kv.second.deaths)};
    }
    SendMsg(kMsgScores, &s, 2 + s.n * sizeof(ScoreEntry), kToAll, true);
}

// relay: a bot kill line the host sent (feed only). Bots (pvpmodes.cpp): on the host a player death
// without a PvP killer is credited to the nearest bot; every kill with a bot in it is relayed to all
// (message 82, reserved = 1), and clients skip their own "X died" line while bots are in play.
void OnKill(uint8_t victim, uint8_t killer, const char* weapon, bool relay = false) {
    if (IsHost() && killer == kNoPlayer && !PvpModesBotName(victim)) {
        const uint8_t bot = PvpModesBotKiller(victim);
        if (bot != kNoPlayer) {
            killer = bot;
            weapon = "Splicer";
        }
    }
    // Kill credit on the host: only for a killer the host saw hit that victim in the last 15 s (its own record of the
    // hits it sent, applied or relayed), not for any name a death message gives.
    if (IsHost() && killer != kNoPlayer && killer != victim && !PvpModesBotName(killer) && !PvpModesBotName(victim) &&
        !HitSeenRecently(killer, victim, 15000)) {
        static RejectLog rejects;
        uint32_t n = 0;
        if (rejects.Note(victim, GetTickCount(), n))
            Log("pvp: no kill credit for player %u on player %u (%u claim(s); no hit seen)", killer, victim, n);
        killer = kNoPlayer;
    }
    const bool botKill = PvpModesBotName(victim) || (killer != kNoPlayer && PvpModesBotName(killer));
    std::string text;
    const bool pvpKill = killer != kNoPlayer && killer != victim;
    if (pvpKill)
        text = NameOf(killer) + "  [" + weapon + "]  " + NameOf(victim);
    else
        text = NameOf(victim) + " died";
    Log("pvp: kill feed: %s", text.c_str());
    if (IsHost()) {
        g_scores[victim].deaths++;
        if (pvpKill) g_scores[killer].kills++;
        BroadcastScores();
        PvpModesOnKill(victim, killer);  // [pvpmodes hook] match scores, kill limit
        if (botKill && IsNetActive()) {
            KillMsg k{};
            k.ver = kWireVersion;
            k.victim = victim;
            k.killer = killer;
            k.reserved = 1;
            snprintf(k.weapon, sizeof(k.weapon), "%s", weapon ? weapon : "");
            SendMsg(kMsgKill, &k, sizeof(k), kToAll, true);
        }
    }
    const uint8_t me = LocalPlayerId();
    if (!IsHost() && !relay && killer == kNoPlayer && PvpModesBotsInPlay()) {
        RefreshUiScores();  // the host relays who killed this player
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_uiLock);
        g_uiFeed.push_back(FeedEntry{text, GetTickCount(), victim == me || killer == me});
        while (g_uiFeed.size() > 8) g_uiFeed.pop_front();
    }
    RefreshUiScores();
}

// ---- Respawn: swap the Vita-Chamber that PrepareToDie picked (re/m7_session.md section 4) ---------
struct Station {
    void* actor;
    bool active;
};
std::vector<Station> ListStations(const FVector& from) {
    std::vector<Station> out;
    for (auto& [d, a] : FindNearestActors("BaseResurrectionStation", from, 64)) {
        // GetClosestStation (0x2068A0) accepts (dword @ +0x4E4) & 3 == 3 (bIsActivated, bIsAvailable).
        bool active = true;
        const int off = FindPropertyOffset(a, "bIsActivated");
        uint32_t bits = 0;
        if (off == 0x4E4 && Rd(U(a) + off, bits)) active = (bits & 3) == 3;
        out.push_back(Station{a, active});
    }
    return out;
}

bool StationStart(void* station, FVector& origin, FRotator& rot) {
    // GetPlayerStartCoords() returns Coords {Origin, XAxis, YAxis, ZAxis} (0x30 bytes).
    if (FunctionParmsSize(station, L"GetPlayerStartCoords") != 0x30) return false;
    FVector c[4] = {};
    if (!CallFunction(station, L"GetPlayerStartCoords", c, sizeof(c)) || !Finite(c[0]) || !Finite(c[1])) return false;
    origin = c[0];
    constexpr float kR2U = 32768.f / 3.14159265f;
    rot = FRotator{static_cast<int32_t>(atan2f(c[1].Z, sqrtf(c[1].X * c[1].X + c[1].Y * c[1].Y)) * kR2U) & 0xFFFF,
                   static_cast<int32_t>(atan2f(c[1].Y, c[1].X) * kR2U) & 0xFFFF, 0};
    return !(origin.X == 0.f && origin.Y == 0.f && origin.Z == 0.f);
}

// Called while the local player is dead: points the vanilla resurrection at another station.
// Returns true once handled (or nothing to do).
bool HandleDeathStation(void* pawn, bool randomize) {
    const int offSt = FindPropertyOffset(pawn, "ClosestResurrectionStation");
    const int offLoc = FindPropertyOffset(pawn, "TeleportBeaconLocation");
    const int offRot = FindPropertyOffset(pawn, "TeleportBeaconRotation");
    if (offSt < 0 || offLoc < 0 || offRot < 0) {
        Log("pvp: respawn fields not found (%d %d %d)", offSt, offLoc, offRot);
        return true;
    }
    void* chosen = nullptr;
    Rd(U(pawn) + offSt, chosen);
    LocalPlayer lp = ReadLocalPlayer();
    auto stations = ListStations(lp.location);
    std::vector<void*> pool;
    for (auto& s : stations)
        if (s.active && s.actor != chosen) pool.push_back(s.actor);
    if (!chosen && pool.empty())  // no usable Vita-Chamber: any station beats "open entry"
        for (auto& s : stations) pool.push_back(s.actor);
    if (chosen && !randomize) return true;
    if (pool.empty()) {
        Log("pvp: respawn: no other Vita-Chamber (%u stations, chosen %p)", static_cast<unsigned>(stations.size()),
            chosen);
        return true;
    }
    void* pick = pool[static_cast<size_t>(rand()) % pool.size()];
    FVector origin{};
    FRotator rot{};
    if (!StationStart(pick, origin, rot)) {
        Log("pvp: respawn: GetPlayerStartCoords failed on %s", ObjectPath(pick).c_str());
        return true;
    }
    Wr(U(pawn) + offSt, pick);
    Wr(U(pawn) + offLoc, origin);
    Wr(U(pawn) + offRot, rot);
    Log("pvp: respawn: Vita-Chamber %s -> %s at (%.0f, %.0f, %.0f)", chosen ? ObjectPath(chosen).c_str() : "None",
        ObjectPath(pick).c_str(), origin.X, origin.Y, origin.Z);
    return true;
}

// 2026-12-25 user decision (co-op, BS1): a dead client revives at the Vita-Chamber nearest the living HOST, not
// at the game's pick (on 5-Hephaestus that was the level's first chamber, 12,000-20,000 uu from the host). No host
// alive in this map, or no chamber: the game's own rule. Waits up to 3 s for PrepareToDie's pick, then swaps it.
static float DistToActor(void* a, const FVector& v) {
    const int off = a ? FindPropertyOffset(a, "Location") : -1;
    FVector l{};
    if (off < 0 || !Rd(U(a) + off, l)) return -1.f;
    const float dx = l.X - v.X, dy = l.Y - v.Y, dz = l.Z - v.Z;
    return sqrtf(dx * dx + dy * dy + dz * dz);
}
bool HandleCoopDeathStation(void* pawn) {
    if (IsHost()) return true;  // the host itself keeps the game's rule
    const int offSt = FindPropertyOffset(pawn, "ClosestResurrectionStation");
    const int offLoc = FindPropertyOffset(pawn, "TeleportBeaconLocation");
    const int offRot = FindPropertyOffset(pawn, "TeleportBeaconRotation");
    if (offSt < 0 || offLoc < 0 || offRot < 0) {
        Log("coop respawn: respawn fields not found (%d %d %d): game's Vita-Chamber", offSt, offLoc, offRot);
        return true;
    }
    void* chosen = nullptr;
    Rd(U(pawn) + offSt, chosen);
    if (!chosen && GetTickCount() - g_deathTick < 3000) return false;
    const std::string map = CurrentMapName();
    const PlayerState* host = nullptr;
    auto remotes = RemotePlayers();
    for (auto& r : remotes)
        if (r.id == 0 && r.ageMs < 3000 && !(r.flags & kPlayerDead) && _stricmp(r.map.c_str(), map.c_str()) == 0) host = &r;
    if (!host) {
        Log("coop respawn: no living host in %s: game's Vita-Chamber %s", map.c_str(), chosen ? ObjectPath(chosen).c_str() : "None");
        return true;
    }
    auto stations = ListStations(host->location);  // nearest to the host first
    if (stations.empty()) {
        Log("coop respawn: no Vita-Chamber in %s: game's rule", map.c_str());
        return true;
    }
    void* pick = nullptr;
    for (auto& st : stations)
        if (st.active) {
            pick = st.actor;
            break;
        }
    if (!pick) pick = stations.front().actor;  // none switched on yet: still the one by the host
    const float dHost = DistToActor(pick, host->location);
    if (pick == chosen) {
        Log("coop respawn: the game's Vita-Chamber %s is already the nearest to the host (%.0f uu)", ObjectPath(pick).c_str(), dHost);
        return true;
    }
    FVector origin{};
    FRotator rot{};
    if (!StationStart(pick, origin, rot)) {
        Log("coop respawn: GetPlayerStartCoords failed on %s: game's Vita-Chamber", ObjectPath(pick).c_str());
        return true;
    }
    Wr(U(pawn) + offSt, pick);
    Wr(U(pawn) + offLoc, origin);
    Wr(U(pawn) + offRot, rot);
    Log("coop respawn: Vita-Chamber %s (%.0f uu from the host) -> %s (%.0f uu from the host) at (%.0f, %.0f, %.0f)",
        chosen ? ObjectPath(chosen).c_str() : "None", chosen ? DistToActor(chosen, host->location) : -1.f, ObjectPath(pick).c_str(),
        dHost, origin.X, origin.Y, origin.Z);
    return true;
}

// Debug: move the (living) local player to a random Vita-Chamber or PlayerStart.
void TeleportRandom() {
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn) return;
    auto stations = ListStations(lp.location);
    std::vector<void*> pool;
    for (auto& s : stations)
        if (s.active) pool.push_back(s.actor);
    if (pool.empty())
        for (auto& s : stations) pool.push_back(s.actor);
    FVector to{};
    FRotator rot{};
    bool have = false;
    if (!pool.empty()) have = StationStart(pool[static_cast<size_t>(rand()) % pool.size()], to, rot);
    if (!have) {
        auto starts = FindNearestActors("PlayerStart", lp.location, 64);
        if (!starts.empty()) {
            void* s = starts[static_cast<size_t>(rand()) % starts.size()].second;
            Rd(U(s) + 0x1D8, to);  // Actor.Location
            to.Z += 50.f;
            have = Finite(to);
        }
    }
    if (!have) {
        Log("pvp: respawn: no Vita-Chamber or PlayerStart found");
        return;
    }
    bool ok = MoveActorTo(lp.pawn, to, false) || MoveActorTo(lp.pawn, to, true);
    if (ok) SetViewRotation(FRotator{0, rot.Yaw, 0});
    Log("pvp: teleport to (%.0f, %.0f, %.0f) -> %d", to.X, to.Y, to.Z, ok);
}

// ---- Message handlers -----------------------------------------------------------------------------
void ApplySession(bool pvp, uint8_t serverId) {
    if (pvp != g_pvp) Log("pvp: PvP is now %s", pvp ? "ON" : "OFF");
    g_pvp = pvp;
    if (serverId != g_serverId) {
        if (g_serverId != kNoPlayer) SetPuppetSkipped(g_serverId, false);
        if (serverId != kNoPlayer && serverId != LocalPlayerId()) SetPuppetSkipped(serverId, true);
        Log("pvp: server player id %d", serverId == kNoPlayer ? -1 : serverId);
        g_serverId = serverId;
    }
    RefreshUiScores();
}

void BroadcastSession() {
    SessionMsg s{kWireVersion, static_cast<uint8_t>(g_pvp ? 1 : 0),
                 static_cast<uint8_t>(ServerModeActive() ? LocalPlayerId() : kNoPlayer), 0};
    SendMsg(kMsgSession, &s, sizeof(s), kToAll, true);
}

void OnSessionMsg(uint8_t from, const uint8_t* data, size_t len) {
    if (from != 0 || IsHost() || len < sizeof(SessionMsg)) return;
    SessionMsg s;
    memcpy(&s, data, sizeof(s));
    if (s.ver != kWireVersion) return;
    ApplySession(s.pvp != 0, s.serverId);
}

// ---- Hit checks (the receiving copy; the host also checks the hits it relays) -------------------------------------
// Bounds from wire_policy.h: stimulus types in the engine's enum, damage per hit and hits per second under caps no
// weapon reaches, and an attacker who is alive (or just died: projectiles in flight) on the victim's map in range.
std::map<uint16_t, HitRate> g_hitRates;     // attacker << 8 | victim
std::map<uint16_t, DWORD> g_hitSeen;        // host: attacker << 8 | victim -> last plausible hit (kill credit)
DWORD g_deadSince[256] = {};
RejectLog g_hitRejects;

bool PlayerPos(uint8_t id, const std::vector<PlayerState>& remotes, const LocalPlayer& lp, FVector& at, std::string& map, bool& dead) {
    if (id == LocalPlayerId()) {
        if (!lp.pawn) return false;
        at = lp.location;
        map = CurrentMapName();
        dead = Health(lp.pawn) <= 0.f;
        return true;
    }
    for (auto& r : remotes)
        if (r.id == id && r.ageMs < 3000) {
            at = r.location;
            map = r.map;
            dead = (r.flags & kPlayerDead) != 0;
            return true;
        }
    return false;
}

const char* HitProblem(const HitMsg& m) {
    const DWORD now = GetTickCount();
    const LocalPlayer lp = ReadLocalPlayer();
    const std::vector<PlayerState> remotes = RemotePlayers();
    HitFacts f;
    f.melee = m.melee != 0;
    f.simple = m.kind != kHitFull;
    f.simpleType = m.simpleType;
    f.simpleAmount = m.amount;
    f.simpleChance = m.kind == kHitFull ? 1.f : (m.chance > 0.f ? m.chance : 1.f);
    f.crit = m.crit;
    f.atten = m.kind == kHitFull ? m.attenuation : 1.f;
    uint8_t types[kMaxStim];
    float amounts[kMaxStim], chances[kMaxStim];
    f.nStim = m.kind == kHitFull ? m.nStim : 0;
    for (int i = 0; i < f.nStim; ++i) types[i] = m.stim[i].type, amounts[i] = m.stim[i].amount, chances[i] = m.stim[i].chance;
    f.stimType = types;
    f.stimAmount = amounts;
    f.stimChance = chances;
    FVector a{}, v{};
    std::string am, vm;
    bool ad = false, vd = false;
    const bool haveA = PlayerPos(m.attacker, remotes, lp, a, am, ad);
    const bool haveV = PlayerPos(m.victim, remotes, lp, v, vm, vd);
    if (haveA) {
        if (!ad) g_deadSince[m.attacker] = 0;
        else if (!g_deadSince[m.attacker]) g_deadSince[m.attacker] = now ? now : 1;
        f.attackerDeadMs = ad ? now - g_deadSince[m.attacker] : 0;
    }
    if (haveA && haveV) {
        f.attackerKnown = true;
        f.sameMap = _stricmp(am.c_str(), vm.c_str()) == 0;
        const float dx = a.X - v.X, dy = a.Y - v.Y, dz = a.Z - v.Z;
        f.distance = sqrtf(dx * dx + dy * dy + dz * dz);
    }
    if (const char* why = CheckPvpHit(f)) return why;
    const uint16_t key = static_cast<uint16_t>(m.attacker << 8 | m.victim);
    if (!g_hitRates.count(key)) CapMap(g_hitRates, 1024);
    if (!ChargeHitRate(g_hitRates[key], now, HitTotal(f))) return "fire rate over the cap";
    return nullptr;
}

bool HitPlausible(const HitMsg& m, uint8_t from) {
    const char* why = HitProblem(m);
    if (!why) return true;
    uint32_t n = 0;
    if (g_hitRejects.Note(from, GetTickCount(), n)) Log("pvp: refused %u hit(s) from player %u (%s)", n, from, why);
    return false;
}

void NoteHitSeen(uint8_t attacker, uint8_t victim) {
    const uint16_t key = static_cast<uint16_t>(attacker << 8 | victim);
    if (!g_hitSeen.count(key)) CapMap(g_hitSeen, 1024);
    g_hitSeen[key] = GetTickCount();
}
bool HitSeenRecently(uint8_t attacker, uint8_t victim, DWORD withinMs) {
    const auto it = g_hitSeen.find(static_cast<uint16_t>(attacker << 8 | victim));
    return it != g_hitSeen.end() && GetTickCount() - it->second <= withinMs;
}

void OnHitMsg(uint8_t from, const uint8_t* data, size_t len) {
    if (len < sizeof(HitMsg)) return;
    HitMsg m;
    memcpy(&m, data, sizeof(m));
    if (m.ver != kWireVersion || m.nStim > kMaxStim) return;
    if (!g_pvp) {
        Log("pvp: hit from player %u ignored (PvP off)", from);
        return;
    }
    if (IsHost() && m.victim != LocalPlayerId() && m.attacker == from) {
        // A hit the host relayed between two other players (net.cpp ObserveRelayedMsg): the host's own record of who
        // fought whom, for kill credit. The victim's copy applies it.
        if (HitPlausible(m, from)) NoteHitSeen(m.attacker, m.victim);
        return;
    }
    if (m.victim != LocalPlayerId() || m.attacker != from) {
        Log("pvp: hit for player %u from %u (sender %u) ignored", m.victim, m.attacker, from);
        return;
    }
    if (!PvpModesAllowHit(m.attacker, m.victim)) {  // [pvpmodes hook] friendly fire / round state
        Log("pvp: hit from player %u blocked by the game mode", from);
        return;
    }
    if (ArenaLocalProtected()) {  // [arena hook] spawn protection: the victim drops the hit
        Log("pvp: hit from player %u dropped (spawn protection)", from);
        return;
    }
    if (!HitPlausible(m, from)) return;
    if (IsHost()) NoteHitSeen(m.attacker, m.victim);
    ApplyHit(m, false);
}

void OnKillMsg(uint8_t from, const uint8_t* data, size_t len) {
    if (len < sizeof(KillMsg)) return;
    KillMsg k;
    memcpy(&k, data, sizeof(k));
    const bool relay = k.ver == kWireVersion && k.reserved == 1 && from == 0 && !IsHost();
    if (k.ver != kWireVersion || (k.victim != from && !relay)) return;
    k.weapon[sizeof(k.weapon) - 1] = 0;
    OnKill(k.victim, k.killer, k.weapon, relay);
}

void OnScoresMsg(uint8_t from, const uint8_t* data, size_t len) {
    if (from != 0 || IsHost() || len < 2) return;
    ScoresMsg s{};
    memcpy(&s, data, len < sizeof(s) ? len : sizeof(s));
    if (s.ver != kWireVersion || s.n > kMaxScores || len < 2 + s.n * sizeof(ScoreEntry)) return;
    g_scores.clear();
    for (int i = 0; i < s.n; ++i) g_scores[s.e[i].id] = Score{s.e[i].kills, s.e[i].deaths};
    RefreshUiScores();
}

// ---- Per frame ------------------------------------------------------------------------------------
void TrackLocalDeath(const LocalPlayer& lp) {
    if (lp.pawn != g_trackedPawn) {
        g_trackedPawn = lp.pawn;
        g_prevHealth = lp.pawn ? Health(lp.pawn) : 1.f;
        g_deathPending = false;
        return;
    }
    if (!lp.pawn) return;
    const float hp = Health(lp.pawn);
    if (g_prevHealth > 0.f && hp <= 0.f) {
        const DWORD now = GetTickCount();
        const bool credited = g_lastAttacker != kNoPlayer && now - g_lastHitTick < kKillCreditMs;
        g_deathWasPvp = credited;
        g_deathPending = g_pvp || (IsNetActive() && !PvpModesAnyMode());  // co-op: the chamber nearest the host
        g_deathTick = now;
        if (g_pvp && !ServerModeActive()) {
            KillMsg k{};
            k.ver = kWireVersion;
            k.victim = LocalPlayerId();
            k.killer = credited ? g_lastAttacker : kNoPlayer;
            snprintf(k.weapon, sizeof(k.weapon), "%s", credited ? g_lastWeapon.c_str() : "");
            Log("pvp: I died (killer %d)", credited ? g_lastAttacker : -1);
            SendMsg(kMsgKill, &k, sizeof(k), kToAll, true);
            OnKill(k.victim, k.killer, k.weapon);
        }
        g_lastAttacker = kNoPlayer;
    }
    if (g_deathPending && hp <= 0.f) {
        if (g_pvp ? HandleDeathStation(lp.pawn, (g_randomRespawn && g_deathWasPvp) || PvpModesRandomRespawn())
                  : HandleCoopDeathStation(lp.pawn))
            g_deathPending = false;
    }
    if (g_prevHealth <= 0.f && hp > 0.f) Log("pvp: revived with %.0f health (max %.0f, EVE %.0f / max %.0f)", hp, ReadF(lp.pawn, "MaxHealth", -1.f), ReadF(lp.pawn, "BioAmmo", -1.f), ReadF(lp.pawn, "MaxBioAmmo", -1.f));
    g_prevHealth = hp;
}

void PvpFrame(float dt) {
    PERF_SCOPE("pvp");
    static DWORD lastSlow = 0, lastSession = 0;
    const DWORD now = GetTickCount();
    LocalPlayer lp = ReadLocalPlayer();
    if (!g_loopbackHits.empty()) {
        std::vector<HitMsg> hits;
        hits.swap(g_loopbackHits);
        for (auto& h : hits) ApplyHit(h, false);
    }
    UpdateVictimStatus(lp, dt);
    UpdateBodyFx();
    if (now - lastSlow > 500) {
        lastSlow = now;
        g_names.clear();
        g_names[LocalPlayerId()] = GetNetStatus().name;
        const bool hookOk = g_pvp && lp.pawn && EnsureScriptHook();
        if (hookOk) HookDamageFunctions(lp.pawn);
        for (auto& r : RemotePlayers()) {
            g_names[r.id] = r.name;
            if (hookOk) HookDamageFunctions(PuppetActor(r.id));
        }
        RefreshUiScores();
    }
    if (IsHost() && IsNetActive() && now - lastSession > 2000) {
        lastSession = now;
        BroadcastSession();
        if (g_pvp) BroadcastScores();
    }
    TrackLocalDeath(lp);
}

// ---- Overlay --------------------------------------------------------------------------------------
void DrawPvp(bool panelVisible) {
    std::lock_guard<std::mutex> lk(g_uiLock);
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const DWORD now = GetTickCount();
    const float hs = HudScale();
    float y = 70.f * hs;
    for (auto it = g_uiFeed.rbegin(); it != g_uiFeed.rend(); ++it) {
        const DWORD age = now - it->tick;
        if (age > 8000) continue;
        const float a = age > 7000 ? (8000 - age) / 1000.f : 1.f;
        const ImU32 col = it->involvesMe ? IM_COL32(255, 200, 80, static_cast<int>(240 * a))
                                         : IM_COL32(235, 235, 235, static_cast<int>(230 * a));
        const ImVec2 ts = ImGui::CalcTextSize(it->text.c_str());
        const ImVec2 at(io.DisplaySize.x - ts.x - 24.f * hs, y);
        dl->AddRectFilled(ImVec2(at.x - 6 * hs, at.y - 2 * hs), ImVec2(at.x + ts.x + 6 * hs, at.y + ts.y + 2 * hs),
                          IM_COL32(0, 0, 0, static_cast<int>(140 * a)), 3.f * hs);
        dl->AddText(at, col, it->text.c_str());
        y += ts.y + 8.f * hs;
    }
    if (!g_uiPvp || !panelVisible) return;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 260.f * hs, 260.f * hs), ImGuiCond_Once);
    ImGui::SetNextWindowBgAlpha(0.75f);
    ImGui::Begin("PvP", nullptr,
                 ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
    if (g_uiScores.empty()) {
        ImGui::TextDisabled("PvP on   kills / deaths");
        ImGui::TextDisabled("no kills yet");
    }
    // 16 players + bots: balanced columns of at most 10 rows (player_cap.h).
    const BoardLayout lay = ScoreboardLayout(static_cast<int>(g_uiScores.size()), 10);
    for (int col = 0; col < lay.columns; ++col) {
        if (col) ImGui::SameLine(0.f, ImGui::GetFontSize() * 2.f);
        ImGui::BeginGroup();
        ImGui::TextDisabled(col ? "         kills / deaths" : "PvP on   kills / deaths");
        const size_t from = static_cast<size_t>(col) * lay.rowsPerColumn;
        for (size_t i = from; i < g_uiScores.size() && i < from + lay.rowsPerColumn; ++i) {
            const UiScore& s = g_uiScores[i];
            if (s.me) ImGui::TextColored(ImVec4(1.f, 0.8f, 0.3f, 1.f), "%-20s %3d / %d", s.name.c_str(), s.kills, s.deaths);
            else ImGui::Text("%-20s %3d / %d", s.name.c_str(), s.kills, s.deaths);
        }
        ImGui::EndGroup();
    }
    ImGui::End();
}
// ---- Tuning -----------------------------------------------------------------------------------------
struct TuneKey {
    const char* name;
    float* f;
    bool* b;
};
const TuneKey* TuneKeys(size_t& n) {
    static const TuneKey keys[] = {
        {"DamageScale", &g_tune.damageScale, nullptr},   {"DirectFallback", nullptr, &g_tune.directFallback},
        {"BurnScale", &g_tune.burnScale, nullptr},       {"BurnSeconds", &g_tune.burnSeconds, nullptr},
        {"BurnTick", &g_tune.burnTick, nullptr},         {"StunSeconds", &g_tune.stunSeconds, nullptr},
        {"StunWindow", &g_tune.stunWindow, nullptr},     {"StunDR2", &g_tune.stunDr2, nullptr},
        {"StunDR3", &g_tune.stunDr3, nullptr},           {"StunBlocksInput", nullptr, &g_tune.stunBlocksInput},
        {"FreezeSeconds", &g_tune.freezeSeconds, nullptr}, {"KnockSpeed", &g_tune.knockSpeed, nullptr},
        {"KnockUp", &g_tune.knockUp, nullptr},           {"TrapLaunch", &g_tune.trapLaunch, nullptr},
    };
    n = sizeof(keys) / sizeof(keys[0]);
    return keys;
}
void LogTuning() {
    size_t n = 0;
    const TuneKey* k = TuneKeys(n);
    std::string line;
    for (size_t i = 0; i < n; ++i) {
        char b[64];
        if (k[i].f) snprintf(b, sizeof(b), " %s=%.2f", k[i].name, *k[i].f);
        else snprintf(b, sizeof(b), " %s=%d", k[i].name, *k[i].b ? 1 : 0);
        line += b;
    }
    Log("pvp: tuning:%s", line.c_str());
}
bool SetTune(const char* name, const char* value) {
    size_t n = 0;
    const TuneKey* k = TuneKeys(n);
    for (size_t i = 0; i < n; ++i) {
        if (_stricmp(k[i].name, name) != 0) continue;
        const float v = static_cast<float>(atof(value));
        if (!std::isfinite(v)) return false;
        if (k[i].f) *k[i].f = v;
        else *k[i].b = v != 0.f;
        return true;
    }
    return false;
}
// [PvP] section of coop.ini, e.g. BurnScale=0.25
void LoadTuning() {
    const std::wstring path = ConfigPath();
    size_t n = 0;
    const TuneKey* k = TuneKeys(n);
    for (size_t i = 0; i < n; ++i) {
        wchar_t buf[64] = {};
        const std::wstring key = Wide(k[i].name);
        GetPrivateProfileStringW(L"PvP", key.c_str(), L"", buf, 64, path.c_str());
        if (!buf[0]) continue;
        char a[64] = {};
        for (int j = 0; j < 63 && buf[j]; ++j) a[j] = static_cast<char>(buf[j]);
        SetTune(k[i].name, a);
    }
    if (g_tune.burnTick < 0.1f) g_tune.burnTick = 0.1f;
    LogTuning();
}
}  // namespace

bool PvpEnabled() { return g_pvp; }

void StartPvp() {
    g_pvp = Cfg().pvp;  // clients follow the host's setting once connected
    g_randomRespawn = Cfg().pvpRandomRespawn;
    RegisterMsgHandler(kMsgSession, &OnSessionMsg);
    RegisterMsgHandler(kMsgHit, &OnHitMsg);
    ObserveRelayedMsg(kMsgHit);
    RegisterMsgHandler(kMsgKill, &OnKillMsg);
    RegisterMsgHandler(kMsgScores, &OnScoresMsg);
    RegisterMsgHandler(kMsgStatus, &OnStatusMsg);
    SetPuppetHitObserver(&OnPuppetHitObserved);
    LoadTuning();
    AddOverlayDrawCallback(&DrawPvp);
    AddFrameCallback(&PvpFrame);
    StartServerMode();
    Log("pvp: started (PvP %s, random respawn %s)", g_pvp ? "on" : "off", g_randomRespawn ? "on" : "off");
}

bool PvpCommand(const char* line) {
    if (ServerCommand(line)) return true;
    if (PuppetWeaponCommand(line)) return true;
    if (strncmp(line, "pvp", 3) != 0) return false;
    const char* rest = line + 3;
    if (*rest == 0 || *rest == ' ') {  // !pvp [on|off]
        while (*rest == ' ') ++rest;
        if (*rest) {
            if (!IsHost()) {
                Log("pvp: only the host can change PvP");
            } else {
                const bool on = strcmp(rest, "on") == 0 || strcmp(rest, "1") == 0;
                ApplySession(on, g_serverId);
                BroadcastSession();
            }
        }
        Log("pvp: status: PvP %s, %s, server id %d, capture %s (%u script-hooked functions), %d hits sent, random "
            "respawn %s, loopback %s",
            g_pvp ? "ON" : "OFF", IsHost() ? "host" : "client", g_serverId == kNoPlayer ? -1 : g_serverId,
            AiDamageHookActive() ? "TakeDamage detour" : "script hook", static_cast<unsigned>(g_hooked.size()),
            g_hitsSent, g_randomRespawn ? "on" : "off", g_loopback ? "on" : "off");
        LogTuning();
        return true;
    }
    if (strncmp(line, "pvphit ", 7) == 0) {  // !pvphit <player> <amount> [stimulusType]
        int id = -1, type = 8;  // STIMULUS_GenericPiercing
        float amount = 0.f;
        if (sscanf_s(line + 7, "%d %f %d", &id, &amount, &type) < 2 || id < 0 || id > 254 || type < 0 ||
            type >= kStimTypes) {
            Log("pvp: usage: !pvphit <player> <amount> [stimulusType 0-37]");
            return true;
        }
        HitMsg m{};
        m.ver = kWireVersion;
        m.kind = kHitSimple;
        m.victim = static_cast<uint8_t>(id);
        m.attacker = LocalPlayerId();
        m.simpleType = static_cast<uint8_t>(type);
        m.amount = amount;
        m.chance = 1.f;
        SendMsg(kMsgHit, &m, sizeof(m), m.victim, true);
        Log("pvp: sent test hit %.1f (%s) to player %d%s", amount, kStimNames[type], id,
            g_pvp ? "" : " (PvP is off: the victim will ignore it)");
        return true;
    }
    if (strncmp(line, "pvpself", 7) == 0) {  // !pvpself <amount>  |  !pvpself <SetName> [attenuation]
        const char* a = line + 7;
        while (*a == ' ') ++a;
        HitMsg m{};
        m.ver = kWireVersion;
        m.victim = LocalPlayerId();
        m.attacker = kNoPlayer;
        auto remotes = RemotePlayers();
        if (!remotes.empty()) m.attacker = remotes.front().id;  // use a real body as the damager if any
        if (*a >= '0' && *a <= '9') {
            m.kind = kHitSimple;
            m.simpleType = 8;
            m.amount = static_cast<float>(atof(a));
            m.chance = 1.f;
        } else if (*a) {
            char set[40] = {};
            float atten = 1.f;
            sscanf_s(a, "%39s %f", set, static_cast<unsigned>(sizeof(set)), &atten);
            m.kind = kHitFull;
            snprintf(m.setName.text, sizeof(m.setName.text), "%s", set);
            m.crit = 0.f;
            m.attenuation = atten;
            LocalPlayer lp = ReadLocalPlayer();
            m.hitLoc = lp.location;
            m.hitNormal = FVector{1.f, 0.f, 0.f};
            m.impulse = FVector{-1.f, 0.f, 0.f};
        } else {
            Log("pvp: usage: !pvpself <amount>  or  !pvpself <StimuliSetName> [attenuation]");
            return true;
        }
        ApplyHit(m, true);
        return true;
    }
    if (strncmp(line, "pvpscale", 8) == 0) {  // !pvpscale <f>
        const char* a = line + 8;
        while (*a == ' ') ++a;
        if (*a) g_tune.damageScale = static_cast<float>(atof(a));
        Log("pvp: PvP damage scale %.2f", g_tune.damageScale);
        return true;
    }
    if (strcmp(line, "pvpscores") == 0) {
        for (auto& kv : g_scores) Log("pvp: [%u] %s  kills %d  deaths %d", kv.first, NameOf(kv.first).c_str(),
                                      kv.second.kills, kv.second.deaths);
        if (g_scores.empty()) Log("pvp: no scores yet");
        return true;
    }
    if (strcmp(line, "pvpreset") == 0) {
        if (IsHost()) {
            g_scores.clear();
            BroadcastScores();
            RefreshUiScores();
            Log("pvp: scores reset");
        }
        return true;
    }
    if (strncmp(line, "pvprandom", 9) == 0) {
        g_randomRespawn = strstr(line + 9, "on") != nullptr;
        Log("pvp: random Vita-Chamber after PvP deaths %s", g_randomRespawn ? "on" : "off");
        return true;
    }
    if (strcmp(line, "pvpstations") == 0) {
        LocalPlayer lp = ReadLocalPlayer();
        for (auto& s : ListStations(lp.location)) {
            FVector o{};
            FRotator r{};
            bool ok = StationStart(s.actor, o, r);
            Log("pvp: station %s active=%d start=%d (%.0f, %.0f, %.0f)", ObjectPath(s.actor).c_str(), s.active, ok,
                o.X, o.Y, o.Z);
        }
        return true;
    }
    if (strcmp(line, "pvprespawn") == 0) {
        TeleportRandom();
        return true;
    }
    if (strncmp(line, "pvptune", 7) == 0) {  // !pvptune [Key Value]
        char key[40] = {}, val[40] = {};
        if (sscanf_s(line + 7, "%39s %39s", key, static_cast<unsigned>(sizeof(key)), val,
                     static_cast<unsigned>(sizeof(val))) == 2 &&
            !SetTune(key, val))
            Log("pvp: unknown tuning key '%s'", key);
        LogTuning();
        return true;
    }
    if (strncmp(line, "pvpstatus ", 10) == 0) {  // !pvpstatus shock|freeze|burn|knock|trap [amount]
        char what[16] = {};
        float amount = 1.f;
        sscanf_s(line + 10, "%15s %f", what, static_cast<unsigned>(sizeof(what)), &amount);
        LocalPlayer lp = ReadLocalPlayer();
        if (!lp.pawn) return true;
        HitMsg m{};
        m.ver = kWireVersion;
        m.kind = kHitFull;
        m.victim = LocalPlayerId();
        m.attacker = kFakePuppetId;
        const uint8_t type = !strcmp(what, "shock") ? kStShocked : !strcmp(what, "freeze") ? kStFrozen
                           : !strcmp(what, "burn") ? kStBurning : !strcmp(what, "trap") ? kStSpringBoard : kStAirBlast;
        if (!strcmp(what, "burn") && amount <= 1.f) amount = 12.f;  // Incinerate level 1
        std::vector<AiStim> raw{AiStim{type, {}, amount, 1.f}};
        ++g_inApply;
        ApplyStatuses(lp.pawn, m, raw);
        --g_inApply;
        return true;
    }
    if (strncmp(line, "pvpfx ", 6) == 0) {  // !pvpfx <player> burn|shock|freeze [seconds]  (body visual only)
        int id = -1;
        char what[16] = {};
        float secs = 4.f;
        if (sscanf_s(line + 6, "%d %15s %f", &id, what, static_cast<unsigned>(sizeof(what)), &secs) < 2 || id < 0 ||
            id > 254) {
            Log("pvp: usage: !pvpfx <player> burn|shock|freeze [seconds]  (200 = !puppettest body)");
            return true;
        }
        const uint8_t kind = !strcmp(what, "burn") ? kStatusBurn : !strcmp(what, "freeze") ? kStatusFreeze : kStatusShock;
        ShowBodyStatus(static_cast<uint8_t>(id), kind, secs);
        return true;
    }
    if (strncmp(line, "pvpselffx ", 10) == 0) {  // !pvpselffx burn|shock|freeze|clear  (experiment)
        const char* what = line + 10;
        LocalPlayer lp = ReadLocalPlayer();
        if (!lp.pawn) return true;
        const float before = Health(lp.pawn);
        bool ok;
        ScopedNoScriptHooks quiet;
        ++g_inApply;
        if (!strcmp(what, "clear")) {
            ok = CallFunction(lp.pawn, L"ClearBurning") & CallFunction(lp.pawn, L"ClearShocked") &
                 CallFunction(lp.pawn, L"ClearFrozen");
        } else {
            const uint8_t kind = !strcmp(what, "burn") ? kStatusBurn : !strcmp(what, "freeze") ? kStatusFreeze : kStatusShock;
            ok = CallSetState(lp.pawn, SetFnOf(kind), 1.f);
        }
        --g_inApply;
        Log("pvp: self %s -> %d (health %.1f -> %.1f; watch it for a few seconds)", what, ok, before, Health(lp.pawn));
        return true;
    }
    if (strncmp(line, "pvploop", 7) == 0) {
        g_loopback = strstr(line + 7, "off") == nullptr;
        Log("pvp: hits on the !puppettest body %s", g_loopback ? "hit us (loopback)" : "are dropped");
        return true;
    }
    if (strncmp(line, "pvplog", 6) == 0) {
        g_verbose = strstr(line + 6, "off") == nullptr;
        Log("pvp: verbose hit log %s", g_verbose ? "on" : "off");
        return true;
    }
    return false;
}
void* PvpStimuliSet(void* pawn, const char* setName) {
    HitMsg m{};
    snprintf(m.setName.text, sizeof(m.setName.text), "%s", setName);
    float atten = 1.f;
    return MakeStimuli(pawn, m, atten);
}
// Host: a bot (pvpmodes.cpp) died; killer = a player id or 0xFF. Kill feed, scores, match rules.
void PvpBotKill(uint8_t victim, uint8_t killer, const char* weapon) { OnKill(victim, killer, weapon); }
// Hits this copy sent to player `victim` so far (autocombat: a hit on a remote player's body).
int PvpHitsSentTo(unsigned char victim) { return g_hitsSentTo[victim]; }
}  // namespace coop
