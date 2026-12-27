// M6 combat between players and the world (see re/m6_combat.md).
//
// Seen locally through the shared script hook (AActor::ProcessRemoteFunction):
//   PlayerWeapon.UseAmmo        one call per shot / per ammo tick of the local player's weapon
//   Hands.UseCurrentAbility     the moment the local player's plasmid goes off
//   ShockPawn.TakeDamage        every ProcessEvent-dispatched hit (weapon and plasmid damage
//                               factories); only hits whose Damager chain leads to the local pawn
//   Weapon.InitiateDamage       BLOCKED when the weapon belongs to a puppet: the fire/attack clips
//                               we play on puppets carry AnimNotify_InitiateDamage
// Sent (types 48-63):
//   48 weapon kind (reliable on change + unreliable refresh)   49 shot (unreliable)
//   50 plasmid cast (unreliable)                                51 damage dealt (reliable)
// Replayed on the other copies:
//   shot/cast  -> one-shot clip on the puppet (channel 2) + the puppet weapon's own muzzle flash,
//                 shot sound and tracer (TriggerEffectEvent / RunOnFiredEmitters / RunTracerEmitters)
//   damage     -> ShockPawn.TakeDamage on the same enemy (by object path) with the same stimuli set,
//                 the shooter's puppet as Damager and bDoNotTakeAnyDamage set, so hit effects, status
//                 effects (burning, shock, berserk...) and AI reactions happen but Health does not
//                 change; Health is then lowered by exactly the shooter's health delta. A killing hit
//                 is replayed without the flag at ~0 health so the enemy dies with the right death.
#include "combat.h"
#include "ai.h"
#include "arena.h"
#include "pvp.h"

#include <windows.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "engine.h"
#include "log.h"
#include "perf.h"
#include "net.h"
#include "puppets.h"
#include "rep.h"  // M9: replicas are named by the host's object path on the wire
#include "scripthook.h"
#include "wire_policy.h"

namespace coop {
namespace {
// ---- message types (M6 range 48-63) ----
constexpr uint8_t kMsgWeapon = 48;
constexpr uint8_t kMsgFire = 49;
constexpr uint8_t kMsgCast = 50;
constexpr uint8_t kMsgDamage = 51;
constexpr uint8_t kWireVersion = 1;

#pragma pack(push, 1)
struct WeaponMsg {
    uint8_t ver;
    uint8_t kind;
    char cls[48];
};
struct FireMsg {
    uint8_t ver;
    uint8_t kind;
    uint8_t alt;
    uint8_t hasEnd;
    FVector start;
    FVector end;
    char cls[40];
};
struct CastMsg {
    uint8_t ver;
    uint8_t pad[3];
    FVector start;
    FVector end;
    char ability[48];
};
struct DamageMsg {
    uint8_t ver;
    uint8_t flags;  // kDmgKilled, kDmgMelee
    uint8_t hits;   // TakeDamage calls folded into this message (same victim, same frame)
    uint8_t pad;
    float delta;        // health the victim lost on the shooter's copy
    float healthAfter;  // victim health on the shooter's copy (informational)
    float crit;
    float atten;
    FVector hitLoc, hitNormal, impulse;
    char stimSet[48];
    char effect[32];
    char highBone[24];
    char lowBone[24];
    char path[160];
};
#pragma pack(pop)
constexpr uint8_t kDmgKilled = 1, kDmgMelee = 2;

// ---- raw memory helpers (SEH-guarded, POD only) ----
constexpr uintptr_t kRvaGObjData = 0x1897E5C, kRvaGObjNum = 0x1897E60;
constexpr uintptr_t kRvaGNamesData = 0x1897F14, kRvaGNamesNum = 0x1897F18;

template <typename T>
bool Rd(uintptr_t a, T& out) {
    if (a < 0x10000) return false;
    __try {
        out = *reinterpret_cast<T*>(a);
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
uintptr_t A(const void* p) { return reinterpret_cast<uintptr_t>(p); }

// True while obj is still registered in GObjects at its own index (not freed/reused).
bool ObjectAlive(const void* obj) {
    if (!obj) return false;
    const uintptr_t base = ExeBase();
    int32_t idx = -1, num = 0;
    uintptr_t data = 0, at = 0;
    if (!Rd(A(obj) + 4, idx) || !Rd(base + kRvaGObjData, data) || !Rd(base + kRvaGObjNum, num)) return false;
    if (idx < 0 || idx >= num || !Rd(data + idx * 4, at)) return false;
    return at == A(obj);
}

// FName -> text ("None" for index 0), engine format (Number-1 appended without separator).
void NameTextRaw(int32_t index, int32_t number, char* out, size_t cap) {
    out[0] = 0;
    const uintptr_t base = ExeBase();
    int32_t num = 0;
    uintptr_t data = 0, entry = 0;
    if (index <= 0 || !Rd(base + kRvaGNamesData, data) || !Rd(base + kRvaGNamesNum, num) || index >= num ||
        !Rd(data + index * 4, entry) || !entry)
        return;
    size_t i = 0;
    for (; i + 1 < cap; ++i) {
        wchar_t c = 0;
        if (!Rd(entry + 0x10 + i * 2, c) || !c) break;
        out[i] = c < 128 ? static_cast<char>(c) : '?';
    }
    out[i] = 0;
    if (number > 0 && i + 12 < cap) snprintf(out + i, cap - i, "%d", number - 1);
}
std::string NameText(const FNameValue& n) {
    char buf[128];
    NameTextRaw(n.index, n.number, buf, sizeof(buf));
    return buf;
}
FNameValue NameFromText(const std::string& s) {
    FNameValue n;
    if (s.empty() || s == "None") return n;
    std::wstring w(s.begin(), s.end());
    if (!LookupName(w.c_str(), n)) n = FNameValue{};
    return n;
}

template <typename T>
T Prop(const void* obj, const char* name, T def) {
    const int off = obj ? FindPropertyOffset(obj, name) : -1;
    T v = def;
    if (off < 0 || !Rd(A(obj) + off, v)) return def;
    return v;
}
void* PropPtr(const void* obj, const char* name) { return Prop<void*>(obj, name, nullptr); }

void Copy(char* dst, size_t cap, const std::string& s) { strncpy_s(dst, cap, s.c_str(), _TRUNCATE); }
std::string Str(const char* s, size_t cap) { return std::string(s, strnlen(s, cap)); }

// ---- script function layouts (parameter offsets from the UFunction's children) ----
struct FnLayout {
    void* fn = nullptr;
    int size = -1;
    std::map<std::string, int> off;
    int at(const char* n) const {
        auto it = off.find(n);
        return it == off.end() ? -1 : it->second;
    }
};
bool ResolveLayout(void* obj, const wchar_t* name, FnLayout& L) {
    L = FnLayout{};
    L.fn = obj ? FindFunctionObject(obj, name) : nullptr;
    if (!L.fn) return false;
    uint16_t size = 0;
    if (!Rd(A(L.fn) + 0xBA, size)) return false;
    L.size = size;
    uintptr_t f = 0;
    Rd(A(L.fn) + 0x5C, f);  // UStruct.Children
    for (int guard = 0; f && guard < 64; ++guard) {
        int off = -1;
        if (Rd(f + 0x74, off)) L.off[ObjectName(reinterpret_cast<void*>(f))] = off;
        uintptr_t next = 0;
        if (!Rd(f + 0x44, next)) break;  // UField.Next
        f = next;
    }
    return true;
}
template <typename T>
void Put(std::vector<uint8_t>& buf, const FnLayout& L, const char* name, const T& v) {
    const int o = L.at(name);
    if (o >= 0 && o + sizeof(T) <= buf.size()) memcpy(buf.data() + o, &v, sizeof(T));
}
template <typename T>
T Get(const void* parms, const FnLayout& L, const char* name, T def) {
    const int o = L.at(name);
    T v = def;
    if (o < 0 || o + static_cast<int>(sizeof(T)) > L.size || !Rd(A(parms) + o, v)) return def;
    return v;
}

// ---- state ----
bool g_installed = false;
void* g_fnTakeDamage = nullptr;
void* g_fnUseAmmo = nullptr;
void* g_fnUseAbility = nullptr;
void* g_fnInitiateDamage = nullptr;
FnLayout g_td;           // ShockPawn.TakeDamage
FnLayout g_useAmmo;      // PlayerWeapon.UseAmmo
FnLayout g_trigger;      // Actor.TriggerEffectEvent
FnLayout g_untrigger;    // Actor.UnTriggerEffectEvent
FnLayout g_firedEmit;    // Weapon.RunOnFiredEmitters
FnLayout g_tracerEmit;   // Weapon.RunTracerEmitters
bool g_tdOk = false;
std::string g_map;
float g_now = 0.f;
float g_localCastAt = -1e9f;  // last local plasmid cast (its Incinerate burns are this player's)

// options (debug commands)
bool g_verbose = false;
bool g_sendDamage = true, g_applyDamage = true, g_killOnReplay = true, g_addAttacker = true;
bool g_fireAnims = true, g_fireFx = true;
int g_fireChannel = 2;  // ShockPawn.GetAnimationChannelForWeapon
int g_forceKind = -1;   // !combat kind N: overrides the local weapon kind that is sent

// counters
unsigned g_sentFire = 0, g_sentCast = 0, g_sentDamage = 0, g_recvFire = 0, g_recvCast = 0, g_recvDamage = 0,
         g_appliedDamage = 0, g_blockedInitiate = 0;

// local weapon kind
int g_localKind = -1;
std::string g_localWeaponCls;
float g_kindPoll = 0.f, g_kindRefresh = 0.f;

// pending shot (sent one frame later so the weapon's LastTraceFireEnd is filled in)
struct PendingFire {
    bool on = false;
    void* weapon = nullptr;
    uint8_t alt = 0;
    FVector prevEnd{};
};
PendingFire g_pendingFire;
float g_lastFireSent = -10.f;

// damage dealt this frame, one record per victim
struct PendingHit {
    void* victim = nullptr;
    float before = 0.f;
    uint8_t hits = 0;
    ULONGLONG since = 0;  // first hit of this record (damage-over-time records are held up to kDotHoldMs)
    DamageMsg msg{};
};
std::vector<PendingHit> g_pendingHits;
// 2026-12-25 (7-Gauntlet, 3 clients): a guest's Electro Bolt / burn on an enemy hits natively every frame with no
// stimuli set name (damage over time, 0.0-0.3 hp each): 3774 damage messages in a few minutes, one per frame. Records
// with no set name are held and sent once per kDotHoldMs with the summed loss (same health on the host, ~10x fewer
// messages). A named hit on the same victim takes over the record's description.
constexpr ULONGLONG kDotHoldMs = 150;

// receive side
struct PuppetFx {
    float lastAnim = -10.f;
    // Held aim pose while shooting (see HoldAimPose)
    void* aimPup = nullptr;
    int aimHandle = 0;
    float aimUntil = 0.f;
    const struct AimSheet* aimSheet = nullptr;
    void* untriggerWeapon = nullptr;
    FNameValue untriggerTag{};
    float untriggerAt = 0.f;
};
std::map<uint8_t, PuppetFx> g_puppetFx;
std::map<std::string, void*> g_pathCache;       // enemy path -> object
std::map<std::string, float> g_pathMiss;        // enemy path -> time of the last failed lookup
std::map<std::string, void*> g_stimCache;       // stimuli set name -> DamageStimuliSet object
void* g_anyStimSet = nullptr;
float g_lastStimScan = -100.f;

int KindOfWeaponClass(const std::string& cls) {
    if (cls.empty() || cls == "null") return kPuppetWeaponNone;
    auto has = [&](const char* s) { return cls.find(s) != std::string::npos; };
    if (has("Pistol")) return kPuppetWeaponPistol;
    if (has("Wrench")) return kPuppetWeaponMelee;
    if (has("ResearchCamera")) return kPuppetWeaponCamera;
    if (has("MachineGun") || has("Shotgun") || has("ChemicalThrower") || has("Crossbow") || has("GrenadeLauncher"))
        return kPuppetWeaponRifle;
    return kPuppetWeaponNone;
}

const char* KindName(int k) {
    switch (k) {
        case kPuppetWeaponPistol: return "pistol";
        case kPuppetWeaponRifle: return "rifle";
        case kPuppetWeaponMelee: return "melee";
        case kPuppetWeaponCamera: return "camera";
        default: return "none";
    }
}

bool IsDeleted(void* actor) {
    const int off = FindPropertyOffset(actor, "bDeleteMe");  // Actor, bit 0x200
    uint32_t bits = 0;
    return off >= 0 && Rd(A(actor) + off, bits) && (bits & 0x200);
}

FVector Loc(void* actor) { return Prop<FVector>(actor, "Location", FVector{}); }
FRotator Rot(void* actor) { return Prop<FRotator>(actor, "Rotation", FRotator{}); }

// Does this Damager belong to the local player (the pawn itself, its weapon, its projectile...)?
bool FromLocalPlayer(void* d, void* pawn) {
    for (int i = 0; d && i < 4; ++i) {
        if (d == pawn) return true;
        if (PropPtr(d, "Instigator") == pawn || PropPtr(d, "Holder") == pawn) return true;
        // 2026-12-26 (Shift 41, 3-Arcadia 'HallAssMoment'): an Assassin's scripted kill of the 'HallVictim' splicer was
        // recorded on a guest's copy as that guest's hit (killer player 1, AssassinRangedWeaponStimuliSet) and sent to
        // all. Another pawn in the owner chain (an enemy, a turret) is not ours: the walk stops there.
        if (IsA(d, "Pawn")) return false;
        d = PropPtr(d, "Owner");
    }
    return false;
}

// ================================ local side: hooks ================================================
// 2026-12-26 05:43 (7-Gauntlet, Shift 35): the RPG turret the guest leader had hacked fired at splicers by the escorted
// sister and killed her (killer SpawnedDeck7MaximumSecurityTurret0, Deck7RPGTurretStimuliSet). Damage to an escorted
// sister from a machine the players hacked (its Damager, or the Damager's owner/instigator) is dropped. Every copy.
bool OnSisterFriendlyMachine(void* self, void* /*func*/, void* parms) {
    if (!g_tdOk || !parms || !self || !IsA(self, "PlayerEscortedGatherer")) return false;
    void* d = Get<void*>(parms, g_td, "Damager", nullptr);
    for (int i = 0; d && i < 4; ++i) {
        if ((IsA(d, "Turret") || IsA(d, "SecurityBot") || IsA(d, "SecurityCamera")) && GetBoolProp(d, "bIsHacked") == 1) {
            static int said = 0;
            if (said++ < 20) Log("combat: escorted sister %s: hit from hacked %s dropped (friendly machine)", ObjectName(self).c_str(), ObjectName(d).c_str());
            return true;
        }
        void* nx = PropPtr(d, "Instigator");
        if (!nx || nx == d) nx = PropPtr(d, "Owner");
        d = nx;
    }
    return false;
}
bool OnTakeDamage(void* self, void* /*func*/, void* parms) {
    if (!g_tdOk || !g_sendDamage || !parms || !self) return false;
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn || self == p.pawn || PuppetOwnerOf(self) >= 0) return false;
    void* stim = Get<void*>(parms, g_td, "DamageStimuli", nullptr);
    void* damager = Get<void*>(parms, g_td, "Damager", nullptr);
    if (!stim || !IsA(stim, "DamageStimuliSet") || !FromLocalPlayer(damager, p.pawn)) return false;
    // 2026-12-25 (7-Gauntlet escort, no cheats): the host's kerosene set the guest on fire on the guest's copy; the burn
    // spread to the guest's copy of the escorted sister with the guest's pawn as Damager, and the forwarded hits took
    // 800 hp off the host's real sister in 1.3 s. Fire damage whose Damager is the bare pawn (a burn, not a shot) is
    // not forwarded unless this player holds the chemical thrower or cast a plasmid in the last 6 s.
    if (IsA(self, "Gatherer")) {
        static int said = 0;
        void* held = PropPtr(p.pawn, "ActiveHoldable");
        if (said++ < 40)
            Log("combat: local hit on sister %s: set %s, damager %s (%s), owner %s, instigator %s, in hand %s", ObjectPath(self).c_str(),
                NameText(Prop<FNameValue>(stim, "StimuliSetName", FNameValue{})).c_str(), ObjectName(damager).c_str(), ClassName(damager).c_str(), ObjectName(PropPtr(damager, "Owner")).c_str(),
                ObjectName(PropPtr(damager, "Instigator")).c_str(), held ? ClassName(held).c_str() : "none");
    }
    if (damager == p.pawn) {
        const std::string sn = NameText(Prop<FNameValue>(stim, "StimuliSetName", FNameValue{}));
        const bool burn = sn.find("Kerosene") != std::string::npos || sn.find("Fire") != std::string::npos ||
                          sn.find("Burn") != std::string::npos || sn.find("Incinerat") != std::string::npos;
        void* held = PropPtr(p.pawn, "ActiveHoldable");
        const bool chem = held && ClassName(held).find("ChemicalThrower") != std::string::npos;
        if (burn && !chem && g_now - g_localCastAt > 6.f) {
            static int said = 0;
            if (said++ < 30) Log("combat: burn on %s (%s, damager our own pawn, no chemical thrower in hand): not sent", ObjectPath(self).c_str(), sn.c_str());
            return false;
        }
    }
    const float hp = Prop<float>(self, "Health", -1.f);
    if (hp <= 0.f) return false;  // already dead here: death is synced by M5
    PendingHit* rec = nullptr;
    for (auto& h : g_pendingHits)
        if (h.victim == self) rec = &h;
    if (!rec) {
        g_pendingHits.push_back({});
        rec = &g_pendingHits.back();
        rec->victim = self;
        rec->before = hp;
        rec->since = GetTickCount64();
    }
    if (rec->hits < 255) ++rec->hits;
    if (rec->hits > 1 && rec->msg.stimSet[0]) return false;  // first named hit of the record describes the message
    DamageMsg& m = rec->msg;
    m.ver = kWireVersion;
    m.crit = Get<float>(parms, g_td, "CritChance", 0.f);
    m.atten = Get<float>(parms, g_td, "DamageAttenuation", 1.f);
    m.hitLoc = Get<FVector>(parms, g_td, "HitLocation", FVector{});
    m.hitNormal = Get<FVector>(parms, g_td, "HitNormal", FVector{});
    m.impulse = Get<FVector>(parms, g_td, "HitImpulseDirection", FVector{});
    if (Get<uint32_t>(parms, g_td, "WasMeleeAttack", 0) & 1) m.flags |= kDmgMelee;
    Copy(m.stimSet, sizeof(m.stimSet), NameText(Prop<FNameValue>(stim, "StimuliSetName", FNameValue{})));
    Copy(m.effect, sizeof(m.effect), NameText(Get<FNameValue>(parms, g_td, "EffectEventName", FNameValue{})));
    Copy(m.highBone, sizeof(m.highBone), NameText(Get<FNameValue>(parms, g_td, "HitHighBone", FNameValue{})));
    Copy(m.lowBone, sizeof(m.lowBone), NameText(Get<FNameValue>(parms, g_td, "HitLowBone", FNameValue{})));
    Copy(m.path, sizeof(m.path), RepWirePath(self));  // rep.cpp: host path for a replica
    return false;
}

}  // namespace

void CombatNativeHit(void* self, void* stim, float crit, void* damager, const void* hitLoc, const void* hitNormal,
                     const void* impulse, int effectIdx, int effectNum, float atten, int hiIdx, int hiNum, int loIdx, int loNum,
                     int melee) {
    if (!g_sendDamage || !self || !stim) return;
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn || self == p.pawn || PuppetOwnerOf(self) >= 0) return;
    for (auto& h : g_pendingHits)
        if (h.victim == self) return;  // the script hook (or an earlier native hit this frame) has it
    if (!IsA(stim, "DamageStimuliSet") || !FromLocalPlayer(damager, p.pawn)) return;
    const float hp = Prop<float>(self, "Health", -1.f);
    if (hp <= 0.f) return;
    g_pendingHits.push_back({});
    PendingHit* rec = &g_pendingHits.back();
    rec->victim = self;
    rec->before = hp;
    rec->hits = 1;
    rec->since = GetTickCount64();
    DamageMsg& m = rec->msg;
    m.ver = kWireVersion;
    m.crit = crit;
    m.atten = atten;
    if (hitLoc) memcpy(&m.hitLoc, hitLoc, sizeof(FVector));
    if (hitNormal) memcpy(&m.hitNormal, hitNormal, sizeof(FVector));
    if (impulse) memcpy(&m.impulse, impulse, sizeof(FVector));
    if (melee & 1) m.flags |= kDmgMelee;
    Copy(m.stimSet, sizeof(m.stimSet), NameText(Prop<FNameValue>(stim, "StimuliSetName", FNameValue{})));
    Copy(m.effect, sizeof(m.effect), NameText(FNameValue{effectIdx, effectNum}));
    Copy(m.highBone, sizeof(m.highBone), NameText(FNameValue{hiIdx, hiNum}));
    Copy(m.lowBone, sizeof(m.lowBone), NameText(FNameValue{loIdx, loNum}));
    Copy(m.path, sizeof(m.path), RepWirePath(self));
    static int said = 0;
    if (said++ < 40)
        Log("combat: native hit on %s by %s (%s, set %s): recorded (no ProcessEvent: thrown object / projectile)",
            ObjectName(self).c_str(), damager ? ObjectName(damager).c_str() : "None", damager ? ClassName(damager).c_str() : "-", m.stimSet);
}

namespace {
bool OnUseAmmo(void* self, void* /*func*/, void* parms) {
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn || PropPtr(self, "Holder") != p.pawn) return false;
    ArenaNoteLocalAttack("fired");  // ends PvP spawn protection
    if (g_pendingFire.on) return false;  // one shot per frame is plenty
    if (g_now - g_lastFireSent < 0.06f) return false;
    g_pendingFire.on = true;
    g_pendingFire.weapon = self;
    g_pendingFire.alt = parms ? static_cast<uint8_t>(Get<uint32_t>(parms, g_useAmmo, "inAltFiring", 0) & 1) : 0;
    g_pendingFire.prevEnd = Prop<FVector>(self, "LastTraceFireEnd", FVector{});
    return false;
}

bool OnUseAbility(void* self, void* /*func*/, void* /*parms*/) {
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn || PropPtr(self, "PawnOwner") != p.pawn) return false;
    ArenaNoteLocalAttack("cast a plasmid");  // ends PvP spawn protection
    g_localCastAt = g_now;
    void* ability = PropPtr(self, "CurrentAbility");
    CastMsg m{};
    m.ver = kWireVersion;
    Copy(m.ability, sizeof(m.ability), ability ? ClassName(ability) : std::string("?"));
    CameraView cam = ReadCamera();
    if (cam.valid) {
        constexpr float kU2R = 6.28318530718f / 65536.f;
        const float yaw = (cam.rotation.Yaw & 0xFFFF) * kU2R, pitch = (cam.rotation.Pitch & 0xFFFF) * kU2R;
        m.start = cam.location;
        m.end = FVector{cam.location.X + cosf(pitch) * cosf(yaw) * 1500.f,
                        cam.location.Y + cosf(pitch) * sinf(yaw) * 1500.f, cam.location.Z + sinf(pitch) * 1500.f};
    }
    SendMsg(kMsgCast, &m, sizeof(m), kToAll, false);
    ++g_sentCast;
    Log("combat: cast %s -> sent", m.ability);
    return false;
}

// 2026-12-25 plasmid tests: Sonic Boom and Cyclone Trap move enemies through ShockAI.HitByAirBlast /
// HitBySpringBoardTrap, not through damage. On a client the call lands on a frozen replica (no physics), so a client's
// cast moved nothing anywhere. A client now sends each such call on a replica of a host enemy (path, hit data,
// stimuli set by name) and the host makes the same call on its real enemy; the flight then reaches every copy
// through enemy replication (and the landing damage through the host's own hits).
#pragma pack(push, 1)
struct KnockMsg {
    uint8_t ver, trap;
    FVector loc, nrm, imp;
    float momentum;
    char lowBone[32], highBone[32], stim[48], path[128];
};
#pragma pack(pop)
constexpr uint8_t kMsgKnock = 52;
void* FindStimuliSet(const std::string& name);
void* g_fnAirBlast = nullptr;
void* g_fnTrapHit = nullptr;
bool g_inKnockReplay = false;
unsigned g_sentKnock = 0, g_recvKnock = 0;
bool OnKnockCall(void* self, void* func, void* parms) {
    if (g_inKnockReplay || !parms || IsHost() || !IsEnemyReplica(self) || RepIsSuppressed(self)) return false;
    const bool trap = func == g_fnTrapHit;
    const int sz = FunctionParmsSize(self, trap ? L"HitBySpringBoardTrap" : L"HitByAirBlast");
    if (sz < 60) return false;
    const uint8_t* q = static_cast<const uint8_t*>(parms);
    KnockMsg m{};
    m.ver = kWireVersion;
    m.trap = trap ? 1 : 0;
    memcpy(&m.loc, q + 0, 12);
    memcpy(&m.nrm, q + 12, 12);
    memcpy(&m.imp, q + 24, 12);
    memcpy(&m.momentum, q + 36, 4);
    FNameValue lo{}, hi{};
    memcpy(&lo, q + 40, 8);
    memcpy(&hi, q + 48, 8);
    Copy(m.lowBone, sizeof(m.lowBone), NameText(lo));
    Copy(m.highBone, sizeof(m.highBone), NameText(hi));
    void* stim = nullptr;
    memcpy(&stim, q + 56, 4);
    if (stim && IsA(stim, "DamageStimuliSet")) Copy(m.stim, sizeof(m.stim), NameText(Prop<FNameValue>(stim, "StimuliSetName", FNameValue{})));
    Copy(m.path, sizeof(m.path), RepWirePath(self));
    SendMsg(kMsgKnock, &m, sizeof(m), kToHost, true);
    ++g_sentKnock;
    static int said = 0;
    if (said++ < 30)
        Log("combat: %s on replica %s (stimuli %s) -> sent to the host", trap ? "Cyclone Trap launch" : "Sonic Boom hit", m.path, m.stim[0] ? m.stim : "none");
    return false;
}
// Momentum calls seen on this copy (diagnostic and template for the host's replay of a client's knock).
void* g_fnAirMom = nullptr;
void* g_fnTrapMom = nullptr;
float g_momScale[2] = {0.f, 0.f}, g_momDur[2] = {0.f, 0.f};
bool g_momSeen[2] = {false, false};
bool OnMomentumCall(void* self, void* func, void* parms) {
    if (!parms) return false;
    const int k = func == g_fnTrapMom ? 1 : 0;
    FVector d{};
    float sc = 0.f, du = 0.f;
    memcpy(&d, parms, 12);
    memcpy(&sc, static_cast<uint8_t*>(parms) + 12, 4);
    memcpy(&du, static_cast<uint8_t*>(parms) + 16, 4);
    if (!g_inKnockReplay) g_momSeen[k] = true, g_momScale[k] = sc, g_momDur[k] = du;
    static int said = 0;
    if (said++ < 30)
        Log("combat: %s on %s: direction %.2f,%.2f,%.2f scale %.1f duration %.2f%s", k ? "ApplySpringBoardMomentum" : "ApplyAirBlastMomentum",
            ObjectName(self).c_str(), d.X, d.Y, d.Z, sc, du, g_inKnockReplay ? " (replay of a client's hit)" : "");
    return false;
}
void OnKnockMsg(uint8_t from, const uint8_t* payload, size_t len) {
    if (len < sizeof(KnockMsg) || !IsHost()) return;
    KnockMsg m;
    memcpy(&m, payload, sizeof(m));
    if (m.ver != kWireVersion) return;
    m.path[sizeof(m.path) - 1] = m.stim[sizeof(m.stim) - 1] = 0;
    m.lowBone[sizeof(m.lowBone) - 1] = m.highBone[sizeof(m.highBone) - 1] = 0;
    ++g_recvKnock;
    void* e = FindObjectByPath(m.path);
    const wchar_t* fn = m.trap ? L"HitBySpringBoardTrap" : L"HitByAirBlast";
    const int sz = e ? FunctionParmsSize(e, fn) : -1;
    void* stim = m.stim[0] ? FindStimuliSet(m.stim) : nullptr;
    bool ok = false;
    if (e && !IsDeleted(e) && Prop<float>(e, "Health", 0.f) > 0.f && sz >= 60 && sz <= 96) {
        uint8_t parms[96] = {};
        memcpy(parms + 0, &m.loc, 12);
        memcpy(parms + 12, &m.nrm, 12);
        memcpy(parms + 24, &m.imp, 12);
        memcpy(parms + 36, &m.momentum, 4);
        FNameValue lo{}, hi{};
        if (m.lowBone[0]) {
            std::wstring w(m.lowBone, m.lowBone + strlen(m.lowBone));
            LookupName(w.c_str(), lo);
        }
        if (m.highBone[0]) {
            std::wstring w(m.highBone, m.highBone + strlen(m.highBone));
            LookupName(w.c_str(), hi);
        }
        memcpy(parms + 40, &lo, 8);
        memcpy(parms + 48, &hi, 8);
        memcpy(parms + 56, &stim, 4);
        g_inKnockReplay = true;
        ok = CallFunction(e, fn, parms, static_cast<size_t>(sz));
        // The push itself follows from the hit: the game makes its own Apply*Momentum call (seen in the log).
        g_inKnockReplay = false;
    }
    const FVector v = e ? Prop<FVector>(e, "Velocity", FVector{}) : FVector{};
    Log("combat: player %u's %s on %s (stimuli %s %s) -> made here %d (now physics %d, velocity %.0f,%.0f,%.0f)", from,
        m.trap ? "Cyclone Trap launch" : "Sonic Boom hit", m.path, m.stim[0] ? m.stim : "none", stim ? "found" : "-", ok,
        e ? static_cast<int>(Prop<uint8_t>(e, "Physics", 0)) : -1, v.X, v.Y, v.Z);
}

// Puppet weapons must never deal damage: the fire/attack clips we play on them carry
// AnimNotify_InitiateDamage, which ProcessEvents Weapon.InitiateDamage on the pawn's ActiveHoldable.
bool OnInitiateDamage(void* self, void* /*func*/, void* /*parms*/) {
    void* holder = PropPtr(self, "Holder");
    if (!holder) holder = PropPtr(self, "Owner");
    if (holder && PuppetOwnerOf(holder) >= 0) {
        ++g_blockedInitiate;
        if (g_verbose) Log("combat: blocked InitiateDamage on puppet weapon %s", ObjectName(self).c_str());
        return true;
    }
    return false;
}

bool PathEndsWith(void* fn, const char* tail) {
    const std::string p = ObjectPath(fn);
    const size_t n = strlen(tail);
    return p.size() >= n && p.compare(p.size() - n, n, tail) == 0;
}

void TryInstall(const LocalPlayer& p) {
    if (!EnsureScriptHook()) return;
    if (!g_fnTakeDamage) {
        FnLayout L;
        if (ResolveLayout(p.pawn, L"TakeDamage", L) && PathEndsWith(L.fn, "ShockPawn.TakeDamage")) {
            g_td = L;
            const char* need[] = {"DamageStimuli", "CritChance", "Damager", "HitLocation", "HitNormal",
                                  "HitImpulseDirection", "EffectEventName", "DamageAttenuation"};
            g_tdOk = true;
            for (const char* n : need) g_tdOk &= g_td.at(n) >= 0;
            g_fnTakeDamage = L.fn;
            HookScriptFunction(g_fnTakeDamage, &OnTakeDamage);
            HookScriptFunction(g_fnTakeDamage, &OnSisterFriendlyMachine);
            Log("combat: TakeDamage %p hooked, ParmsSize %#x (expect 0x50), Stimuli@%d Crit@%d Damager@%d HitLoc@%d "
                "Normal@%d Impulse@%d Effect@%d Atten@%d HiBone@%d LoBone@%d Melee@%d -> damage sync %s",
                g_fnTakeDamage, g_td.size, g_td.at("DamageStimuli"), g_td.at("CritChance"), g_td.at("Damager"),
                g_td.at("HitLocation"), g_td.at("HitNormal"), g_td.at("HitImpulseDirection"),
                g_td.at("EffectEventName"), g_td.at("DamageAttenuation"), g_td.at("HitHighBone"),
                g_td.at("HitLowBone"), g_td.at("WasMeleeAttack"), g_tdOk ? "ON" : "OFF (layout)");
        }
    }
    void* holdable = PropPtr(p.pawn, "ActiveHoldable");
    if (!g_fnUseAmmo && holdable && IsA(holdable, "PlayerWeapon")) {
        FnLayout L;
        if (ResolveLayout(holdable, L"UseAmmo", L) && PathEndsWith(L.fn, "PlayerWeapon.UseAmmo")) {
            g_useAmmo = L;
            g_fnUseAmmo = L.fn;
            HookScriptFunction(g_fnUseAmmo, &OnUseAmmo);
            Log("combat: PlayerWeapon.UseAmmo %p hooked (inAltFiring@%d)", g_fnUseAmmo, g_useAmmo.at("inAltFiring"));
        }
    }
    if (!g_fnInitiateDamage) {
        // From the local weapon, or from any puppet's weapon (AI weapons inherit the same function).
        void* weapon = holdable && IsA(holdable, "Weapon") ? holdable : nullptr;
        for (auto& r : RemotePlayers()) {
            if (weapon) break;
            void* w = PuppetActor(r.id) ? PropPtr(PuppetActor(r.id), "ActiveHoldable") : nullptr;
            if (w && IsA(w, "Weapon")) weapon = w;
        }
        if (!weapon && PuppetActor(200)) {
            void* w = PropPtr(PuppetActor(200), "ActiveHoldable");
            if (w && IsA(w, "Weapon")) weapon = w;
        }
        void* fn = weapon ? FindFunctionObject(weapon, L"InitiateDamage") : nullptr;
        if (fn && PathEndsWith(fn, "Weapon.InitiateDamage")) {
            g_fnInitiateDamage = fn;
            HookScriptFunction(fn, &OnInitiateDamage);
            Log("combat: Weapon.InitiateDamage %p hooked (puppet weapons blocked)", fn);
        }
    }
    if (!g_fnUseAbility) {
        void* hands = PropPtr(p.pawn, "Hands");
        void* fn = hands ? FindFunctionObject(hands, L"UseCurrentAbility") : nullptr;
        if (fn && PathEndsWith(fn, "Hands.UseCurrentAbility")) {
            g_fnUseAbility = fn;
            HookScriptFunction(fn, &OnUseAbility);
            Log("combat: Hands.UseCurrentAbility %p hooked", fn);
        }
    }
    if (!g_fnAirBlast || !g_fnTrapHit) {
        for (void* e : FindObjectsOfClass("ShockAI", "", 64)) {
            void* fa = e ? FindFunctionObject(e, L"HitByAirBlast") : nullptr;
            void* ft = e ? FindFunctionObject(e, L"HitBySpringBoardTrap") : nullptr;
            if (!g_fnAirBlast && fa && PathEndsWith(fa, "ShockAI.HitByAirBlast")) {
                g_fnAirBlast = fa;
                HookScriptFunction(fa, &OnKnockCall);
                Log("combat: ShockAI.HitByAirBlast %p hooked", fa);
            }
            if (!g_fnTrapHit && ft && PathEndsWith(ft, "ShockAI.HitBySpringBoardTrap")) {
                g_fnTrapHit = ft;
                HookScriptFunction(ft, &OnKnockCall);
                Log("combat: ShockAI.HitBySpringBoardTrap %p hooked", ft);
            }
            void* ma = e ? FindFunctionObject(e, L"ApplyAirBlastMomentum") : nullptr;
            void* mt = e ? FindFunctionObject(e, L"ApplySpringBoardMomentum") : nullptr;
            if (!g_fnAirMom && ma) g_fnAirMom = ma, HookScriptFunction(ma, &OnMomentumCall);
            if (!g_fnTrapMom && mt) g_fnTrapMom = mt, HookScriptFunction(mt, &OnMomentumCall);
            if (g_fnAirBlast && g_fnTrapHit) break;
        }
    }
    if (g_trigger.size < 0) {
        ResolveLayout(p.pawn, L"TriggerEffectEvent", g_trigger);
        ResolveLayout(p.pawn, L"UnTriggerEffectEvent", g_untrigger);
    }
    g_installed = g_fnTakeDamage && g_fnUseAmmo && g_fnUseAbility && g_fnInitiateDamage;
}

// ================================ local side: per frame ============================================
void PollLocalWeapon(const LocalPlayer& p, float dt) {
    g_kindPoll -= dt;
    g_kindRefresh -= dt;
    if (g_kindPoll > 0.f) return;
    g_kindPoll = 0.25f;
    void* holdable = PropPtr(p.pawn, "ActiveHoldable");
    const std::string cls = holdable ? ClassName(holdable) : std::string();
    int kind = g_forceKind >= 0 ? g_forceKind : KindOfWeaponClass(cls);
    const bool changed = kind != g_localKind || cls != g_localWeaponCls;
    if (!changed && g_kindRefresh > 0.f) return;
    g_kindRefresh = 3.f;
    if (changed) Log("combat: local weapon %s (%s)", cls.empty() ? "none" : cls.c_str(), KindName(kind));
    g_localKind = kind;
    g_localWeaponCls = cls;
    WeaponMsg m{};
    m.ver = kWireVersion;
    m.kind = static_cast<uint8_t>(kind);
    Copy(m.cls, sizeof(m.cls), cls);
    SendMsg(kMsgWeapon, &m, sizeof(m), kToAll, changed);
}

void FlushFire(const LocalPlayer& p) {
    if (!g_pendingFire.on) return;
    PendingFire f = g_pendingFire;
    g_pendingFire = PendingFire{};
    if (!ObjectAlive(f.weapon)) return;
    FireMsg m{};
    m.ver = kWireVersion;
    const std::string cls = ClassName(f.weapon);
    m.kind = static_cast<uint8_t>(g_forceKind >= 0 ? g_forceKind : KindOfWeaponClass(cls));
    m.alt = f.alt;
    Copy(m.cls, sizeof(m.cls), cls);
    const FVector ts = Prop<FVector>(f.weapon, "LastTraceFireStart", FVector{});
    const FVector te = Prop<FVector>(f.weapon, "LastTraceFireEnd", FVector{});
    const bool fresh = te.X != f.prevEnd.X || te.Y != f.prevEnd.Y || te.Z != f.prevEnd.Z;
    CameraView cam = ReadCamera();
    if (fresh && (te.X != 0.f || te.Y != 0.f)) {
        m.start = ts;
        m.end = te;
        m.hasEnd = 1;
    } else if (cam.valid) {
        constexpr float kU2R = 6.28318530718f / 65536.f;
        const float yaw = (cam.rotation.Yaw & 0xFFFF) * kU2R, pitch = (cam.rotation.Pitch & 0xFFFF) * kU2R;
        m.start = cam.location;
        m.end = FVector{cam.location.X + cosf(pitch) * cosf(yaw) * 2000.f,
                        cam.location.Y + cosf(pitch) * sinf(yaw) * 2000.f, cam.location.Z + sinf(pitch) * 2000.f};
        m.hasEnd = 1;
    } else {
        m.start = p.location;
    }
    SendMsg(kMsgFire, &m, sizeof(m), kToAll, false);
    g_lastFireSent = g_now;
    ++g_sentFire;
    if (g_verbose) Log("combat: shot %s (%s) -> sent", m.cls, KindName(m.kind));
}

void FlushHits() {
    if (g_pendingHits.empty()) return;
    std::vector<PendingHit> hits;
    hits.swap(g_pendingHits);
    const ULONGLONG nowMs = GetTickCount64();
    for (auto& h : hits) {
        if (!ObjectAlive(h.victim)) continue;
        if (!h.msg.stimSet[0] && Prop<float>(h.victim, "Health", h.before) > 0.f && nowMs - h.since < kDotHoldMs) {
            g_pendingHits.push_back(h);  // damage over time: keep summing
            continue;
        }
        // Shift 20 (7-Gauntlet 03:46-03:48): the guest's own copy of the escorted sister was suppressed (hidden,
        // frozen at an old spot, a replica stands in for her) but kept the host's object name; the guest's frag and
        // kerosene splash hit that copy and the host took about 100 hp off the real sister. A suppressed local
        // copy is not the host's actor: its hits are not sent.
        if (RepIsSuppressed(h.victim)) {
            static int said = 0;
            if (said++ < 20) Log("combat: hit on suppressed local copy %s (%s) not sent", ObjectPath(h.victim).c_str(), h.msg.stimSet);
            continue;
        }
        const float after = Prop<float>(h.victim, "Health", h.before);
        DamageMsg& m = h.msg;
        m.hits = h.hits;
        m.delta = h.before - after;
        if (m.delta < 0.f) m.delta = 0.f;  // healed in the same frame: send the effects only
        m.healthAfter = after;
        if (after <= 0.f) m.flags |= kDmgKilled;
        SendMsg(kMsgDamage, &m, sizeof(m), kToAll, true);
        ++g_sentDamage;
        static int dotSaid = 0;
        if (!m.stimSet[0] && !(m.flags & kDmgKilled) && dotSaid++ > 40) continue;  // damage-over-time sends: first 40 logged
        Log("combat: hit %s x%u with %s: -%.1f hp (%.1f left)%s -> sent (atten %.3f, crit %.2f%s)", m.path, m.hits, m.stimSet, m.delta, after,
            (m.flags & kDmgKilled) ? " KILLED" : "", m.atten, m.crit, (m.flags & kDmgMelee) ? ", melee" : "");
    }
}

// ================================ remote side ======================================================
bool PlayClip(void* pawn, const wchar_t* clip, int channel) {
    FNameValue n;
    if (!LookupName(clip, n)) return false;
    struct { FNameValue name; int32_t ret; } v{n, 0};
    if (!CallFunction(pawn, L"IsAnimationValid", &v, sizeof(v)) || !v.ret) return false;
    struct { int32_t channel; FNameValue anim; float easeIn; int32_t flags; int32_t ret; } a{
        channel, n, 0.08f, 1 /*smart ease out*/, 0};
    if (FunctionParmsSize(pawn, L"PlayAnimationOnChannelFlatEaseIn") != sizeof(a)) return false;
    return CallFunction(pawn, L"PlayAnimationOnChannelFlatEaseIn", &a, sizeof(a)) && a.ret != 0;
}

// First valid clip of the list, starting at a random entry.
bool PlayOneOf(void* pawn, std::initializer_list<const wchar_t*> clips, int channel, const wchar_t** played) {
    std::vector<const wchar_t*> v(clips);
    if (v.empty()) return false;
    const size_t start = static_cast<size_t>(rand()) % v.size();
    for (size_t i = 0; i < v.size(); ++i) {
        const wchar_t* c = v[(start + i) % v.size()];
        if (PlayClip(pawn, c, channel)) {
            if (played) *played = c;
            return true;
        }
    }
    return false;
}

// ---- aim pose while shooting (2026-12-22) -------------------------------------------------------------
// The user: "the animations while shooting bend the bodies over backwards". PI_Fire / PI_Fire_B / smg_fire are
// recoil deltas the native AI layers over its aim-pose tracker; played as whole-body clips (any channel) they
// twist the body ~180 degrees and pitch it back with the barrel at the ceiling. The AI's aim-pose sheets
// (PI_aimposes 1.667 s, smg_aimposes 1.5 s) hold an upright two-handed aim; each is a strip of poses, read off
// in game from the side: level at t=0, rising to steep up by upTo, level again at downFrom, steep down by
// downTo, blending in between. A shooting gun body now holds its sheet paused at the frame for the shooter's
// view pitch (~70 degrees = the end of the range), updated every frame. It eases out 0.5 s after the last shot
// once the shooter moves (a held full-body pose would freeze the walking legs), else after 3 s standing still
// (the idle clips hold the gun low: PI_Fidget_A_idle hangs the pistol along the leg, as on any native Splicer).
struct AimSheet {
    const wchar_t* clip;
    float level, upFrom, upTo, downFrom, downTo;
    float yawDeg;  // body turn so the gun points along the view (measured from the front, see CombatAimYawOffset)
};
AimSheet kPistolAim{L"PI_aimposes", 0.f, 0.f, 0.267f, 0.533f, 0.733f, -35.f};  // yaw: from the front at -30..-50
AimSheet kSmgAim{L"smg_aimposes", 0.f, 0.2f, 0.333f, 0.533f, 0.733f, -8.f};      // yaw: from the front at -20..+20
constexpr float kAimHoldSec = 0.5f;       // after the last shot, while the shooter moves
constexpr float kAimHoldStillSec = 3.0f;  // after the last shot, while the shooter stands still
float g_lastShotAt[256] = {};
constexpr float kAimFullDeg = 70.f;
bool g_aimPoses = true;  // !combat aim on|off

float AimSheetTime(const AimSheet& a, int32_t pitchU) {
    int32_t p = pitchU & 0xFFFF;
    if (p > 32768) p -= 65536;  // +up, -down
    const float deg = p * (360.f / 65536.f);
    float f = fabsf(deg) / kAimFullDeg;
    if (f > 1.f) f = 1.f;
    if (fabsf(deg) < 8.f) return a.level;
    return deg > 0 ? a.upFrom + (a.upTo - a.upFrom) * f : a.downFrom + (a.downTo - a.downFrom) * f;
}

bool AnimHandleCall(void* pup, const wchar_t* fn, int handle, float v, bool withFloat) {
    const int sz = FunctionParmsSize(pup, fn);
    if (sz < 4 || sz > 32) return false;
    uint8_t b[32] = {};
    memcpy(b, &handle, 4);
    if (withFloat && sz >= 8) memcpy(b + 4, &v, 4);
    return CallFunction(pup, fn, b, sz);
}

bool g_testPitchSet = false;  // !combat aimpitch <deg>|off: the test body's aim pitch (camera stays put)
float g_testPitchDeg = 0.f;
int32_t ShooterPitch(uint8_t id) {
    if (g_testPitchSet && id == 200) return static_cast<int32_t>(g_testPitchDeg * 65536.f / 360.f) & 0xFFFF;
    for (auto& r : RemotePlayers())
        if (r.id == id) return r.rotation.Pitch;
    const CameraView cam = ReadCamera();  // the test body (!puppettest) aims where this copy looks
    return cam.valid ? cam.rotation.Pitch : 0;
}

void EndAimPose(PuppetFx& fx, const char* why) {
    if (fx.aimHandle && fx.aimPup && ObjectAlive(fx.aimPup)) {
        const bool ok = AnimHandleCall(fx.aimPup, L"FlatEaseOutAnimation", fx.aimHandle, 0.2f, true) ||
                        AnimHandleCall(fx.aimPup, L"StopAnimation", fx.aimHandle, 0.f, false);
        if (g_verbose) Log("combat: aim pose ends (%s): ease out %d", why, ok);
    }
    fx.aimHandle = 0;
    fx.aimPup = nullptr;
    fx.aimSheet = nullptr;
}

// True when a gun body now holds its aim pose (else the caller plays the old attack clip).
bool HoldAimPose(uint8_t id, void* pup) {
    if (!g_aimPoses) return false;
    const std::string cls = ClassName(pup);
    if (cls.find("MeleeThug") != std::string::npos) return false;  // no aim sheet: the swing clips stay upright
    const AimSheet* sheet = (cls.find("SMG") != std::string::npos || cls.find("MachineGun") != std::string::npos) ? &kSmgAim : &kPistolAim;
    PuppetFx& fx = g_puppetFx[id];
    g_lastShotAt[id] = g_now;
    fx.aimUntil = g_now + kAimHoldStillSec;
    if (fx.aimHandle && fx.aimPup == pup && fx.aimSheet == sheet) return true;
    if (fx.aimHandle) EndAimPose(fx, "body or sheet changed");
    FNameValue n;
    if (!LookupName(sheet->clip, n)) return false;
    struct { FNameValue name; int32_t ret; } v{n, 0};
    if (!CallFunction(pup, L"IsAnimationValid", &v, sizeof(v)) || !v.ret) return false;
    struct { int32_t channel; FNameValue anim; float easeIn; int32_t flags; int32_t ret; } a{g_fireChannel, n, 0.12f, 4 /*pause at end*/, 0};
    if (!CallFunction(pup, L"PlayAnimationOnChannelFlatEaseIn", &a, sizeof(a)) || !a.ret) return false;
    fx.aimHandle = a.ret;
    fx.aimPup = pup;
    fx.aimSheet = sheet;
    AnimHandleCall(pup, L"SetAnimationPlaybackRate", a.ret, 0.f, true);
    AnimHandleCall(pup, L"SetAnimationCurrentTime", a.ret, AimSheetTime(*sheet, ShooterPitch(id)), true);
    if (g_verbose) Log("combat: puppet %u holds aim pose %ls (handle %d)", id, sheet->clip, a.ret);
    return true;
}

}  // namespace
int CombatAimYawOffset(unsigned char id) {
    auto it = g_puppetFx.find(id);
    if (it == g_puppetFx.end() || !it->second.aimHandle || !it->second.aimSheet) return 0;
    return static_cast<int>(it->second.aimSheet->yawDeg * 65536.f / 360.f);
}
namespace {
void UpdateAimPoses() {
    for (auto& kv : g_puppetFx) {
        PuppetFx& fx = kv.second;
        if (!fx.aimHandle) continue;
        if (!fx.aimPup || !ObjectAlive(fx.aimPup) || PuppetActor(kv.first) != fx.aimPup) {
            fx.aimHandle = 0;
            fx.aimPup = nullptr;
            fx.aimSheet = nullptr;
            continue;
        }
        float speed = 0.f;
        for (auto& r : RemotePlayers())
            if (r.id == kv.first) speed = sqrtf(r.velocity.X * r.velocity.X + r.velocity.Y * r.velocity.Y);
        if (g_now > fx.aimUntil || (speed > 60.f && g_now > g_lastShotAt[kv.first] + kAimHoldSec)) {
            EndAimPose(fx, speed > 60.f ? "moving, no shots for 0.5 s" : "standing, no shots for 3 s");
            continue;
        }
        AnimHandleCall(fx.aimPup, L"SetAnimationCurrentTime", fx.aimHandle, AimSheetTime(*fx.aimSheet, ShooterPitch(kv.first)), true);
    }
}

bool PlayAttackClip(void* pup, bool melee, bool cast) {
    if (!g_fireAnims) return false;
    if (!g_fnInitiateDamage || !ScriptHookInstalled()) {
        static bool warned = false;
        if (!warned) Log("combat: InitiateDamage block not installed yet; not playing attack clips on puppets");
        warned = true;
        return false;
    }
    const std::string cls = ClassName(pup);
    const wchar_t* played = nullptr;
    bool ok = false;
    if (cast) ok = PlayOneOf(pup, {L"AS_FireballThrow_A", L"AS_FireballThrow_B", L"MG_throwGrenade"}, g_fireChannel, &played);
    if (!ok) {
        if (cls.find("MeleeThug") != std::string::npos) {
            ok = PlayOneOf(pup, {L"ME_attackMelee_A", L"ME_attackMelee_B"}, g_fireChannel, &played);
        } else if (cls.find("SMG") != std::string::npos || cls.find("MachineGun") != std::string::npos) {
            ok = (melee || cast) ? PlayOneOf(pup, {L"smg_AttackMelee_A", L"smg_AttackMelee_B", L"smg_AttackMelee_C"},
                                             g_fireChannel, &played)
                                 : PlayOneOf(pup, {L"smg_fire"}, g_fireChannel, &played);
        } else {
            ok = (melee || cast) ? PlayOneOf(pup, {L"PI_AttackMelee_A", L"PI_AttackMelee_B"}, g_fireChannel, &played)
                                 : PlayOneOf(pup, {L"PI_Fire", L"PI_Fire_B"}, g_fireChannel, &played);
        }
    }
    if (g_verbose) Log("combat: puppet %s clip %ls on channel %d -> %d", cls.c_str(), played ? played : L"-", g_fireChannel, ok);
    return ok;
}

bool TriggerFx(void* actor, const wchar_t* event, const FNameValue& tag, bool on) {
    FNameValue ev;
    if (!LookupName(event, ev)) return false;
    const FnLayout& L = on ? g_trigger : g_untrigger;
    if (L.size <= 0) return false;
    std::vector<uint8_t> buf(L.size, 0);
    if (on) {
        Put(buf, L, "EffectEvent", ev);
        Put(buf, L, "EventLocation", Loc(actor));
        Put(buf, L, "EventRotation", Rot(actor));
        Put(buf, L, "ReferenceTag", tag);
        return CallFunction(actor, L"TriggerEffectEvent", buf.data(), buf.size());
    }
    Put(buf, L, "EffectEvent", ev);
    Put(buf, L, "ReferenceTag", tag);
    return CallFunction(actor, L"UnTriggerEffectEvent", buf.data(), buf.size());
}

void PlayFireVisuals(uint8_t id, int kind, bool hasEnd, const FVector& end) {
    void* pup = PuppetActor(id);
    if (!pup || !ObjectAlive(pup)) return;
    PuppetFx& fx = g_puppetFx[id];
    const bool melee = kind == kPuppetWeaponMelee;
    if (!melee && kind != kPuppetWeaponCamera && HoldAimPose(id, pup)) {
        fx.lastAnim = g_now;
    } else if (g_now - fx.lastAnim > 0.3f && PlayAttackClip(pup, melee, false)) {
        fx.lastAnim = g_now;
    }
    if (!g_fireFx || melee || kind == kPuppetWeaponCamera) return;
    void* weapon = PropPtr(pup, "ActiveHoldable");
    if (!weapon || !ObjectAlive(weapon) || !IsA(weapon, "Weapon")) return;
    void* ammo = PropPtr(weapon, "CurrentAmmoSelection");
    FNameValue tag{};
    if (ammo) Rd(A(ammo) + 0x28, tag);  // UObject.Name of the ammo class, as PlayerWeapon passes it
    if (fx.untriggerWeapon && ObjectAlive(fx.untriggerWeapon)) TriggerFx(fx.untriggerWeapon, L"Fired", fx.untriggerTag, false);
    const bool a = TriggerFx(weapon, L"Fired", tag, true);
    const bool b = TriggerFx(weapon, L"FiredSound", tag, true);
    fx.untriggerWeapon = weapon;
    fx.untriggerTag = tag;
    fx.untriggerAt = g_now + 0.12f;
    bool c = false, d = false;
    {
        struct { FNameValue ammo; } r{tag};
        if (FunctionParmsSize(weapon, L"RunOnFiredEmitters") == sizeof(r))
            c = CallFunction(weapon, L"RunOnFiredEmitters", &r, sizeof(r));
    }
    if (hasEnd) {
        struct { FNameValue ammo; FVector s, e; } t{tag, Loc(weapon), end};
        if (FunctionParmsSize(weapon, L"RunTracerEmitters") == sizeof(t))
            d = CallFunction(weapon, L"RunTracerEmitters", &t, sizeof(t));
    }
    if (g_verbose)
        Log("combat: puppet %u weapon %s ammo %s: Fired=%d FiredSound=%d emitters=%d tracer=%d", id,
            ClassName(weapon).c_str(), NameText(tag).c_str(), a, b, c, d);
}

void PlayCastVisuals(uint8_t id, const std::string& ability) {
    void* pup = PuppetActor(id);
    if (!pup || !ObjectAlive(pup)) return;
    PuppetFx& fx = g_puppetFx[id];
    if (g_now - fx.lastAnim > 0.3f && PlayAttackClip(pup, false, true)) fx.lastAnim = g_now;
    Log("combat: player %u cast %s (puppet animation only; effects on targets come with the damage)", id,
        ability.c_str());
}

void UpdatePuppetFx() {
    UpdateAimPoses();
    for (auto& kv : g_puppetFx) {
        PuppetFx& fx = kv.second;
        if (fx.untriggerWeapon && g_now >= fx.untriggerAt) {
            if (ObjectAlive(fx.untriggerWeapon)) TriggerFx(fx.untriggerWeapon, L"Fired", fx.untriggerTag, false);
            fx.untriggerWeapon = nullptr;
        }
    }
}

void* FindEnemy(const std::string& path) {
    if (void* r = RepFindByHostPath(path)) return r;  // rep.cpp: our replica of that host enemy
    auto it = g_pathCache.find(path);
    if (it != g_pathCache.end()) {
        if (ObjectAlive(it->second) && ObjectPath(it->second) == path) return it->second;
        g_pathCache.erase(it);
    }
    auto miss = g_pathMiss.find(path);
    if (miss != g_pathMiss.end() && g_now - miss->second < 2.f) return nullptr;  // full scans are costly
    void* obj = FindObjectByPath(path);
    if (obj && IsA(obj, "ShockPawn")) {
        g_pathCache[path] = obj;
        g_pathMiss.erase(path);
        return obj;
    }
    if (miss == g_pathMiss.end()) CapMap(g_pathMiss, 4096);  // paths come from the wire
    g_pathMiss[path] = g_now;
    return nullptr;
}

// DamageStimuliSet objects by StimuliSetName. Sets are cached per name; a miss rescans GObjects at
// most every 2 s, then asks DamageStimuliSet.GetDamageStimuliSet(name) (static) to create it.
void ScanStimuliSets() {
    void* cls = FindLoadedClass("DamageStimuliSet");
    if (!cls) return;
    const uintptr_t base = ExeBase();
    uintptr_t data = 0;
    int32_t num = 0;
    if (!Rd(base + kRvaGObjData, data) || !Rd(base + kRvaGObjNum, num)) return;
    int found = 0;
    for (int32_t i = 0; i < num; ++i) {
        uintptr_t obj = 0, c = 0;
        if (!Rd(data + i * 4, obj) || !obj || !Rd(obj + 0x30, c)) continue;
        bool isSet = false;
        for (int depth = 0; c && depth < 8; ++depth) {
            if (c == A(cls)) {
                isSet = true;
                break;
            }
            uintptr_t s = 0;
            if (!Rd(c + 0x40, s)) break;
            c = s;
        }
        if (!isSet) continue;
        void* o = reinterpret_cast<void*>(obj);
        const std::string n = NameText(Prop<FNameValue>(o, "StimuliSetName", FNameValue{}));
        if (!g_anyStimSet) g_anyStimSet = o;
        if (n.empty() || n == "None") continue;
        if (!g_stimCache.count(n)) g_stimCache[n] = o;
        ++found;
    }
    if (g_verbose) Log("combat: stimuli scan found %d named sets (%u cached)", found, static_cast<unsigned>(g_stimCache.size()));
}

void* FindStimuliSet(const std::string& name) {
    if (name.empty() || name == "None") return nullptr;
    auto it = g_stimCache.find(name);
    if (it != g_stimCache.end()) {
        // PvP matrix 2026-12-22: after a same-map reload the cached address held a TexturePanner, and OnKilled with
        // it as the stimuli faulted (exe+0x7256cd). Alive is not enough: it must still be a DamageStimuliSet.
        if (ObjectAlive(it->second) && IsA(it->second, "DamageStimuliSet")) return it->second;
        g_stimCache.erase(it);
    }
    if (g_now - g_lastStimScan > 2.f) {
        g_lastStimScan = g_now;
        ScanStimuliSets();
        it = g_stimCache.find(name);
        if (it != g_stimCache.end()) return it->second;
    }
    if (g_anyStimSet && !(ObjectAlive(g_anyStimSet) && IsA(g_anyStimSet, "DamageStimuliSet"))) g_anyStimSet = nullptr;
    if (g_anyStimSet) {
        struct { FNameValue name; void* ret; } q{NameFromText(name), nullptr};
        if (q.name.index && FunctionParmsSize(g_anyStimSet, L"GetDamageStimuliSet") == sizeof(q) &&
            CallFunction(g_anyStimSet, L"GetDamageStimuliSet", &q, sizeof(q)) && q.ret && IsA(q.ret, "DamageStimuliSet")) {
            g_stimCache[name] = q.ret;
            return q.ret;
        }
    }
    return nullptr;
}

bool ReplayTakeDamage(void* victim, void* stim, void* damager, const DamageMsg& m) {
    ModDamageScope scope("a hit replayed from another copy");
    if (g_td.size <= 0 || !stim) return false;
    std::vector<uint8_t> buf(g_td.size, 0);
    Put(buf, g_td, "DamageStimuli", stim);
    Put(buf, g_td, "CritChance", m.crit);
    Put(buf, g_td, "Damager", damager);
    Put(buf, g_td, "HitLocation", m.hitLoc);
    Put(buf, g_td, "HitNormal", m.hitNormal);
    Put(buf, g_td, "HitImpulseDirection", m.impulse);
    Put(buf, g_td, "EffectEventName", NameFromText(Str(m.effect, sizeof(m.effect))));
    Put(buf, g_td, "DamageAttenuation", m.atten);
    Put(buf, g_td, "HitHighBone", NameFromText(Str(m.highBone, sizeof(m.highBone))));
    Put(buf, g_td, "HitLowBone", NameFromText(Str(m.lowBone, sizeof(m.lowBone))));
    Put(buf, g_td, "WasMeleeAttack", static_cast<uint32_t>((m.flags & kDmgMelee) ? 1 : 0));
    ScopedNoScriptHooks quiet;  // our own TakeDamage hook must not send this back out
    return CallFunction(victim, L"TakeDamage", buf.data(), buf.size());
}

// Who damaged which enemy, when (this copy's own record: kill credit in Horde uses it, not a claim on the wire).
std::map<std::pair<void*, uint8_t>, DWORD> g_damagedBy;
void NoteDamageBy(void* enemy, uint8_t player) {
    const auto key = std::make_pair(enemy, player);
    if (!g_damagedBy.count(key)) CapMap(g_damagedBy, 8192);
    g_damagedBy[key] = GetTickCount();
}

void ApplyRemoteDamage(uint8_t from, const DamageMsg& m) {
    if (!g_applyDamage) return;
    const std::string path = Str(m.path, sizeof(m.path));
    void* victim = FindEnemy(path);
    if (!victim) {
        Log("combat: player %u hit %s, but it is not in this world", from, path.c_str());
        return;
    }
    if (IsDeleted(victim)) return;
    const int offHp = FindPropertyOffset(victim, "Health");
    float hp = Prop<float>(victim, "Health", -1.f);
    if (offHp < 0 || hp <= 0.f) {
        if (g_verbose) Log("combat: player %u hit %s, already dead here", from, path.c_str());
        return;
    }
    void* pup = PuppetActor(from);
    if (pup && !ObjectAlive(pup)) pup = nullptr;
    // Cheap sanity checks (co-op cheating is accepted; only impossible claims go): real numbers within a weapon's
    // reach, and an enemy near the claimant's body here.
    {
        const char* why = nullptr;
        if (!PlausibleCoopDamage(m.delta, m.crit, m.atten, m.hits)) why = "impossible damage numbers";
        if (!why && pup) {
            const FVector a = Loc(pup), b = Loc(victim);
            const float dx = a.X - b.X, dy = a.Y - b.Y, dz = a.Z - b.Z;
            const float reach = (m.flags & kDmgMelee) ? kCoopMeleeRange : kCoopClaimRange;
            if (dx * dx + dy * dy + dz * dz > reach * reach) why = (m.flags & kDmgMelee) ? "melee out of reach" : "enemy too far away";
        }
        if (why) {
            static RejectLog rejects;
            uint32_t n = 0;
            if (rejects.Note(from, GetTickCount(), n)) Log("combat: refused %u damage claim(s) from player %u (%s)", n, from, why);
            return;
        }
    }
    NoteDamageBy(victim, from);
    const std::string stimName = Str(m.stimSet, sizeof(m.stimSet));
    void* stim = FindStimuliSet(stimName);
    const bool killed = (m.flags & kDmgKilled) != 0;
    const int offFlag = FindPropertyOffset(victim, "bDoNotTakeAnyDamage");  // ShockPawn bit 0x2 at 0x74C
    const bool flagOk = offFlag == 0x74C;
    bool replayed = false, hostDamage = false;
    const char* how = "health only";
    if (stim && pup) {
        if (killed && g_killOnReplay) {
            // Lethal hit: let the engine's own damage path kill it (death anim/ragdoll from this hit).
            Wr(A(victim) + offHp, hp < 0.5f ? hp : 0.5f);
            replayed = ReplayTakeDamage(victim, stim, pup, m);
            how = "lethal replay";
            // LAN test, Horde: the engine ignored the Splicer-body damager and the enemy stayed
            // at 0.5 hp forever. Kill it through CombatKillPawn (stimuli prime, OnKilled fallback).
            if (Prop<float>(victim, "Health", 0.f) > 0.f) {
                const bool dead = CombatKillPawn(victim, stimName.c_str());
                how = dead ? "lethal replay, then forced kill" : "lethal replay, forced kill FAILED";
            }
        } else if (flagOk && m.delta <= 0.01f && EnemyReplicationActive() && IsHost()) {
            // Host-run enemies: the shooter's copy lost nothing (LAN test, Horde: a replica that
            // ignored damage made the host's enemy invincible). The host's own engine decides.
            uint32_t bits = 0;
            Rd(A(victim) + offFlag, bits);
            Wr(A(victim) + offFlag, bits & ~0x2u);
            replayed = ReplayTakeDamage(victim, stim, pup, m);
            Wr(A(victim) + offFlag, bits);
            how = "host damage (shooter's copy lost none)";
            hostDamage = true;
            // Splicer-on-Splicer damage is ignored by the engine (the damager is the shooter's
            // Splicer body). Then take the stimuli set's own amounts (LAN test: still invincible).
            const float now = Prop<float>(victim, "Health", hp);
            // 2026-12-25 (7-BossFight): Fontaine's own damage floor held him at 1.0 hp (he goes back to his chair to be
            // drained); this fallback then "killed" him with OnKilled and Event_AtlasDeath ran the ending. A refusal at
            // a 1-2 hp floor, or by Fontaine, is the game's rule, not Splicer-on-Splicer immunity: no forced damage.
            const bool scriptedFloor = hp <= 2.f || IsA(victim, "Atlas");
            if (now >= hp - 0.01f && scriptedFloor) {
                static int said = 0;
                if (said++ < 20) Log("combat: %s refused the hit at %.1f hp (scripted floor or Fontaine): no forced damage", path.c_str(), hp);
            }
            if (now >= hp - 0.01f && !scriptedFloor) {
                float sum = 0.f;
                const int offArr = FindPropertyOffset(stim, "Stimulus");
                uintptr_t data = 0;
                int32_t num = 0;
                if (offArr >= 0 && Rd(A(stim) + offArr, data) && Rd(A(stim) + offArr + 4, num) && num > 0 && num <= 64)
                    for (int i = 0; i < num; ++i) {
                        float a = 0.f;
                        if (Rd(data + i * 12 + 4, a) && a > 0.f && a < 10000.f) sum += a;
                    }
                const float dmg = sum * (m.atten > 0.f ? m.atten : 1.f) * (m.hits ? m.hits : 1);
                if (dmg > 0.f) {
                    if (hp - dmg <= 0.f) {
                        Wr(A(victim) + offHp, 0.5f);
                        ReplayTakeDamage(victim, stim, pup, m);
                        if (Prop<float>(victim, "Health", 1.f) > 0.f) CombatKillPawn(victim, stimName.c_str());
                        how = "host damage from stimuli (lethal)";
                    } else {
                        Wr(A(victim) + offHp, hp - dmg);
                        how = "host damage from stimuli";
                    }
                }
            }
        } else if (flagOk) {
            uint32_t bits = 0;
            Rd(A(victim) + offFlag, bits);
            Wr(A(victim) + offFlag, bits | 0x2u);
            replayed = ReplayTakeDamage(victim, stim, pup, m);
            uint32_t now = 0;
            Rd(A(victim) + offFlag, now);
            Wr(A(victim) + offFlag, (now & ~0x2u) | (bits & 0x2u));
            how = "effects replay";
        }
    }
    const float after = Prop<float>(victim, "Health", hp);
    if (!(killed && g_killOnReplay && replayed) && !(hostDamage && replayed)) {
        // Apply exactly the shooter's loss. Non-lethal hits keep at least 1 hp here; a kill that
        // could not be replayed is left at 1 hp for the death sync (M5) to finish.
        float target = after - m.delta;
        if (target < 1.f) target = after < 1.f ? after : 1.f;
        if (killed && !g_killOnReplay) target = after < 1.f ? after : 1.f;
        Wr(A(victim) + offHp, target);
    }
    // 2026-12-25 plasmid tests: Hypnotize Big Daddy cast by a client hit the host's Big Daddy with the caster's body as
    // damager, which the game does not take for a player: the Big Daddy stayed neutral on the host (friendly only on the
    // caster's replica) and was even told the caster attacked it. Now the host starts the protection itself, for the
    // caster's body, and a hypnotize hit never makes the caster an attacker.
    const bool hypno = stimName.find("SummonProtector") != std::string::npos;
    if (hypno && pup && IsA(victim, "Protector") && Prop<float>(victim, "Health", 0.f) > 0.f) {
        const bool was = (Prop<uint32_t>(victim, "bProtectingPlayer", 0) & 1) != 0;
        uint8_t bp[8] = {};
        memcpy(bp, &pup, 4);
        const int bsz = FunctionParmsSize(victim, L"BeginProtectingPlayer");
        bool ok = false;
        if (bsz >= 4 && bsz <= 8) ok = CallFunction(victim, L"BeginProtectingPlayer", bp, static_cast<size_t>(bsz));
        Log("combat: player %u hypnotized %s: BeginProtectingPlayer(%s) -> %d (was protecting %d, now %d, disposition %d)", from, path.c_str(),
            ObjectName(pup).c_str(), ok, was, (Prop<uint32_t>(victim, "bProtectingPlayer", 0) & 1) != 0, Prop<uint8_t>(victim, "DispositionToPlayer", 0));
    }
    if (pup && g_addAttacker && !hypno && Prop<float>(victim, "Health", 0.f) > 0.f) {
        void* a = pup;
        if (FunctionParmsSize(victim, L"AddIntentionalAttacker") == sizeof(a)) {
            ScopedNoScriptHooks quiet;
            CallFunction(victim, L"AddIntentionalAttacker", &a, sizeof(a));
        }
    }
    ++g_appliedDamage;
    Log("combat: player %u hit %s with %s (%s): %.1f -> %.1f hp (sender lost %.1f, %.1f left)%s; damager %s", from,
        path.c_str(), stimName.c_str(), replayed ? how : (stim ? (pup ? "no flag, health only" : "no puppet, health only")
                                                                  : "unknown stimuli set, health only"),
        hp, Prop<float>(victim, "Health", -1.f), m.delta, m.healthAfter, killed ? " KILLED" : "",
        pup ? ObjectName(pup).c_str() : "none");
}

// ---- message handlers (game thread) ----
void OnWeaponMsg(uint8_t from, const uint8_t* payload, size_t len) {
    if (len < sizeof(WeaponMsg)) return;
    WeaponMsg m;
    memcpy(&m, payload, sizeof(m));
    if (m.ver != kWireVersion) return;
    static std::map<uint8_t, int> last;
    auto it = last.find(from);
    if (it == last.end() || it->second != m.kind)
        Log("combat: player %u now holds %s (%s)", from, Str(m.cls, sizeof(m.cls)).c_str(), KindName(m.kind));
    last[from] = m.kind;
    SetPuppetWeaponKind(from, m.kind);
    SetPuppetWeaponClass(from, Str(m.cls, sizeof(m.cls)));  // exact model on the body (puppets.cpp)
}

void OnFireMsg(uint8_t from, const uint8_t* payload, size_t len) {
    if (len < sizeof(FireMsg)) return;
    FireMsg m;
    memcpy(&m, payload, sizeof(m));
    if (m.ver != kWireVersion) return;
    ++g_recvFire;
    if (g_verbose) Log("combat: player %u fired %s", from, Str(m.cls, sizeof(m.cls)).c_str());
    PlayFireVisuals(from, m.kind, m.hasEnd != 0, m.end);
}

void OnCastMsg(uint8_t from, const uint8_t* payload, size_t len) {
    if (len < sizeof(CastMsg)) return;
    CastMsg m;
    memcpy(&m, payload, sizeof(m));
    if (m.ver != kWireVersion) return;
    ++g_recvCast;
    PlayCastVisuals(from, Str(m.ability, sizeof(m.ability)));
}

void OnDamageMsg(uint8_t from, const uint8_t* payload, size_t len) {
    if (len < sizeof(DamageMsg)) return;
    DamageMsg m;
    memcpy(&m, payload, sizeof(m));
    if (m.ver != kWireVersion) return;
    ++g_recvDamage;
    if (!g_tdOk) {
        Log("combat: damage from player %u ignored: TakeDamage layout not resolved yet", from);
        return;
    }
    ApplyRemoteDamage(from, m);
}

struct SwingTest {
    void* victim = nullptr;  // waiting for the result
    float before = 0.f, at = 0.f;
    std::string weapon;
    void* target = nullptr;  // kept between swings (same enemy each time)
    float callAt = 0.f;      // InitiateDamage due (after the move and the view turn took effect)
};
void SwingPlace(void* pawn, void* enemy, bool move) {
    const FVector e = Loc(enemy);
    FVector me = Loc(pawn);
    if (move) {
        FVector dir{me.X - e.X, me.Y - e.Y, 0.f};
        const float len = sqrtf(dir.X * dir.X + dir.Y * dir.Y);
        dir = len > 1.f ? FVector{dir.X / len, dir.Y / len, 0.f} : FVector{1.f, 0.f, 0.f};
        me = {e.X + dir.X * 70.f, e.Y + dir.Y * 70.f, e.Z + 10.f};
        MoveActorTo(pawn, me, false);
        me = Loc(pawn);
    }
    const float dx = e.X - me.X, dy = e.Y - me.Y, dz = (e.Z + 20.f) - (me.Z + 60.f);
    FRotator r{};
    r.Yaw = static_cast<int32_t>(atan2f(dy, dx) * 32768.f / 3.14159265f) & 0xFFFF;
    r.Pitch = static_cast<int32_t>(atan2f(dz, sqrtf(dx * dx + dy * dy)) * 32768.f / 3.14159265f) & 0xFFFF;
    SetViewRotation(r);
}
SwingTest g_swing;  // "!combat approach" + "!combat swing" (per-player tonic test, 2026-12-24)

void CombatFrame(float dt) {
    if (TravelFrozen()) return;
    PERF_SCOPE("combat");
    g_now += dt;
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn) return;
    // Map + level object (Actor.XLevel +0xFC): a same-map reload (PvP restart) also invalidates every cached object.
    std::string map = CurrentMapName();
    {
        uintptr_t xl = 0;
        Rd(A(p.pawn) + 0xFC, xl);
        char b[24];
        snprintf(b, sizeof(b), "@%08X", static_cast<unsigned>(xl));
        map += b;
    }
    if (map != g_map) {
        g_map = map;
        g_pendingHits.clear();
        g_pendingFire = PendingFire{};
        g_puppetFx.clear();
        g_pathCache.clear();
        g_pathMiss.clear();
        g_stimCache.clear();
        g_anyStimSet = nullptr;
        g_localKind = -1;
    }
    static float installIn = 0.f;
    installIn -= dt;
    if (!g_installed && installIn <= 0.f) {
        installIn = 1.f;
        TryInstall(p);
    }
    PollLocalWeapon(p, dt);
    if (g_swing.callAt > 0.f && g_now >= g_swing.callAt) {
        g_swing.callAt = 0.f;
        void* t = g_swing.target;
        void* w = GetObjectProp(p.pawn, "ActiveHoldable");
        if (t && ObjectAlive(t) && w) {
            SwingPlace(p.pawn, t, false);
            g_swing.victim = t;
            g_swing.before = Prop<float>(t, "Health", -1.f);
            g_swing.at = g_now + 0.4f;
            g_swing.weapon = ClassName(w);
            struct { FNameValue ev; } parm{};
            const int sz = FunctionParmsSize(w, L"InitiateDamage");
            const bool ok = sz == static_cast<int>(sizeof(parm)) && CallFunction(w, L"InitiateDamage", &parm, sizeof(parm));
            Log("combat: swing %s at %s (%.0f uu): InitiateDamage parms %d -> %d", g_swing.weapon.c_str(), ObjectName(t).c_str(),
                sqrtf((Loc(t).X - Loc(p.pawn).X) * (Loc(t).X - Loc(p.pawn).X) + (Loc(t).Y - Loc(p.pawn).Y) * (Loc(t).Y - Loc(p.pawn).Y)), sz, ok);
        } else {
            Log("combat: swing: target gone or nothing held");
        }
    }
    if (g_swing.victim && g_now >= g_swing.at) {  // "!combat swing": log what the real hit took
        void* v = g_swing.victim;
        g_swing.victim = nullptr;
        const float after = ObjectAlive(v) ? Prop<float>(v, "Health", -1.f) : -1.f;
        void* lvl = v ? PropPtr(v, "Level") : nullptr;
        Log("combat: swing result %s: health %.2f -> %.2f, LOST %.2f (held %s); FrozenHealth %.1f FrozenUntil %.1f now %.1f state %s",
            ObjectName(v).c_str(), g_swing.before, after, g_swing.before - after, g_swing.weapon.c_str(), Prop<float>(v, "FrozenHealth", -1.f),
            Prop<float>(v, "FrozenUntil", -1.f), lvl ? Prop<float>(lvl, "TimeSeconds", -1.f) : -1.f,
            NameText(Prop<FNameValue>(v, "CurrentAcquiredState", FNameValue{})).c_str());
    }
    FlushFire(p);
    FlushHits();
    UpdatePuppetFx();
}

// Testing: the remote player whose puppet the debug commands use (first remote, else the
// !puppettest fake player 200).
uint8_t TestPuppetId() {
    for (auto& r : RemotePlayers())
        if (PuppetActor(r.id)) return r.id;
    return 200;
}
}  // namespace

void* CombatStimuliSet(const char* name, void* pawn) {
    g_lastStimScan = -100.f;
    void* s = FindStimuliSet(name);
    if (s && ObjectName(s) != "None") return s;
    return pawn ? PvpStimuliSet(pawn, name) : nullptr;
}

bool CombatKillPawn(void* victim, const char* stimuliSet, bool directOnKilled) {
    if (!victim || g_td.size <= 0) return false;
    if (!ActorLive(victim) || !IsA(victim, "Pawn")) {
        Log("combat: kill %p refused: not a live pawn of this level (stale pointer?)", victim);
        return false;
    }
    // LAN test: the lookup can return a placeholder set named "None" that deals no damage. Try
    // several real sets and use the first that resolves to a properly named object.
    void* stim = nullptr;
    const char* names[] = {stimuliSet, "StandardBulletStimuliSet", "MachineGunStandardBulletStimuliSet",
                           "WrenchAmmoStimuliSet", "BuckShotStimuliSet"};
    g_lastStimScan = -100.f;  // allow a fresh scan now
    for (const char* n : names) {
        if (!n || !*n) continue;
        void* s = FindStimuliSet(n);
        if (s && ObjectName(s) != "None") {
            stim = s;
            break;
        }
    }
    // Same lookup PvP uses for player hits (LevelInfo template cache + Clone), which works on
    // machines where the scan finds nothing.
    for (const char* n : names) {
        if (stim) break;
        if (n && *n) stim = PvpStimuliSet(victim, n);
    }
    if (!stim) {
        // LevelInfo's stimuli template cache stays empty until something takes damage. A harmless
        // simple-damage call (bDoNotTakeAnyDamage still set) makes the engine fill it.
        ScopedNoScriptHooks quiet;
        struct { uint8_t type; uint8_t pad[3]; float amount; float chance; void* damager; } d{8, {}, 0.01f, 0.f, nullptr};
        CallFunction(victim, L"TakeSimpleDamage", &d, sizeof(d));
        for (const char* n : names) {
            if (stim) break;
            if (n && *n) stim = PvpStimuliSet(victim, n);
        }
    }
    if (!stim) Log("combat: kill pawn %s: no usable stimuli set", ObjectName(victim).c_str());
    const int offHp = FindPropertyOffset(victim, "Health");
    const int offFlag = FindPropertyOffset(victim, "bDoNotTakeAnyDamage");
    if (!stim || offHp < 0) return false;
    if (offFlag >= 0) {
        uint32_t bits = 0;
        Rd(A(victim) + offFlag, bits);
        Wr(A(victim) + offFlag, bits & ~0x2u);
    }
    Wr(A(victim) + offHp, 0.5f);
    DamageMsg m{};
    m.atten = 1.f;
    // PvP test 2026-12-22: a remote player's body has no controller (its AI is removed), and native TakeDamage on such
    // a pawn faults (exe+0xb55e74 reading 0xC8, caught by SEH, every PvP death) after setting Health but before the
    // rest of the death code. Without a controller, go straight to OnKilled below (the same path the LAN fallback uses).
    const int offCtrl = FindPropertyOffset(victim, "Controller");
    void* ctrl = nullptr;
    if (offCtrl >= 0) Rd(A(victim) + offCtrl, ctrl);
    // PvP matrix 2026-12-22 (1-Medical): a body WITH a (stale) controller pointer faulted the same way; the puppet
    // module asks for the direct path for every remote player's body.
    const bool noController = directOnKilled || (offCtrl >= 0 && !ctrl);
    const bool called = noController ? false : ReplayTakeDamage(victim, stim, victim, m);
    float hp = Prop<float>(victim, "Health", 1.f);
    Log("combat: kill pawn %s with %s: TakeDamage called=%d%s, health 0.5 -> %.2f", ObjectName(victim).c_str(),
        ObjectName(stim).c_str(), called, noController ? " (skipped: remote player body / no controller)" : "", hp);
    // 6-player stress test 2026-12-24: OnKilled on a remote player's body faulted (exe+0xb55e74 reading 0xC8, caught)
    // and the engine then hit the same fault outside our SEH and the host crashed. After one fault, remote bodies are
    // not sent through OnKilled again this session (the caller hides the body instead); one try per body per 10 s.
    static bool s_bodyOnKilledFaulted = false;
    static std::map<void*, float> s_bodyKillAt;
    if (noController) {
        const float now = static_cast<float>(GetTickCount64() % 100000000ULL) / 1000.f;
        auto it = s_bodyKillAt.find(victim);
        const bool recent = it != s_bodyKillAt.end() && now - it->second < 10.f && now >= it->second;
        if (s_bodyOnKilledFaulted || recent) {
            Log("combat: kill pawn %s: remote player body, OnKilled not run (%s): hidden instead", ObjectName(victim).c_str(),
                s_bodyOnKilledFaulted ? "it faulted before" : "tried under 10 s ago");
            Wr(A(victim) + offHp, 0.5f);
            return false;
        }
        s_bodyKillAt[victim] = now;
    }
    if (hp > 0.f && FindFunctionObject(victim, L"OnKilled")) {
        // LAN test: sometimes TakeDamage leaves the body at 0.5. Run the death event ourselves
        // (ShockPawn.OnKilled: Stimuli 0, TotalDamage 4, Damager 8, HitLocation 12, ...).
        const int psz = FunctionParmsSize(victim, L"OnKilled");
        if (psz <= 0 || psz > 128) {
            Log("combat: kill pawn %s: OnKilled parms size %d unusable", ObjectName(victim).c_str(), psz);
            return false;
        }
        Wr(A(victim) + offHp, 0.f);
        uint8_t kb[128] = {};
        const float total = 100.f;
        memcpy(kb + 0, &stim, 4);
        memcpy(kb + 4, &total, 4);
        // Damager: the victim itself faulted inside OnKilled for a remote player's body with no controller
        // (exe+0xb55e74 reading 0xC8, every puppet death in the 6-player stress test); this copy's own pawn then.
        void* damager = victim;
        if (noController) {
            LocalPlayer lp = ReadLocalPlayer();
            if (lp.pawn) damager = lp.pawn;
        }
        memcpy(kb + 8, &damager, 4);
        ScopedNoScriptHooks quiet;
        const bool fired = CallFunction(victim, L"OnKilled", kb, static_cast<size_t>(psz));
        hp = Prop<float>(victim, "Health", 1.f);
        Log("combat: kill pawn %s: OnKilled (parms %d) fired=%d, health now %.2f", ObjectName(victim).c_str(), psz,
            fired, hp);
        if (!fired && noController) s_bodyOnKilledFaulted = true;
        if (!fired) {
            Wr(A(victim) + offHp, 0.5f);  // not dead: let the caller hide it instead of a 0-hp statue
            return false;
        }
    }
    return hp <= 0.f;
}

void StartCombat() {
    RegisterMsgHandler(kMsgWeapon, &OnWeaponMsg);
    RegisterMsgHandler(kMsgFire, &OnFireMsg);
    RegisterMsgHandler(kMsgCast, &OnCastMsg);
    RegisterMsgHandler(kMsgKnock, &OnKnockMsg);
    RegisterMsgHandler(kMsgDamage, &OnDamageMsg);
    for (uint8_t t : {kMsgWeapon, kMsgFire, kMsgCast, kMsgDamage}) MarkMsgTravelFragile(t);
    AddFrameCallback(&CombatFrame);
}

void CombatCommand(const char* line) {
    // line = "combat <sub> [args]"
    const char* a = line + 6;
    while (*a == ' ') ++a;
    auto onoff = [](const char* s, bool& v) {
        while (*s == ' ') ++s;
        v = !(strncmp(s, "off", 3) == 0 || *s == '0');
    };
    if (*a == 0 || strncmp(a, "status", 6) == 0) {
        Log("combat: hooks TakeDamage=%p(%s) UseAmmo=%p UseCurrentAbility=%p InitiateDamage=%p scripthook=%d; "
            "local weapon %s (%s); sent fire=%u cast=%u dmg=%u; recv fire=%u cast=%u dmg=%u applied=%u; "
            "puppet InitiateDamage blocked=%u; anims=%d fx=%d channel=%d kill=%d aggro=%d send=%d apply=%d",
            g_fnTakeDamage, g_tdOk ? "ok" : "off", g_fnUseAmmo, g_fnUseAbility, g_fnInitiateDamage,
            ScriptHookInstalled(), g_localWeaponCls.c_str(), KindName(g_localKind), g_sentFire, g_sentCast,
            g_sentDamage, g_recvFire, g_recvCast, g_recvDamage, g_appliedDamage, g_blockedInitiate, g_fireAnims,
            g_fireFx, g_fireChannel, g_killOnReplay, g_addAttacker, g_sendDamage, g_applyDamage);
    } else if (strncmp(a, "fire", 4) == 0) {
        // Plays a remote shot on the test puppet (works with a single copy and !puppettest).
        const uint8_t id = TestPuppetId();
        int kind = atoi(a + 4);
        if (kind <= 0) kind = kPuppetWeaponPistol;
        void* pup = PuppetActor(id);
        CameraView cam = ReadCamera();
        FVector end = cam.valid ? cam.location : FVector{};
        Log("combat: test fire on puppet %u (%p) kind %s", id, pup, KindName(kind));
        const bool v = g_verbose;
        g_verbose = true;
        g_puppetFx[id].lastAnim = -10.f;
        PlayFireVisuals(id, kind, cam.valid, end);
        g_verbose = v;
    } else if (strncmp(a, "cast", 4) == 0) {
        const uint8_t id = TestPuppetId();
        const bool v = g_verbose;
        g_verbose = true;
        g_puppetFx[id].lastAnim = -10.f;
        PlayCastVisuals(id, a[4] == ' ' ? a + 5 : "IncinerationAbility");
        g_verbose = v;
    } else if (strncmp(a, "kind", 4) == 0) {
        // !combat kind N: send N as the local weapon kind (-1 = real weapon); also applies it to the
        // test puppet so a single copy can check body switching.
        g_forceKind = atoi(a + 4);
        if (a[4] == 0) g_forceKind = -1;
        g_kindRefresh = 0.f;
        g_kindPoll = 0.f;
        if (g_forceKind >= 0) SetPuppetWeaponKind(TestPuppetId(), g_forceKind);
        Log("combat: forced weapon kind %d (%s)", g_forceKind, KindName(g_forceKind));
    } else if (strncmp(a, "hit", 3) == 0) {
        // !combat hit [amount] [stimuliSet]: replays a remote hit from the test puppet on the nearest
        // enemy, exactly as a received damage message would be applied.
        LocalPlayer p = ReadLocalPlayer();
        float amount = 10.f;
        char set[64] = {};
        sscanf_s(a + 3, "%f %63s", &amount, set, static_cast<unsigned>(sizeof(set)));
        void* victim = nullptr;
        for (auto& [d, act] : FindNearestActors("ShockAI", p.location, 16)) {
            if (PuppetOwnerOf(act) >= 0 || Prop<float>(act, "Health", 0.f) <= 0.f) continue;
            victim = act;
            break;
        }
        if (!victim) {
            Log("combat: test hit: no living ShockAI nearby");
            return;
        }
        DamageMsg m{};
        m.ver = kWireVersion;
        m.hits = 1;
        m.delta = amount;
        m.atten = 1.f;
        m.healthAfter = Prop<float>(victim, "Health", 0.f) - amount;
        if (m.healthAfter <= 0.f) m.flags |= kDmgKilled;
        m.hitLoc = Loc(victim);
        m.hitLoc.Z += 40.f;
        Copy(m.stimSet, sizeof(m.stimSet), set[0] ? set : "PistolStimuliSet");
        Copy(m.effect, sizeof(m.effect), "None");
        Copy(m.path, sizeof(m.path), ObjectPath(victim));
        Log("combat: test hit %s for %.1f with %s as player %u", m.path, amount, m.stimSet, TestPuppetId());
        ApplyRemoteDamage(TestPuppetId(), m);
    } else if (strncmp(a, "probe ", 6) == 0) {
        // !combat probe <set> self|enemy|puppet (per-player tonic isolation test, 2026-12-24): one native TakeDamage
        // with a stimuli set, logs the health lost, then puts the health back (no lasting effect).
        //   self:   this copy's pawn hit by the nearest enemy (its own armor tonics should apply)
        //   enemy:  the nearest enemy hit by this copy's pawn (its own damage tonics should apply)
        //   puppet: the nearest enemy hit by a remote player's body (how the host applies guest hits: the host's
        //           tonics must NOT apply)
        LocalPlayer p = ReadLocalPlayer();
        char set[64] = {}, who[16] = {}, cls[48] = {};
        sscanf_s(a + 6, "%63s %15s %47s", set, static_cast<unsigned>(sizeof(set)), who, static_cast<unsigned>(sizeof(who)), cls,
                 static_cast<unsigned>(sizeof(cls)));
        void* enemy = nullptr;
        for (auto& [d, act] : FindNearestActors("ShockAI", p.location, 64)) {
            if (PuppetOwnerOf(act) >= 0 || Prop<float>(act, "Health", 0.f) <= 0.f) continue;
            const std::string en = ObjectName(act);
            if (en.find("Gatherer") != std::string::npos || (cls[0] && en.find(cls) == std::string::npos)) continue;
            enemy = act;
            break;
        }
        g_lastStimScan = -100.f;  // allow a fresh scan now
        void* stim = FindStimuliSet(set);
        if (!stim) stim = enemy ? PvpStimuliSet(enemy, set) : nullptr;
        const bool self = !strcmp(who, "self");
        void* victim = self ? p.pawn : enemy;
        void* damager = self ? enemy : (!strcmp(who, "puppet") ? PuppetActor(TestPuppetId()) : p.pawn);
        if (!victim || !damager || !stim) {
            Log("combat: probe %s %s: missing victim %p / damager %p / stimuli %p", set, who, victim, damager, stim);
            return;
        }
        const int god = p.controller ? GetBoolProp(p.controller, "bGodMode") : -1;
        if (self && god == 1) SetBoolProp(p.controller, "bGodMode", false);
        const int offHp = FindPropertyOffset(victim, "Health");
        const float before = Prop<float>(victim, "Health", -1.f);
        DamageMsg m{};
        m.atten = 1.f;
        m.hitLoc = Loc(victim);
        m.hitLoc.Z += 40.f;
        if (strstr(set, "Wrench")) m.flags |= kDmgMelee;  // WasMeleeAttack: melee tonics key on it
        bool called;
        {
            ModDamageScope scope("a staged test hit (probe)");
            called = ReplayTakeDamage(victim, stim, damager, m);
        }
        const float after = Prop<float>(victim, "Health", -1.f);
        if (offHp >= 0 && before > 0.f) Wr(A(victim) + offHp, before);  // undo
        if (self && god == 1) SetBoolProp(p.controller, "bGodMode", true);
        Log("combat: probe %s %s: %s hit by %s -> called %d, health %.2f -> %.2f, LOST %.2f (health restored)", set, who,
            ObjectName(victim).c_str(), ObjectName(damager).c_str(), called, before, after, before - after);
    } else if (strncmp(a, "swing", 5) == 0) {
        // Real-hit tonic test (2026-12-24): the stimuli probe skips the weapon's own damage path, where melee tonics
        // (MeleeDamage_PercentBonus) apply. "!combat swing [class]" (logged CHEAT) puts this player 70 uu in front of
        // an enemy (the same one as last time while it lives, else the nearest living one), faces its chest, then
        // calls the held weapon's native InitiateDamage (the engine's real attack, sent to the other copies like any
        // other hit) and logs the health it took. "!combat swing new" picks a new enemy.
        const char* cls = a + 5;
        while (*cls == ' ') ++cls;
        LocalPlayer p = ReadLocalPlayer();
        if (!strncmp(cls, "new", 3)) {
            g_swing.target = nullptr;
            cls += 3;
            while (*cls == ' ') ++cls;
        }
        void* enemy = g_swing.target && ObjectAlive(g_swing.target) && Prop<float>(g_swing.target, "Health", 0.f) > 0.f ? g_swing.target : nullptr;
        if (!enemy)
            for (auto& [d, act] : FindNearestActors("ShockAI", p.location, 64)) {
                if (PuppetOwnerOf(act) >= 0 || Prop<float>(act, "Health", 0.f) <= 0.f) continue;
                const std::string en = ObjectName(act);
                if (en.find("Gatherer") != std::string::npos || en.find("Bot") != std::string::npos ||
                    en.find("Turret") != std::string::npos || en.find("Scout") != std::string::npos ||
                    (*cls && en.find(cls) == std::string::npos))
                    continue;
                enemy = act;
                break;
            }
        if (!enemy || !p.pawn) {
            Log("combat: swing: no living enemy");
            return;
        }
        g_swing.target = enemy;
        SwingPlace(p.pawn, enemy, true);
        g_swing.callAt = g_now + 0.25f;
        Log("combat: CHEAT swing: moved beside %s (%.0f hp)", ObjectName(enemy).c_str(), Prop<float>(enemy, "Health", -1.f));
    } else if (strncmp(a, "mods", 4) == 0) {
        // !combat mods [filter] (per-player tonic test, 2026-12-24): every live Mod object (tonic and plasmid stat
        // modifiers) with the pawn that owns it (Mod.Manager.PawnOwner), its group, label and value. A tonic equipped
        // by one player must show up under that player's pawn only.
        const char* f = a + 4;
        while (*f == ' ') ++f;
        LocalPlayer p = ReadLocalPlayer();
        int n = 0, mine = 0;
        for (void* m : FindObjectsOfClass("Mod", "", 4096)) {
            void* mgr = PropPtr(m, "Manager");
            void* owner = mgr ? PropPtr(mgr, "PawnOwner") : nullptr;
            const std::string grp = NameText(Prop<FNameValue>(m, "GroupName", FNameValue{}));
            const std::string lbl = NameText(Prop<FNameValue>(m, "Label", FNameValue{}));
            if (*f && grp.find(f) == std::string::npos && lbl.find(f) == std::string::npos) continue;
            if (owner == p.pawn && p.pawn) ++mine;
            if (n++ < 120)
                Log("combat: mod %s group %s label %s value %.3f owner %s%s", ObjectName(m).c_str(), grp.c_str(), lbl.c_str(),
                    Prop<float>(m, "Value", 0.f), owner ? ObjectName(owner).c_str() : "None",
                    owner && owner == p.pawn ? " (this player)" : owner && PuppetOwnerOf(owner) >= 0 ? " (remote body)" : "");
        }
        Log("combat: %d mods%s%s, %d on this player's pawn", n, *f ? " matching " : "", f, mine);
    } else if (strncmp(a, "stat ", 5) == 0) {
        // !combat stat <Group> [base]: this pawn's ModifyStat(Group, base) (what its tonics make of a base value)
        LocalPlayer p = ReadLocalPlayer();
        char grp[64] = {};
        float base = 100.f;
        sscanf_s(a + 5, "%63s %f", grp, static_cast<unsigned>(sizeof(grp)), &base);
        std::wstring w(grp, grp + strlen(grp));
        struct { FNameValue g; float base; float ret; } s{{}, base, -1.f};
        const bool named = LookupName(w.c_str(), s.g);
        const int sz = p.pawn ? FunctionParmsSize(p.pawn, L"ModifyStat") : -1;
        const bool ok = named && sz == static_cast<int>(sizeof(s)) && CallFunction(p.pawn, L"ModifyStat", &s, sizeof(s));
        Log("combat: stat %s base %.2f on %s -> %s %.3f (parms %d, name %d)", grp, base, p.pawn ? ObjectName(p.pawn).c_str() : "None",
            ok ? "ModifyStat" : "FAILED", s.ret, sz, named);
    } else if (strncmp(a, "sets", 4) == 0) {
        ScanStimuliSets();
        int n = 0;
        for (auto& kv : g_stimCache)
            if (n++ < 60) Log("  stimuli set %s", kv.first.c_str());
        Log("combat: %u stimuli sets known", static_cast<unsigned>(g_stimCache.size()));
    } else if (strncmp(a, "clip ", 5) == 0) {
        // !combat clip <name> [channel] [flags] [rate]: plays any clip on the test puppet (pose checks).
        char name[64] = {};
        int ch = 2, flags = 1;
        float rate = 1.f;
        sscanf_s(a + 5, "%63s %d %d %f", name, static_cast<unsigned>(sizeof(name)), &ch, &flags, &rate);
        void* pup = PuppetActor(TestPuppetId());
        std::wstring w(name, name + strlen(name));
        FNameValue n;
        bool ok = false;
        int handle = 0;
        if (pup && LookupName(w.c_str(), n)) {
            struct { int32_t channel; FNameValue anim; float easeIn; int32_t flags; int32_t ret; } c{ch, n, 0.1f, flags, 0};
            ok = CallFunction(pup, L"PlayAnimationOnChannelFlatEaseIn", &c, sizeof(c)) && c.ret;
            handle = c.ret;
            if (ok && rate != 1.f) {
                struct { int32_t handle; float rate; int32_t ret; } r{handle, rate, 0};
                CallFunction(pup, L"SetAnimationPlaybackRate", &r, sizeof(r));
            }
        }
        Log("combat: test clip %s on channel %d flags %d rate %.2f -> %d (handle %d)", name, ch, flags, rate, ok, handle);
        if (ok) {
            struct { FNameValue name; float ret; } l{n, 0.f};
            CallFunction(pup, L"GetAnimationLength", &l, sizeof(l));
            const int sz = FunctionParmsSize(pup, L"IsAnimationAdditive");
            uint8_t ab[32] = {};
            memcpy(ab, &handle, 4);
            const bool callOk = sz > 0 && sz <= 32 && CallFunction(pup, L"IsAnimationAdditive", ab, sz);
            Log("combat: test clip %s: length %.3f s; IsAnimationAdditive parms %d -> call %d, bytes %02x %02x %02x %02x | %02x %02x %02x %02x",
                name, l.ret, sz, callOk, ab[0], ab[1], ab[2], ab[3], ab[4], ab[5], ab[6], ab[7]);
            Log("combat: parms SetAnimationCurrentTime %d (Time@%d) SetAnimationWeight %d (Weight@%d)",
                FunctionParmsSize(pup, L"SetAnimationCurrentTime"), FunctionParamOffset(pup, L"SetAnimationCurrentTime", "Time"),
                FunctionParmsSize(pup, L"SetAnimationWeight"), FunctionParamOffset(pup, L"SetAnimationWeight", "Weight"));
        }
    } else if (strncmp(a, "cliptime ", 9) == 0 || strncmp(a, "clipweight ", 11) == 0) {
        // !combat cliptime <handle> <seconds> | clipweight <handle> <weight>: {int handle; float v; ...}
        const bool time = a[4] == 't';
        int handle = 0;
        float v = 0.f;
        sscanf_s(a + (time ? 9 : 11), "%d %f", &handle, &v);
        void* pup = PuppetActor(TestPuppetId());
        const wchar_t* fn = time ? L"SetAnimationCurrentTime" : L"SetAnimationWeight";
        const int sz = pup ? FunctionParmsSize(pup, fn) : -1;
        uint8_t b[32] = {};
        memcpy(b, &handle, 4);
        memcpy(b + 4, &v, 4);
        const bool ok = sz >= 8 && sz <= 32 && CallFunction(pup, fn, b, sz);
        Log("combat: %ls(%d, %.3f) parms %d -> %d", fn, handle, v, sz, ok);
    } else if (strncmp(a, "chan", 4) == 0) {
        g_fireChannel = atoi(a + 4);
        Log("combat: attack clips on channel %d", g_fireChannel);
    } else if (strncmp(a, "aimyaw", 6) == 0) {
        // !combat aimyaw <pistolDeg> <smgDeg>: body turn while the aim pose is held
        sscanf_s(a + 6, "%f %f", &kPistolAim.yawDeg, &kSmgAim.yawDeg);
        Log("combat: aim pose body turn: pistol sheet %.0f deg, smg sheet %.0f deg", kPistolAim.yawDeg, kSmgAim.yawDeg);
    } else if (strncmp(a, "aimpitch", 8) == 0) {
        g_testPitchSet = sscanf_s(a + 8, "%f", &g_testPitchDeg) == 1;
        Log("combat: test body aim pitch %s %.0f deg", g_testPitchSet ? "set" : "off (camera pitch)", g_testPitchDeg);
    } else if (strncmp(a, "aim", 3) == 0) {
        onoff(a + 3, g_aimPoses);
        Log("combat: aim poses while shooting %s", g_aimPoses ? "on" : "off (old fire clips)");
    } else if (strncmp(a, "anims", 5) == 0) {
        onoff(a + 5, g_fireAnims);
        Log("combat: attack clips %s", g_fireAnims ? "on" : "off");
    } else if (strncmp(a, "fx", 2) == 0) {
        onoff(a + 2, g_fireFx);
        Log("combat: weapon effects %s", g_fireFx ? "on" : "off");
    } else if (strncmp(a, "kill", 4) == 0) {
        onoff(a + 4, g_killOnReplay);
        Log("combat: lethal hits %s", g_killOnReplay ? "replayed (enemy dies here too)" : "left to death sync");
    } else if (strncmp(a, "aggro", 5) == 0) {
        onoff(a + 5, g_addAttacker);
        Log("combat: AddIntentionalAttacker(puppet) %s", g_addAttacker ? "on" : "off");
    } else if (strncmp(a, "send", 4) == 0) {
        onoff(a + 4, g_sendDamage);
        Log("combat: sending damage %s", g_sendDamage ? "on" : "off");
    } else if (strncmp(a, "apply", 5) == 0) {
        onoff(a + 5, g_applyDamage);
        Log("combat: applying remote damage %s", g_applyDamage ? "on" : "off");
    } else if (strncmp(a, "log", 3) == 0) {
        onoff(a + 3, g_verbose);
        Log("combat: verbose %s", g_verbose ? "on" : "off");
    } else {
        Log("combat: unknown '%s' (status, fire [kind], cast [ability], kind N, hit [amount] [set], sets, chan N, "
            "anims/fx/kill/aggro/send/apply/log on|off)", a);
    }
}
}  // namespace coop

namespace coop {
bool CombatDamagedRecently(void* enemy, uint8_t player, unsigned withinMs) {
    const auto it = g_damagedBy.find(std::make_pair(enemy, player));
    return it != g_damagedBy.end() && GetTickCount() - it->second <= withinMs;
}
}  // namespace coop
