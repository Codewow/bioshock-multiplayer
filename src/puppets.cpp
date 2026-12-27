// Remote-player bodies. A puppet is an AI character pawn with its AI controller removed, physics
// off and blocking collision off, moved to the remote player's synced position every frame.
#include "puppets.h"

#include <windows.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include "log.h"
#include "scripthook.h"
#include "combat.h"
#include "autopilot.h"
#include "worldsync.h"
#include "pvpmodes.h"

namespace coop {
namespace {
// Splicer bodies and their locomotion clips. Animations are cooked per map, so the first kind
// whose class is loaded in the current level is used (see re/m3_animation.md section 3).
struct BodyKind {
    const char* cls;        // exact class name, or a prefix when byPrefix is set
    bool byPrefix;
    int weaponKind;         // PuppetWeaponKind this body suits best
    const wchar_t* idle;
    const wchar_t* walk[4];  // forward, back, left, right
    const wchar_t* run[4];
};
const BodyKind kBodies[] = {
    {"SpawnedRangedAggressorPistol", false, kPuppetWeaponPistol, L"PI_Fidget_A_idle",
     {L"PI_WalkFWD_A_Agg", L"PI_WalkBWD_A_agg", L"PI_WalkLEFT_B_Agg", L"PI_WalkRIGHT_B_Agg"},
     {L"PI_runFWD_agg", L"PI_runBWD_agg", L"PI_RunLEFT_agg", L"PI_RunRIGHT_agg"}},
    {"SpawnedRangedAggressorSMG", false, kPuppetWeaponRifle, L"SMG_fidget_A_idle",
     {L"smg_walkFWD_agg", L"SMG_walkBWD_agg", L"SMG_walkLEFT_agg", L"SMG_walkRIGHT_agg"},
     {L"smg_runFWD_agg", L"smg_runBWD_agg", L"smg_runLEFT_agg", L"smg_runRIGHT_agg"}},
    {"SpawnedMeleeThug", true, kPuppetWeaponMelee, L"ME_Fidget_A_idle",
     {L"ME_WalkFWD_A_agg", L"ME_WalkBWD_A_agg", L"ME_WalkLEFT_A_agg", L"ME_WalkRIGHT_A_agg"},
     {L"ME_runFWD_A_agg", L"ME_runBWD_A_agg", L"ME_runLEFT_A_agg", L"ME_runRIGHT_A_agg"}},
};
const wchar_t* const kFallClip = L"ThrownInAirLoop";
const wchar_t* const kCrouchClip = L"Ambush_Crouch";  // splicers have no crouch-walk: static pose

// Animation states: 0 idle, 1-4 walk F/B/L/R, 5-8 run F/B/L/R, 9 falling, 10 crouched.
constexpr int kAnimStates = 11;
constexpr float kIdleSpeed = 25.f;   // uu/s below which the body stands
constexpr float kRunSpeed = 260.f;   // uu/s above which it runs
constexpr float kDefaultClipSpeed[kAnimStates] = {0, 150, 150, 150, 150, 380, 380, 380, 380, 0, 0};

constexpr uint32_t kStaleMs = 3000;     // remove a puppet when its player stops updating

struct Puppet {
    ObjStamp stamp;         // identity of `actor` at spawn: checked every tick before any call or write
    void* actor = nullptr;  // pawn; its Controller field holds our inert controller
    const BodyKind* kind = nullptr;
    FNameValue clips[kAnimStates];
    bool clipOk[kAnimStates] = {};
    float clipSpeed[kAnimStates] = {};
    int anim = -1;          // current animation state
    int animHandle = 0;
    int animFaults = 0;  // caught faults in this body's animation calls; 3 -> no more animation calls on it
    FVector lastPos{};
    FVector vel{};          // smoothed 2D velocity of the body (uu/s)
    FVector pos{};
    bool placed = false;
    float retryIn = 0.f;  // seconds until another spawn attempt is allowed
    float kindMismatch = 0.f;  // seconds the body has not matched the player's weapon
    bool downed = false;    // its player is dead: body killed (ragdoll) or hidden
    bool hidden = false;    // downed by hiding (the kill did not take)
    bool sceneHidden = false;  // hidden while its player is in a scripted scene (physics 0 / 3)
    float scriptedFor = 0.f;
    int killTries = 0;
    // weapon model (UpdateWeaponModel)
    std::string appliedWeapon;  // player weapon class whose model the body shows
    int weaponRetry = 0;
    bool weaponSaved = false;
    uint8_t origDrawType = 0;
    void* origStatic = nullptr;
    void* origWeapon = nullptr;
    void* skelMesh = nullptr;   // player skeletal mesh linked on the weapon (the engine keeps drawing the first one)
};
std::map<uint8_t, Puppet> g_puppets;
std::map<uint8_t, int> g_weaponKind;  // remote player id -> PuppetWeaponKind (from the combat module)
std::string g_puppetMap;

// Class lookups scan every object, so results are cached per level (cleared by ForgetPuppets).
std::map<const BodyKind*, void*> g_bodyClassCache;

// 2026-12-25 (7-BossFight pass 2, guest crash 10:29:58): after a reload of the map the cache still held the old
// level's class pointer, whose memory was now a BulletDecalGlass class: three "bodies" named BulletDecalGlass0-2 were
// set up as pawns (UnPossess faulted at exe+0x7256cd, a vtable check saw garbage) and the guest then crashed executing
// 00650069. A cached class must still be a Class of the name looked up; the cache is also dropped when any level
// change begins.
bool BodyClassStillValid(const BodyKind& k, void* cls) {
    if (!cls) return true;  // "not loaded" stays cached
    if (ClassName(cls) != "Class") return false;
    const std::string n = ObjectName(cls);
    return k.byPrefix ? _strnicmp(n.c_str(), k.cls, strlen(k.cls)) == 0 : _stricmp(n.c_str(), k.cls) == 0;
}
void* BodyClass(const BodyKind& k) {
    auto it = g_bodyClassCache.find(&k);
    if (it != g_bodyClassCache.end()) {
        if (BodyClassStillValid(k, it->second)) return it->second;
        Log("puppet: cached body class for '%s' is now %s (%s): looking it up again", k.cls, ObjectName(it->second).c_str(),
            ClassName(it->second).c_str());
        g_bodyClassCache.erase(it);
    }
    void* cls = nullptr;
    if (k.byPrefix) {
        auto found = FindLoadedClasses(k.cls, 1);
        if (!found.empty()) cls = FindLoadedClass(found[0].substr(found[0].find('.') + 1).c_str());
    } else {
        cls = FindLoadedClass(k.cls);
    }
    g_bodyClassCache[&k] = cls;
    return cls;
}

// The body that suits weaponKind, if its class is loaded in this level.
const BodyKind* PreferredBody(int weaponKind) {
    for (const BodyKind& k : kBodies)
        if (k.weaponKind == weaponKind && BodyClass(k)) return &k;
    return nullptr;
}

// Fallback body for levels without any of kBodies (0-Lighthouse, intro): Splicer classes are cooked
// into each map file (ShockAIClasses.Spawned*), there are no loose packages, and another map's copy
// cannot be loaded beside this map's (the package names ShockAIClasses / AggressorBabyJane are
// already in memory). So: 1. DynamicLoadObject("ShockAIClasses.<class>") for the usual classes
// (finds them if anything loaded them since), 2. any other spawnable concrete Spawned* ShockAI
// human cooked here (0-Lighthouse: SpawnedScriptedAI), given a Splicer mesh of this map if it has
// none (0-Lighthouse cooks AggressorBabyJane.Agg_BreadWinner_Mesh). Clips: only what the map has.
const BodyKind kFallbackBody = {"(fallback)", false, kPuppetWeaponPistol, L"PI_Fidget_A_idle",
     {L"PI_WalkFWD_A_Agg", L"PI_WalkBWD_A_agg", L"PI_WalkLEFT_B_Agg", L"PI_WalkRIGHT_B_Agg"},
     {L"PI_runFWD_agg", L"PI_runBWD_agg", L"PI_RunLEFT_agg", L"PI_RunRIGHT_agg"}};
struct FallbackState {
    bool searched = false;
    void* cls = nullptr;
    std::string how;
};
FallbackState g_fallback;

void* FallbackBodyClass(void* anyObj) {
    if (g_fallback.searched) return g_fallback.cls;
    if (!anyObj) return nullptr;
    g_fallback.searched = true;
    for (const BodyKind& k : kBodies) {
        if (k.byPrefix) continue;
        std::string n = k.cls;
        std::wstring path = L"ShockAIClasses." + std::wstring(n.begin(), n.end());
        void* c = DynamicLoadByPath(anyObj, path.c_str(), "Class");
        Log("puppet: body fallback: DynamicLoadObject(ShockAIClasses.%s) -> %p", k.cls, c);
        if (c && ClassIsAbstract(c) != 1) {
            g_fallback.cls = c;
            g_fallback.how = "DynamicLoadObject ShockAIClasses." + n;
            break;
        }
    }
    if (!g_fallback.cls) {
        static const char* const kSkip[] = {"Protector", "Rosie", "Bouncer", "BigDaddy", "Security", "Turret", "Camera",
                                            "Bot", "Crawler", "Gatherer", "Sister", "Swarm", "Weapon", "Ammo",
                                            "Projectile", "Body", "Atlas"};
        int bestScore = 0;
        std::string list;
        for (const std::string& full : FindLoadedClasses("Spawned", 300)) {
            const std::string name = full.substr(full.find('.') + 1);
            void* c = FindLoadedClass(name.c_str());
            if (!c || !ClassDerives(c, "ShockAI")) continue;
            bool skip = false;
            for (auto* k : kSkip) skip |= name.find(k) != std::string::npos;
            const int abs = ClassIsAbstract(c);
            list += full + (skip ? "(skipped)" : abs == 1 ? "(abstract)" : "") + " ";
            if (skip || abs == 1) continue;
            const int score = ClassDerives(c, "Aggressor") ? 3 : ClassDerives(c, "ScriptedAI") ? 2 : 1;
            if (score > bestScore) {
                bestScore = score;
                g_fallback.cls = c;
                g_fallback.how = "loaded class " + full;
            }
        }
        Log("puppet: body fallback: ShockAI Spawned* classes here: %s", list.empty() ? "none" : list.c_str());
    }
    Log("puppet: no Splicer body class in %s; fallback body: %s", CurrentMapName().c_str(),
        g_fallback.cls ? g_fallback.how.c_str() : "none found (no remote bodies on this map)");
    return g_fallback.cls;
}

bool SetByteParm(void* obj, const wchar_t* fn, uint8_t b);
// A fallback body may have no mesh of its own (scripted characters get theirs from the placed
// actor): link a Splicer skeletal mesh cooked into this map.
void FallbackBodyMesh(void* pawn) {
    void* mesh = nullptr;
    const int off = FindPropertyOffset(pawn, "Mesh");
    if (off >= 0) mesh = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(pawn) + off);
    const std::string have = mesh ? ObjectName(mesh) : "-";
    if (mesh && have.compare(0, 4, "Agg_") == 0) {
        Log("puppet: fallback body %s has mesh %s", ObjectName(pawn).c_str(), have.c_str());
        return;
    }
    auto meshes = FindObjectsOfClass("SkeletalMesh", "Agg_", 8);
    if (meshes.empty()) {
        Log("puppet: fallback body %s: mesh %s, no Agg_* skeletal mesh in this map", ObjectName(pawn).c_str(), have.c_str());
        return;
    }
    const int size = FunctionParmsSize(pawn, L"LinkMesh");
    const int oMesh = FunctionParamOffset(pawn, L"LinkMesh", "NewMesh");
    bool ok = false;
    if (size > 0 && size <= 32) {
        uint8_t parms[32] = {};
        memcpy(parms + (oMesh >= 0 ? oMesh : 0), &meshes[0], 4);
        ok = SetByteParm(pawn, L"SetDrawType", 2 /*DT_Mesh*/) && CallFunction(pawn, L"LinkMesh", parms, sizeof(parms));
    }
    Log("puppet: fallback body %s: mesh %s -> LinkMesh(%s) %s", ObjectName(pawn).c_str(), have.c_str(),
        ObjectPath(meshes[0]).c_str(), ok ? "ok" : "FAILED");
}

void* PickBodyClass(const BodyKind** kindOut, int weaponKind) {
    if (const BodyKind* pref = PreferredBody(weaponKind)) {
        *kindOut = pref;
        return BodyClass(*pref);
    }
    for (const BodyKind& k : kBodies) {
        void* cls = BodyClass(k);
        if (cls) {
            *kindOut = &k;
            return cls;
        }
    }
    if (void* c = FallbackBodyClass(ReadLocalPlayer().pawn)) {
        *kindOut = &kFallbackBody;
        return c;
    }
    return nullptr;
}

// --- the player's actual weapon model on the body ----------------------------------------------------
// The body's own AI weapon (ActiveHoldable, already attached to the hand bone by
// RangedAggressor.CreateWeapons) gets the model of the weapon the player holds: the matching AI
// static mesh where one exists (aligned for the AI hand socket), else the player weapon's own
// skeletal mesh (Weapons.ini WeaponModel). The research camera has no model: the weapon is hidden.
//
// Facing (2026-12-22, the user: "the gun points backwards"): the hand bones come in two axis families, and
// so do the meshes. The AI gun meshes (WP_AI_Pistol, WP_AI_smg) point forward on the gun bones (`Pistol` on
// the pistol Splicer, `smg` on the SMG Splicer: both bodies' own weapons have RelativeRotation 0). The AI
// wrench and every player weapon mesh (first-person models) point the other way: forward on the melee
// Splicer's `MeleePipe` bone. A model on a bone of the other family gets 180 degrees of yaw. The old code
// flipped the tommy gun everywhere (only right on the melee body: the LAN test) and never flipped the
// player meshes (only right on the melee body), so on the usual bodies the tommy gun, shotgun, chemical
// thrower, crossbow and grenade launcher all pointed backwards.
struct WeaponModel {
    const char* cls;            // player weapon class (exact, as sent in combat message 48)
    const wchar_t* aiStatic;    // AI static mesh, or nullptr
    const wchar_t* playerMesh;  // player weapon mesh (skeletal, or static for the wrench)
    bool playerMeshStatic;
    bool aiGunAxis = false;     // aiStatic points forward on the gun bones (else on MeleePipe)
};
const WeaponModel kWeaponModels[] = {
    {"Pistol", L"WP_AI_Pistol.WP_AI_Pistol", L"WP_Pistol.WP_PistolMesh", false, true},
    {"MachineGun", L"WP_AI_smg.WP_AI_smg", L"WP_TommyGun.TommyGunMESH", false, true},
    {"Shotgun", nullptr, L"WP_Shotgun.WP_ShotgunMesh", false},
    {"ChemicalThrower", nullptr, L"WP_ChemicalThrower.WP_ChemicalThrowerMesh", false},
    {"Crossbow", nullptr, L"WP_Crossbow.WP_CrossbowMesh", false},
    {"GrenadeLauncher", nullptr, L"WP_GrenadeLauncher.WP_GrenadeLauncherMesh", false},
    {"Wrench", L"WP_AI_Wrench.WP_AI_Wrench", L"WP_Wrench.WP_WrenchMesh", true},
    {"ResearchCamera", nullptr, nullptr, false},
};
std::map<uint8_t, std::string> g_weaponClass;  // remote player id -> exact weapon class
bool g_weaponModels = true;                   // !pvpweapon on|off
FVector g_skelOffset{0.f, 0.f, 0.f};          // !pvpweapon offset x y z (skeletal player meshes only)
FRotator g_skelRot{0, 0, 0};                  // !pvpweapon rot pitch yaw roll (added to the facing rule)
bool g_aiRotSet = false;                      // !pvpweapon airot pitch yaw roll|off: replaces the rule for AI meshes
FRotator g_aiRot{0, 0, 0};
float g_skelScale = 1.f;                      // !pvpweapon scale s
std::map<std::wstring, void*> g_meshCache;    // path -> mesh (nullptr = failed, not retried this level)

// Offsets of a function's parameters by name (UStruct::Children +0x5C, UField::Next +0x44,
// UProperty::Offset +0x74; re/engine_core.md).
bool ReadByteSafe(uintptr_t a, uint8_t& out) {
    __try {
        out = *reinterpret_cast<const uint8_t*>(a);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool ReadPtr(uintptr_t a, uintptr_t& out) {
    __try {
        out = *reinterpret_cast<uintptr_t*>(a);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
int ParamOffset(void* fn, const char* name) {
    uintptr_t f = 0;
    if (!fn || !ReadPtr(reinterpret_cast<uintptr_t>(fn) + 0x5C, f)) return -1;
    for (int guard = 0; f && guard < 32; ++guard) {
        uintptr_t off = 0;
        if (ObjectName(reinterpret_cast<void*>(f)) == name) return ReadPtr(f + 0x74, off) ? static_cast<int>(off) : -1;
        if (!ReadPtr(f + 0x44, f)) break;
    }
    return -1;
}

// Object.DynamicLoadObject(string ObjectName, class ObjectClass, optional bool MayFail) with
// MayFail set (a missing package is not an error). Parameters are not destroyed by ProcessEvent,
// so the FString may point at our buffer (as gamesync.cpp does for ServerTravel).
void* LoadMesh(void* anyObj, const wchar_t* path, bool skeletal) {
    const std::wstring key = std::wstring(skeletal ? L"S:" : L"T:") + path;
    auto it = g_meshCache.find(key);
    if (it != g_meshCache.end()) return it->second;
    void* result = nullptr;
    void* cls = FindLoadedClass(skeletal ? "SkeletalMesh" : "StaticMesh");
    void* fn = anyObj ? FindFunctionObject(anyObj, L"DynamicLoadObject") : nullptr;
    const int size = anyObj ? FunctionParmsSize(anyObj, L"DynamicLoadObject") : -1;
    const int oName = fn ? ParamOffset(fn, "ObjectName") : -1, oCls = fn ? ParamOffset(fn, "ObjectClass") : -1,
              oFail = fn ? ParamOffset(fn, "MayFail") : -1, oRet = fn ? ParamOffset(fn, "ReturnValue") : -1;
    if (cls && fn && size > 0 && size <= 64 && oName >= 0 && oCls >= 0 && oRet >= 0) {
        struct FStr {
            const wchar_t* data;
            int32_t num, max;
        };
        std::wstring buf(path);
        FStr s{buf.c_str(), static_cast<int32_t>(buf.size() + 1), static_cast<int32_t>(buf.size() + 1)};
        uint8_t parms[64] = {};
        memcpy(parms + oName, &s, sizeof(s));
        memcpy(parms + oCls, &cls, 4);
        if (oFail >= 0) {
            const uint32_t one = 1;
            memcpy(parms + oFail, &one, 4);
        }
        if (CallFunction(anyObj, L"DynamicLoadObject", parms, size)) memcpy(&result, parms + oRet, 4);
    }
    Log("puppet weapon: load %ls (%s) -> %p", path, skeletal ? "SkeletalMesh" : "StaticMesh", result);
    g_meshCache[key] = result;
    return result;
}

const WeaponModel* ModelFor(const std::string& cls) {
    for (const WeaponModel& m : kWeaponModels)
        if (cls == m.cls) return &m;
    for (const WeaponModel& m : kWeaponModels)  // subclasses / DLC variants ("..._Pistol" etc.)
        if (cls.find(m.cls) != std::string::npos) return &m;
    return nullptr;
}

void* ActorProp(void* a, const char* name) {
    const int off = FindPropertyOffset(a, name);
    void* v = nullptr;
    if (off >= 0) {
        __try {
            v = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(a) + off);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            v = nullptr;
        }
    }
    return v;
}

bool SetByteParm(void* obj, const wchar_t* fn, uint8_t b) {
    uint8_t parms[4] = {b, 0, 0, 0};
    return CallFunction(obj, fn, parms, sizeof(parms));
}

void ReadAttachmentRaw(uintptr_t a, int oR, int oL, int oB, FRotator& rr, FVector& rl, FNameValue& bone) {
    __try {
        if (oR >= 0) rr = *reinterpret_cast<FRotator*>(a + oR);
        if (oL >= 0) rl = *reinterpret_cast<FVector*>(a + oL);
        if (oB >= 0) bone = *reinterpret_cast<FNameValue*>(a + oB);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}
// Attachment state of a held weapon: relative rotation/location, bone, base, draw type, mesh.
std::string DescribeAttachment(void* w) {
    if (!w) return "-";
    const uintptr_t a = reinterpret_cast<uintptr_t>(w);
    char buf[320];
    FRotator rr{};
    FVector rl{};
    FNameValue bone{};
    const int oR = FindPropertyOffset(w, "RelativeRotation"), oL = FindPropertyOffset(w, "RelativeLocation"),
              oB = FindPropertyOffset(w, "AttachmentBone"), oD = FindPropertyOffset(w, "DrawType");
    ReadAttachmentRaw(a, oR, oL, oB, rr, rl, bone);
    uint8_t dt = 0;
    if (oD >= 0) ReadByteSafe(a + oD, dt);
    void* sm = ActorProp(w, "StaticMesh");
    void* mesh = ActorProp(w, "Mesh");
    void* base = ActorProp(w, "Base");
    snprintf(buf, sizeof(buf), "relrot (%d %d %d) relloc (%.1f %.1f %.1f) bone %s base %s drawtype %u static %s mesh %s",
             rr.Pitch, rr.Yaw, rr.Roll, rl.X, rl.Y, rl.Z, oB >= 0 ? NameEntryText(bone).c_str() : "?",
             base ? ObjectName(base).c_str() : "-", dt, sm ? ObjectName(sm).c_str() : "-", mesh ? ObjectName(mesh).c_str() : "-");
    return buf;
}

// True when the weapon hangs on the melee Splicer's bone (the player-mesh axis family; see WeaponModel).
bool OnMeleeBone(void* weapon) {
    const int oB = FindPropertyOffset(weapon, "AttachmentBone");
    FRotator r{};
    FVector l{};
    FNameValue bone{};
    if (oB < 0) return false;
    ReadAttachmentRaw(reinterpret_cast<uintptr_t>(weapon), -1, -1, oB, r, l, bone);
    return _stricmp(NameEntryText(bone).c_str(), "MeleePipe") == 0;
}

// Puts the model of player weapon `cls` on the body's held weapon. True when done (or nothing to
// do), false to retry later.
bool ApplyWeaponModel(Puppet& p, uint8_t id, const std::string& cls) {
    void* weapon = ActorProp(p.actor, "ActiveHoldable");
    if (!weapon || !IsA(weapon, "Actor")) return false;
    const WeaponModel* m = ModelFor(cls);
    if (!m) {
        Log("puppet weapon: player %u holds %s: no model known, body keeps its own weapon", id, cls.c_str());
        return true;
    }
    if (!p.weaponSaved) {  // what the body came with, to restore on !pvpweapon off
        p.weaponSaved = true;
        p.origDrawType = 0;
        const int offDt = FindPropertyOffset(weapon, "DrawType");
        if (offDt >= 0) p.origDrawType = *reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(weapon) + offDt);
        p.origStatic = ActorProp(weapon, "StaticMesh");
        p.origWeapon = weapon;
        Log("puppet weapon: player %u body %s holds %s: %s", id, ClassName(p.actor).c_str(), ClassName(weapon).c_str(),
            DescribeAttachment(weapon).c_str());
    }
    uint32_t hide = m->playerMesh || m->aiStatic ? 0u : 1u;
    CallFunction(weapon, L"SetHidden", &hide, sizeof(hide));
    if (hide) {
        Log("puppet weapon: player %u holds %s: weapon hidden (no model)", id, cls.c_str());
        return true;
    }
    void* mesh = m->aiStatic ? LoadMesh(p.actor, m->aiStatic, false) : nullptr;
    bool ok = false;
    const char* how = "";
    const bool meleeBone = OnMeleeBone(weapon);
    int32_t yaw = 0;
    if (mesh) {
        ok = SetByteParm(weapon, L"SetDrawType", 8 /*DT_StaticMesh*/) &&
             CallFunction(weapon, L"SetStaticMesh", &mesh, sizeof(mesh));
        how = "AI static mesh";
        yaw = m->aiGunAxis == meleeBone ? 32768 : 0;  // gun mesh on the melee bone, or wrench on a gun bone
        struct { FRotator r; int32_t ret; } rr{g_aiRotSet ? g_aiRot : FRotator{0, yaw, 0}, 0};
        CallFunction(weapon, L"SetRelativeRotation", &rr, sizeof(rr));
    } else if (m->playerMesh) {
        mesh = LoadMesh(p.actor, m->playerMesh, !m->playerMeshStatic);
        if (mesh && m->playerMeshStatic) {
            ok = SetByteParm(weapon, L"SetDrawType", 8) && CallFunction(weapon, L"SetStaticMesh", &mesh, sizeof(mesh));
            how = "player static mesh";
        } else if (mesh) {
            ok = SetByteParm(weapon, L"SetDrawType", 2 /*DT_Mesh*/) && CallFunction(weapon, L"LinkMesh", &mesh, sizeof(mesh));
            how = "player skeletal mesh";
            if (ok) p.skelMesh = mesh;
        }
        if (ok) {
            yaw = meleeBone ? 0 : 32768;  // player meshes point forward on MeleePipe
            struct { FVector v; int32_t ret; } rl{g_skelOffset, 0};
            struct { FRotator r; int32_t ret; } rr{FRotator{g_skelRot.Pitch, (g_skelRot.Yaw + yaw) & 0xFFFF, g_skelRot.Roll}, 0};
            CallFunction(weapon, L"SetRelativeLocation", &rl, sizeof(rl));
            CallFunction(weapon, L"SetRelativeRotation", &rr, sizeof(rr));
            CallFunction(weapon, L"SetDrawScale", &g_skelScale, sizeof(g_skelScale));
        }
    }
    Log("puppet weapon: player %u holds %s -> %s on %s %p (%s bone, yaw %d%s): %s", id, cls.c_str(), how,
        ClassName(weapon).c_str(), weapon, meleeBone ? "melee" : "gun", yaw, g_aiRotSet && m->aiStatic ? ", airot override" : "",
        ok ? "ok" : mesh ? "FAILED" : "model not loadable here, body keeps its own weapon");
    Log("puppet weapon: after: %s", DescribeAttachment(weapon).c_str());
    return true;
}

void RestoreWeaponModel(Puppet& p) {
    if (!p.weaponSaved || !p.actor || ActorProp(p.actor, "ActiveHoldable") != p.origWeapon || !p.origWeapon) return;
    uint32_t show = 0;
    CallFunction(p.origWeapon, L"SetHidden", &show, sizeof(show));
    SetByteParm(p.origWeapon, L"SetDrawType", p.origDrawType ? p.origDrawType : 8);
    if (p.origStatic) CallFunction(p.origWeapon, L"SetStaticMesh", &p.origStatic, sizeof(p.origStatic));
    struct { FRotator r; int32_t ret; } rr{FRotator{0, 0, 0}, 0};  // every body's own weapon has RelativeRotation 0
    CallFunction(p.origWeapon, L"SetRelativeRotation", &rr, sizeof(rr));
    p.appliedWeapon.clear();
}

void UpdateWeaponModel(Puppet& p, uint8_t id) {
    if (!p.actor) return;
    if (!g_weaponModels) {
        if (!p.appliedWeapon.empty()) RestoreWeaponModel(p);
        return;
    }
    auto it = g_weaponClass.find(id);
    if (it == g_weaponClass.end() || it->second.empty() || it->second == p.appliedWeapon) return;
    if (p.weaponRetry > 0) {
        --p.weaponRetry;
        return;
    }
    if (ApplyWeaponModel(p, id, it->second)) p.appliedWeapon = it->second;
    else p.weaponRetry = 30;  // frames
}

// A body showing one player skeletal model keeps drawing it after LinkMesh of another (shotgun -> chemical
// thrower still looked like the shotgun; a fresh body shows the new one). True when the body must be replaced.
bool NeedsNewBodyForModel(const Puppet& p, uint8_t id) {
    if (!p.skelMesh || !g_weaponModels) return false;
    auto it = g_weaponClass.find(id);
    if (it == g_weaponClass.end() || it->second.empty() || it->second == p.appliedWeapon) return false;
    const WeaponModel* m = ModelFor(it->second);
    return m && !m->aiStatic && m->playerMesh && !m->playerMeshStatic;
}

// --- animation (ProcessEvent calls on the pawn; layouts from re/m3_animation.md section 2) ---------
bool g_animChecked = false, g_animUsable = false;

bool CheckAnimLayouts(void* pawn) {
    if (g_animChecked) return g_animUsable;
    g_animChecked = true;
    const int ease = FunctionParmsSize(pawn, L"PlayAnimationOnChannelFlatEaseIn");
    const int rate = FunctionParmsSize(pawn, L"SetAnimationPlaybackRate");
    const int valid = FunctionParmsSize(pawn, L"IsAnimationValid");
    const int len = FunctionParmsSize(pawn, L"GetAnimationLength");
    const int motion = FunctionParmsSize(pawn, L"GetAnimationAbsoluteMotion");
    g_animUsable = ease == 0x18 && rate == 0xC && valid == 0xC;
    Log("puppet anim: ParmsSize ease=%#x rate=%#x valid=%#x len=%#x motion=%#x -> %s", ease, rate, valid, len,
        motion, g_animUsable ? "using animations" : "layout mismatch, animations off");
    return g_animUsable;
}

bool AnimValid(void* pawn, const FNameValue& n) {
    struct { FNameValue name; int32_t ret; } p{n, 0};
    return CallFunction(pawn, L"IsAnimationValid", &p, sizeof(p)) && p.ret != 0;
}

float ClipSpeed(void* pawn, const FNameValue& n, float fallback) {
    struct { FNameValue name; float ret; } l{n, 0.f};
    if (FunctionParmsSize(pawn, L"GetAnimationLength") != sizeof(l) ||
        !CallFunction(pawn, L"GetAnimationLength", &l, sizeof(l)) || l.ret <= 0.01f)
        return fallback;
    struct { FNameValue name; float time; FVector t; float yaw; int32_t ret; } m{n, l.ret, {}, 0.f, 0};
    if (FunctionParmsSize(pawn, L"GetAnimationAbsoluteMotion") != sizeof(m) ||
        !CallFunction(pawn, L"GetAnimationAbsoluteMotion", &m, sizeof(m)))
        return fallback;
    const float dist = sqrtf(m.t.X * m.t.X + m.t.Y * m.t.Y);
    const float speed = dist / l.ret;
    return speed > 20.f ? speed : fallback;
}

void SetupAnimations(Puppet& p) {
    if (!p.kind || !CheckAnimLayouts(p.actor)) return;
    const wchar_t* names[kAnimStates] = {p.kind->idle,    p.kind->walk[0], p.kind->walk[1], p.kind->walk[2],
                                         p.kind->walk[3], p.kind->run[0],  p.kind->run[1],  p.kind->run[2],
                                         p.kind->run[3],  kFallClip,       kCrouchClip};
    int ok = 0;
    for (int i = 0; i < kAnimStates; ++i) {
        p.clipOk[i] = LookupName(names[i], p.clips[i]) && AnimValid(p.actor, p.clips[i]);
        p.clipSpeed[i] = p.clipOk[i] && kDefaultClipSpeed[i] > 0 ? ClipSpeed(p.actor, p.clips[i], kDefaultClipSpeed[i])
                                                                : kDefaultClipSpeed[i];
        ok += p.clipOk[i];
    }
    Log("puppet anim: %d/%d clips valid (walk speed %.0f, run speed %.0f)", ok, kAnimStates, p.clipSpeed[1],
        p.clipSpeed[5]);
}

// Matrix 2-Fisheries TDM (19:24:41-19:27:40, Guest2): one body's animation calls faulted 34,208 times (exe+0x6e5787)
// after its object went bad. Three caught faults: no more animation calls on that body.
bool AnimFaulted(Puppet& p, unsigned before) {
    if (CallFunctionFaults() == before) return false;
    if (++p.animFaults == 3)
        Log("puppet: body %p: 3 faults in animation calls; its animation is off from now on", p.actor);
    return true;
}
void PlayState(Puppet& p, int state) {
    if (p.animFaults >= 3) return;
    if (!p.clipOk[state]) state = (state >= 5 && state <= 8 && p.clipOk[state - 4]) ? state - 4 : 0;
    if (!p.clipOk[state] || state == p.anim) return;
    struct { int32_t channel; FNameValue anim; float easeIn; int32_t flags; int32_t ret; } a{
        0, p.clips[state], 0.2f, 8 /*loop*/, 0};
    const unsigned f = CallFunctionFaults();
    if (CallFunction(p.actor, L"PlayAnimationOnChannelFlatEaseIn", &a, sizeof(a)) && a.ret) {
        p.anim = state;
        p.animHandle = a.ret;
    }
    AnimFaulted(p, f);
}

void SetRate(Puppet& p, float rate) {
    if (!p.animHandle || p.animFaults >= 3) return;
    struct { int32_t handle; float rate; int32_t ret; } r{p.animHandle, rate, 0};
    const unsigned f = CallFunctionFaults();
    CallFunction(p.actor, L"SetAnimationPlaybackRate", &r, sizeof(r));
    AnimFaulted(p, f);
}

void Animate(Puppet& p, const PlayerState& r, float dt) {
    if (!g_animUsable || dt <= 0.f) return;
    // Velocity from the body's own (smoothed) motion, low-passed again to steady the clip choice.
    const float ivx = (p.pos.X - p.lastPos.X) / dt, ivy = (p.pos.Y - p.lastPos.Y) / dt,
                ivz = (p.pos.Z - p.lastPos.Z) / dt;
    p.lastPos = p.pos;
    const float a = 1.f - expf(-8.f * dt);
    p.vel.X += (ivx - p.vel.X) * a;
    p.vel.Y += (ivy - p.vel.Y) * a;
    p.vel.Z += (ivz - p.vel.Z) * a;
    const float spd = sqrtf(p.vel.X * p.vel.X + p.vel.Y * p.vel.Y);
    int state = 0;
    if (r.physics == 4 /*PHYS_Falling*/ && p.vel.Z < -150.f) {
        state = 9;
    } else if ((r.flags & kPlayerCrouched) && spd < 120.f) {
        state = 10;  // crouched: hold the crouch pose (slow crouch-walking included)
    } else if (spd >= kIdleSpeed) {
        const float yaw = (r.rotation.Yaw & 0xFFFF) * (6.28318530718f / 65536.f);
        const float rel = atan2f(p.vel.Y, p.vel.X) - yaw;
        const float c = cosf(rel), sn = sinf(rel);
        int dir = c > 0.707f ? 0 : c < -0.707f ? 1 : sn > 0.f ? 3 : 2;  // +rel = to the right in UE
        state = (spd >= kRunSpeed ? 5 : 1) + dir;
    }
    PlayState(p, state);
    if (p.anim >= 1 && p.anim <= 8 && p.clipSpeed[p.anim] > 0.f) {
        float rate = spd / p.clipSpeed[p.anim];
        SetRate(p, rate < 0.5f ? 0.5f : rate > 2.f ? 2.f : rate);
    } else if (p.anim == 0) {
        SetRate(p, 1.f);
    }
}

void* ActorController(void* pawn) {
    int off = FindPropertyOffset(pawn, "Controller");
    return off >= 0 ? *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(pawn) + off) : nullptr;
}

std::map<uint8_t, DWORD> g_bodySpawnMs;  // shift 13: when each player's body was spawned
std::map<uint8_t, int> g_bodyQuickDeaths;  // bodies in a row that ended within 5 s of their spawn
void* SpawnPuppet(const PlayerState& r, const BodyKind** kindOut) {
    auto wk = g_weaponKind.find(r.id);
    void* cls = PickBodyClass(kindOut, wk == g_weaponKind.end() ? kPuppetWeaponNone : wk->second);
    if (!cls) {
        static std::string s_logged;  // once per level (it used to repeat every 5 s)
        if (s_logged != CurrentMapName()) {
            s_logged = CurrentMapName();
            Log("puppet: no body class loaded in this level, no fallback either");
        }
        return nullptr;
    }
    FRotator rot{0, r.rotation.Yaw, 0};
    void* pawn = SpawnActorOfClass(cls, r.location, rot);
    if (!pawn) {
        Log("puppet: spawn of %s failed for player %u (abstract flag %d)", ObjectPath(cls).c_str(), r.id, ClassIsAbstract(cls));
        return nullptr;
    }
    if (!IsA(pawn, "Pawn")) {  // never set up a non-pawn as a body (see BodyClassStillValid)
        Log("puppet: spawned %s (%s) from class %s for player %u is not a Pawn: destroyed, class cache dropped", ObjectName(pawn).c_str(),
            ClassName(pawn).c_str(), ObjectName(cls).c_str(), r.id);
        uint8_t parms[16] = {};
        CallFunction(pawn, L"Destroy", parms, sizeof(parms));
        g_bodyClassCache.clear();
        return nullptr;
    }
    if (*kindOut == &kFallbackBody) {
        Log("puppet: fallback body %s spawned for player %u as %s", ObjectPath(cls).c_str(), r.id, ObjectName(pawn).c_str());
        FallbackBodyMesh(pawn);
        // Shift 13 (5-Ryan 21:09: SpawnedDecoyHumanAI bodies were gone ~1 s after each spawn, a respawn loop): the
        // decoy is the Target Dummy plasmid's, which ends itself. No lifespan for a body.
        const int offLs = FindPropertyOffset(pawn, "LifeSpan");
        if (offLs >= 0) {
            float& ls = *reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(pawn) + offLs);
            Log("puppet: fallback body LifeSpan %.1f -> 0", ls);
            ls = 0.f;
        }
    }
    // Remove the AI: detach the controller from the pawn, then destroy the controller.
    if (void* ctrl = ActorController(pawn)) {
        bool unp = CallFunction(ctrl, L"UnPossess");
        uint8_t parms[16] = {};
        bool des = CallFunction(ctrl, L"Destroy", parms, sizeof(parms));
        Log("puppet: AI controller %p UnPossess=%d Destroy=%d, pawn controller now %p", ctrl, unp, des,
            ActorController(pawn));
    }
    // The engine's per-tick pawn code reads Pawn.Controller without a null check, so give the
    // body an inert controller: a plain Engine.AIController (no BioShock AI), linked by pointer so
    // no Possess script runs.
    // LAN test (client on 1-Welcome): the "AIController" found had no Pawn property, so every
    // body was removed. Try the plain controller classes in turn and keep the first usable one.
    void* inert = nullptr;
    int offCtrlPawn = -1;
    for (const char* cn : {"AIController", "ScriptedController", "Controller"}) {
        void* c = FindLoadedClass(cn);
        void* a = c ? SpawnActorOfClass(c, r.location, rot) : nullptr;
        const int o = a ? FindPropertyOffset(a, "Pawn") : -1;
        if (a && o >= 0) {
            inert = a;
            offCtrlPawn = o;
            break;
        }
        if (a) {
            Log("puppet: inert controller candidate %s spawned as %s %s without a Pawn property; trying the next",
                cn, ClassName(a).c_str(), ObjectPath(c).c_str());
            uint8_t parms[16] = {};
            CallFunction(a, L"Destroy", parms, sizeof(parms));
        }
    }
    // LAN test: on SpawnedMeleeThug bodies the lookup of Pawn.Controller failed (-1). The offset
    // is Pawn's own, the same for every pawn: take it from the local player's pawn then.
    int offPawnCtrl = FindPropertyOffset(pawn, "Controller");
    if (offPawnCtrl < 0) {
        LocalPlayer lp = ReadLocalPlayer();
        if (lp.pawn) offPawnCtrl = FindPropertyOffset(lp.pawn, "Controller");
        Log("puppet: %s has no Controller property by lookup; using Pawn's offset %d", ClassName(pawn).c_str(),
            offPawnCtrl);
    }
    if (!inert || offPawnCtrl < 0 || offCtrlPawn < 0) {
        Log("puppet: no inert controller (%p, %d, %d); removing body", inert, offPawnCtrl, offCtrlPawn);
        uint8_t parms[16] = {};
        CallFunction(pawn, L"Destroy", parms, sizeof(parms));
        if (inert) CallFunction(inert, L"Destroy", parms, sizeof(parms));
        return nullptr;
    }
    *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(pawn) + offPawnCtrl) = inert;
    *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(inert) + offCtrlPawn) = pawn;
    Log("puppet: inert controller %s %p", ClassName(inert).c_str(), inert);
    // The AI also lives partly in the pawn (vision, melee reactions): switch it off.
    {
        uint8_t lod[4] = {0, 0, 0, 0};  // byte AI_LOD_Levels: 0 = AILOD_NONE
        bool l = CallFunction(pawn, L"setAILOD", lod, sizeof(lod));
        int32_t vis = 0;                // bool inVisionEnabled = false
        bool v = CallFunction(pawn, L"SetVisionState", &vis, sizeof(vis));
        Log("puppet: setAILOD(0)=%d SetVisionState(false)=%d", l, v);
    }
    // No local damage: damage to other players is forwarded to their owner (M5), never applied
    // here. bDoNotTakeAnyDamage (ShockPawn, bit 0x2) keeps hit effects but restores Health.
    {
        const int off = FindPropertyOffset(pawn, "bDoNotTakeAnyDamage");
        if (off == 0x74C) {
            *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(pawn) + off) |= 0x2;
            Log("puppet: bDoNotTakeAnyDamage set");
        } else {
            Log("puppet: bDoNotTakeAnyDamage at unexpected offset %#x, not set", off);
        }
    }
    ActorSetPhysics(pawn, 0);              // PHYS_None: we place it ourselves
    ActorSetCollision(pawn, true, false);  // still hittable, does not block movement
    Log("puppet: player %u '%s' -> %s %p", r.id, r.name.c_str(), ObjectName(pawn).c_str(), pawn);
    return pawn;
}

// False once the body is dying, dead or being deleted (it is then removed and respawned).
bool PuppetAlive(void* pawn) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(pawn);
    const int offDel = FindPropertyOffset(pawn, "bDeleteMe");      // Actor, bit 0x200
    const int offHp = FindPropertyOffset(pawn, "Health");          // Pawn, float
    if (offDel >= 0 && (*reinterpret_cast<uint32_t*>(a + offDel) & 0x200)) return false;
    if (offHp >= 0 && *reinterpret_cast<float*>(a + offHp) <= 0.f) return false;
    return true;
}

void RemovePuppet(Puppet& p) {
    if (!p.actor) return;
    if (!StampMatches(p.actor, p.stamp) || !ActorLive(p.actor)) {
        // Level changed under us (16:06 travel to 5-Hephaestus: the old pointer held a shader).
        Log("puppet: body %p is no longer a live actor of this level: forgetting it, no calls", p.actor);
        p.actor = nullptr;
        return;
    }
    uint8_t parms[16] = {};
    // 2026-12-25 (travel crashes 03:19 and 06:30, both 0.2-0.7 s after the guest's snapshot ServerTravel; second
    // fault exe+0x5907f8 both times): the body this removes usually stays in the level (Destroy is refused: killed,
    // hidden, moved away), and its inert controller was destroyed WITHOUT UnPossess, so the pawn may still point at a
    // dead controller when the level is torn down. Like the spawn path: UnPossess, then Destroy, then clear any link
    // that is left on either side.
    if (void* ctrl = ActorController(p.actor)) {
        const bool unp = CallFunction(ctrl, L"UnPossess");
        CallFunction(ctrl, L"Destroy", parms, sizeof(parms));
        bool cleared = false;
        if (const int off = FindPropertyOffset(p.actor, "Controller"); off >= 0) {
            void** slot = reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(p.actor) + off);
            if (*slot == ctrl) {
                *slot = nullptr;
                cleared = true;
            }
        }
        if (ObjectInGObjects(ctrl))
            if (const int off = FindPropertyOffset(ctrl, "Pawn"); off >= 0) {
                void** slot = reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(ctrl) + off);
                if (*slot == p.actor) *slot = nullptr;
            }
        Log("puppet: body %p controller %p: UnPossess=%d, Destroy called%s", p.actor, ctrl, unp,
            cleared ? ", pawn still pointed at it: link cleared" : "");
    }
    memset(parms, 0, sizeof(parms));
    bool ok = CallFunction(p.actor, L"Destroy", parms, sizeof(parms));
    // LAN test: Destroy "succeeds" but the body stays (lod 0, AI off), and the host's enemies and
    // the enemy replication then treat it as a live Splicer. Verify, and retire it if it stayed.
    const int offDel = FindPropertyOffset(p.actor, "bDeleteMe");
    const bool gone = offDel >= 0 && (*reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(p.actor) + offDel) & 0x200);
    if (!gone) {
        void* a = p.actor;
        // Shift 15: not TakeDamage here: its controller was destroyed just above, and TakeDamage on a pawn without
        // one faults in the engine (exe+0xb55e74 reading 0xC8, every sync save with puppets, caught by SEH).
        // Health 0 is enough for AI targeting, rep and scaling to skip it.
        if (const int offHp = FindPropertyOffset(a, "Health"); offHp >= 0)
            *reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(a) + offHp) = 0.f;
        uint32_t v = 1;
        CallFunction(a, L"SetHidden", &v, sizeof(v));
        ActorSetCollision(a, false, false);
        FVector away{};
        const int offLoc = FindPropertyOffset(a, "Location");
        if (offLoc >= 0) away = *reinterpret_cast<FVector*>(reinterpret_cast<uintptr_t>(a) + offLoc);
        away.Z -= 60000.f;
        MoveActorTo(a, away, true);
    }
    Log("puppet: destroyed %p (call %d, ret %u, %s)", p.actor, ok, parms[0], gone ? "gone" : "did NOT go away: killed, hidden, moved out of the level");
    p.actor = nullptr;
}

// Player died: make the body die too (ragdoll). Hooks are suppressed so no module treats it as a
// hit or an enemy kill. Falls back to hiding the body if it would not die.
bool TryKillPuppetBody(Puppet& p, uint8_t id) {
    void* a = p.actor;
    // Matrix 1-Welcome TDM, 22:55:00 (Guest): OnKilled on a body faulted again (exe+0xb55e74 reading 0xC8: the body has
    // no controller) and the copy crashed right after the caught fault. The faults came 20-50 times per FFA/TDM cell.
    // Safe default until a fault-free death path exists: in every arena mode the body is hidden like in Horde (no
    // ragdoll), never OnKilled.
    if (PvpModesHordeActive() || PvpModesAnyMode()) {
        // Horde: the body is only hidden (no ragdoll death): OnKilled faulted at exe+0xb55e74 14 times in the 12:54 horde
        // match (even with walking physics), and a down player has no body anyway (spectator camera).
        uint32_t v = 1;
        CallFunction(a, L"SetHidden", &v, sizeof(v));
        ActorSetCollision(a, false, false);
        p.hidden = true;
        Log(PvpModesHordeActive() ? "puppet: player %u is down in Horde: body hidden until the wave is cleared"
                                  : "puppet: player %u died: body hidden (arena mode: no OnKilled, see 22:55 crash)", id);
        return true;
    }
    const int offPhys = FindPropertyOffset(a, "Physics");
    ActorSetPhysics(a, 2);  // PHYS_Walking (EPhysics: 1 is PHYS_Havok): death code may expect a normally simulated pawn
    // PvP matrix 2026-12-22: OnKilled right after the switch faulted (exe+0xb55e74 reading 0xC8, 18 of 71 calls) and a
    // later try worked. The first try only switches to walking; the kill runs on the next frame, after a physics tick.
    if (p.killTries == 1) return false;
    // PvP test 2026-12-22 (a6809ac): one kill per round still faulted twice (tries 2-3) and took on try 4, on every
    // guest. Wait while the switch has not taken (Physics still not walking), up to try 6.
    uint32_t physWord = 0xFF;
    if (offPhys >= 0) SafeReadU32(reinterpret_cast<uint8_t*>(a) + offPhys, physWord);
    const unsigned phys = physWord & 0xFF;
    if (phys != 2 && p.killTries < 6) {
        Log("puppet: player %u kill waits: physics %u after the switch (try %d)", id, phys, p.killTries);
        return false;
    }
    const bool died = CombatKillPawn(a, "StandardBulletStimuliSet", true);
    if (died) Log("puppet: player %u died; body killed (try %d)", id, p.killTries);

    else if (offPhys >= 0 && p.killTries >= 11) ActorSetPhysics(a, 0);  // keep walking between tries (see above)
    return died;
}
void HidePuppetBody(Puppet& p, uint8_t id) {
    uint32_t v = 1;
    CallFunction(p.actor, L"SetHidden", &v, sizeof(v));
    ActorSetCollision(p.actor, false, false);  // no grenade splash or trace on the dead body (3-Arcadia 23:35 crash)
    p.hidden = true;
    Log("puppet: player %u died; body hidden, collision off (kill did not take)", id);
}
}  // namespace

void ForgetPuppets() {
    if (!g_puppets.empty()) Log("puppet: level changed, forgetting %u puppet(s)", static_cast<unsigned>(g_puppets.size()));
    g_puppets.clear();
    g_bodyClassCache.clear();
    g_meshCache.clear();
    g_fallback = FallbackState{};
}

DWORD g_spawnHoldUntil = 0;

void ForgetPuppetClassCaches() {
    g_bodyClassCache.clear();
    g_meshCache.clear();
}

void DespawnPuppetsForSave(unsigned holdMs) {
    if (holdMs) g_spawnHoldUntil = GetTickCount() + holdMs;
    int n = 0;
    for (auto& kv : g_puppets) {
        if (!kv.second.actor) continue;
        RemovePuppet(kv.second);  // corpses too: a saved body loads back as a plain Splicer
        kv.second = Puppet{};
        ++n;
    }
    if (n) Log("puppet: removed %d bod%s before saving", n, n == 1 ? "y" : "ies");
}

size_t PuppetCount() { return g_puppets.size(); }

std::vector<void*> PuppetActors() {
    std::vector<void*> out;
    for (auto& kv : g_puppets)
        if (kv.second.actor && StampMatches(kv.second.actor, kv.second.stamp)) out.push_back(kv.second.actor);
    return out;
}

std::vector<std::pair<uint8_t, void*>> PuppetBodies() {
    std::vector<std::pair<uint8_t, void*>> out;
    for (auto& kv : g_puppets)
        if (kv.second.actor && StampMatches(kv.second.actor, kv.second.stamp)) out.push_back({kv.first, kv.second.actor});
    return out;
}

void SetPuppetWeaponKind(uint8_t playerId, int kind) { g_weaponKind[playerId] = kind; }
void SetPuppetWeaponClass(uint8_t playerId, const std::string& cls) { g_weaponClass[playerId] = cls; }

bool PuppetWeaponCommand(const char* line) {
    if (strncmp(line, "pvpweapon", 9) != 0) return false;
    const char* a = line + 9;
    while (*a == ' ') ++a;
    int id = -1;
    char cls[48] = {};
    if (!strncmp(a, "on", 2) || !strncmp(a, "off", 3)) {
        g_weaponModels = a[1] == 'n';
    } else if (!strncmp(a, "offset", 6)) {
        sscanf_s(a + 6, "%f %f %f", &g_skelOffset.X, &g_skelOffset.Y, &g_skelOffset.Z);
    } else if (!strncmp(a, "airot", 5)) {
        g_aiRotSet = sscanf_s(a + 5, "%d %d %d", &g_aiRot.Pitch, &g_aiRot.Yaw, &g_aiRot.Roll) == 3;
    } else if (!strncmp(a, "rot", 3)) {
        sscanf_s(a + 3, "%d %d %d", &g_skelRot.Pitch, &g_skelRot.Yaw, &g_skelRot.Roll);
    } else if (!strncmp(a, "scale", 5)) {
        sscanf_s(a + 5, "%f", &g_skelScale);
    } else if (sscanf_s(a, "%d %47s", &id, cls, static_cast<unsigned>(sizeof(cls))) == 2 && id >= 0 && id < 255) {
        g_weaponClass[static_cast<uint8_t>(id)] = cls;  // e.g. !pvpweapon 200 Shotgun (fake body)
    } else {
        Log("puppet weapon: usage: !pvpweapon on|off | <player> <Class> | offset x y z | rot p y r | airot p y r|off | scale s");
        return true;
    }
    for (auto& kv : g_puppets) kv.second.appliedWeapon.clear();  // re-apply with the new settings
    Log("puppet weapon: models %s, skeletal offset (%.1f %.1f %.1f) rot (%d %d %d) scale %.2f", g_weaponModels ? "on" : "off",
        g_skelOffset.X, g_skelOffset.Y, g_skelOffset.Z, g_skelRot.Pitch, g_skelRot.Yaw, g_skelRot.Roll, g_skelScale);
    return true;
}

void* PuppetActor(uint8_t playerId) {
    auto it = g_puppets.find(playerId);
    return it == g_puppets.end() || !StampMatches(it->second.actor, it->second.stamp) ? nullptr : it->second.actor;
}

int PuppetOwnerOf(const void* actor) {
    if (!actor) return -1;
    for (auto& kv : g_puppets)
        if (kv.second.actor == actor) return kv.first;
    return -1;
}

bool g_puppetsEnabled = true;
void SetPuppetsEnabled(bool on) { g_puppetsEnabled = on; }

std::set<uint8_t> g_skipped;  // players that never get a body (SetPuppetSkipped)

void SetPuppetSkipped(uint8_t id, bool skip) {
    if (skip ? g_skipped.insert(id).second : g_skipped.erase(id) > 0)
        Log("puppet: player %u %s", id, skip ? "has no body (skipped)" : "gets a body again");
}

// Bodies of remote players that a save captured (3-Arcadia 12:45: the host's saves had no SaveGame
// hook, so Continue and the joiner's sync save brought the guest's old body back as an AI-less
// Splicer). A puppet is recognisable without any mark: a plain engine controller class
// (AIController/ScriptedController/Controller, never a BioShock AI controller, which every real
// Splicer has) and bDoNotTakeAnyDamage set. Dead real Splicers (no controller) never match.
int SweepLeftoverPuppets(void* level, int offLevel) {
    int n = 0, seen = 0;
    for (void* a : FindObjectsOfClass("ShockPawn", "", 4000)) {
        if (!a || ObjectName(a).rfind("Default__", 0) == 0) continue;
        if (PuppetOwnerOf(a) >= 0) continue;
        if (level && offLevel >= 0 && *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(a) + offLevel) != level) continue;
        const int offDel = FindPropertyOffset(a, "bDeleteMe");
        if (offDel >= 0 && (*reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(a) + offDel) & 0x200)) continue;
        if (!PuppetAlive(a)) continue;  // already retired (killed, hidden, moved out) by RemovePuppet
        void* ctrl = ActorController(a);
        if (!ctrl) continue;
        const std::string cc = ClassName(ctrl);
        if (cc != "AIController" && cc != "ScriptedController" && cc != "Controller") continue;
        const int offDmg = FindPropertyOffset(a, "bDoNotTakeAnyDamage");
        if (offDmg != 0x74C || !(*reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(a) + offDmg) & 0x2)) continue;
        ++seen;
        Puppet tmp;
        tmp.actor = a;
        tmp.stamp = StampOf(a);
        Log("puppet: leftover body %s (controller %s %s, no damage) from a save: removing it", ObjectName(a).c_str(), cc.c_str(),
            ObjectName(ctrl).c_str());
        RemovePuppet(tmp);
        ++n;
    }
    return n;
}

void UpdatePuppets(const std::vector<PlayerState>& remotes, const std::string& localMap, float dt) {
    // Leftover bodies from saves: swept for the first 30 s on each level (every 3 s), then every 30 s.
    {
        static void* s_sweepLevel = nullptr;
        static DWORD s_levelAt = 0, s_lastSweep = 0;
        static int s_total = 0;
        void* lvl = nullptr;
        int offLvl = -1;
        if (void* pawn = ReadLocalPlayer().pawn) {
            offLvl = FindPropertyOffset(pawn, "Level");
            if (offLvl >= 0) lvl = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(pawn) + offLvl);
        }
        const DWORD now = GetTickCount();
        if (lvl && lvl != s_sweepLevel) {
            s_sweepLevel = lvl;
            s_levelAt = now;
            s_lastSweep = 0;
            s_total = 0;
        }
        const DWORD every = now - s_levelAt < 30000 ? 3000 : 30000;
        if (lvl && now - s_lastSweep >= every) {
            s_lastSweep = now;
            const int n = SweepLeftoverPuppets(lvl, offLvl);
            s_total += n;
            static void* s_reported = nullptr;
            const bool summary = now - s_levelAt >= 27000 && s_reported != lvl;
            if (summary) s_reported = lvl;
            if (n || summary)
                Log("puppet: leftover sweep on %s: %d removed now, %d on this level so far", localMap.c_str(), n, s_total);
        }
    }
    // A save load of the SAME map (e.g. a joiner reloading the host's save) keeps the map name but
    // destroys every actor, so also watch the level object (the local pawn's Actor.Level).
    static void* s_level = nullptr;
    void* level = nullptr;
    if (void* pawn = ReadLocalPlayer().pawn) {
        static int offLevel = -2;
        if (offLevel == -2) offLevel = FindPropertyOffset(pawn, "Level");
        if (offLevel >= 0) level = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(pawn) + offLevel);
    }
    const bool levelChanged = level && s_level && level != s_level;
    if (level) s_level = level;
    if (localMap != g_puppetMap || levelChanged) {
        if (levelChanged && localMap == g_puppetMap) Log("puppet: level reloaded (same map), respawning bodies");
        ForgetPuppets();  // old level's actors were destroyed with it
        g_puppetMap = localMap;
    }
    if (!g_puppetsEnabled) {
        for (auto& kv : g_puppets) RemovePuppet(kv.second);
        g_puppets.clear();
        return;
    }
    // Remove puppets whose player left, went stale or is in another map.
    for (auto it = g_puppets.begin(); it != g_puppets.end();) {
        const PlayerState* r = nullptr;
        for (auto& x : remotes)
            if (x.id == it->first) r = &x;
        if (!r || r->ageMs > kStaleMs || r->map != localMap || g_skipped.count(it->first)) {
            RemovePuppet(it->second);
            it = g_puppets.erase(it);
        } else {
            ++it;
        }
    }
    for (auto& r : remotes) {
        if (r.map != localMap || r.ageMs > kStaleMs || g_skipped.count(r.id)) continue;
        Puppet& p = g_puppets[r.id];
        // Dead player (PvP or enemies): kill the body so it ragdolls like any Splicer, and leave the
        // corpse. A fresh body spawns where the player respawns (Vita-Chamber), so the teleport is
        // never seen as the body running across the level.
        if (r.flags & kPlayerDead) {
            // Try for up to ~1 s (the body may still be mid-move this frame), then hide it.
            if (p.actor && !p.downed) {
                if (p.killTries < 12) {
                    ++p.killTries;
                    if (!TryKillPuppetBody(p, r.id)) continue;
                } else {
                    HidePuppetBody(p, r.id);
                }
            }
            p.downed = true;
            continue;
        }
        if (p.downed) {
            // Keep a real corpse (ragdoll: PHYS_Havok 1). A body that "died" but still stands
            // (LAN test: standing bodies where players had died) is removed like a hidden one.
            uint8_t phys = 0xFF;
            const int offPhys = p.actor ? FindPropertyOffset(p.actor, "Physics") : -1;
            if (offPhys >= 0) ReadByteSafe(reinterpret_cast<uintptr_t>(p.actor) + offPhys, phys);
            if (p.actor && (p.hidden || phys != 1)) {
                if (!p.hidden) Log("puppet: player %u corpse never fell (physics %u); removing it", r.id, phys);
                RemovePuppet(p);
            }
            p = Puppet{};
            p.retryIn = 0.5f;  // let the interpolation settle at the new spot first
            Log("puppet: player %u is back; new body at the respawn point", r.id);
            continue;
        }
        if (!p.actor) {
            if (g_spawnHoldUntil && static_cast<int>(GetTickCount() - g_spawnHoldUntil) < 0) continue;  // a save is in progress
            if (p.retryIn > 0.f) {
                p.retryIn -= dt;
                continue;
            }
            // Shift 14 (5-Ryan 21:36): the only body class there is SpawnedDecoyHumanAI (Target Dummy), and the game
            // keeps one decoy at a time: each new body ended the other player's, an endless respawn loop. With a
            // decoy fallback only one remote player has a body: the leader first, else the lowest id.
            if (g_fallback.searched && g_fallback.cls && ObjectName(g_fallback.cls).find("Decoy") != std::string::npos) {
                const std::string& leader = AutopilotLeaderName();
                const bool mine = !leader.empty() && _stricmp(r.name.c_str(), leader.c_str()) == 0;
                uint8_t holder = 0xFF;
                for (auto& kv : g_puppets)
                    if (kv.first != r.id && kv.second.actor && kv.second.kind == &kFallbackBody) holder = kv.first;
                if (holder != 0xFF) {
                    bool holderIsLeader = false;
                    for (auto& x : remotes)
                        if (x.id == holder) holderIsLeader = !leader.empty() && _stricmp(x.name.c_str(), leader.c_str()) == 0;
                    if (mine && !holderIsLeader) {
                        Log("puppet: one decoy body at a time here: player %u's goes to the leader (player %u)", holder, r.id);
                        RemovePuppet(g_puppets[holder]);
                        g_puppets[holder] = Puppet{};
                        g_puppets[holder].retryIn = 60.f;
                    } else {
                        static DWORD said = 0;
                        if (GetTickCount() - said > 60000) {
                            said = GetTickCount();
                            Log("puppet: one decoy body at a time here (player %u has it): none for player %u", holder, r.id);
                        }
                        p.retryIn = 30.f;
                        continue;
                    }
                }
            }
            p = Puppet{};
            p.retryIn = 5.f;  // at most one spawn attempt per player every 5 s, whatever happens below
            p.actor = SpawnPuppet(r, &p.kind);
            if (!p.actor) continue;
            p.stamp = StampOf(p.actor);
            g_bodySpawnMs[r.id] = GetTickCount();
            SetupAnimations(p);
        }
        // 2026-12-25 (5-Hephaestus 04:43 guest crash): the level deleted the host's body; PuppetAlive then read
        // freed memory, so frames of writes (location, hide, animation) could land in it before RemovePuppet's
        // ActorLive check saw it. The body's identity is checked first, every tick; a stale pointer is dropped
        // with no call and no write.
        if (!StampMatches(p.actor, p.stamp) || !ActorLive(p.actor)) {
            // Shift 44 (1-Medical): a guest standing where the game deletes a new body at once (teleported into a
            // spot it rejects) got a new body every second for minutes (700+ spawns): the Shift 13 limit applies here
            // too (3 bodies gone within 5 s of their spawn: none for 120 s).
            int& quick = g_bodyQuickDeaths[r.id];
            quick = GetTickCount() - g_bodySpawnMs[r.id] < 5000 ? quick + 1 : 0;
            Log("puppet: body %p for player %u is no longer the object we spawned (freed or reused): dropping it, no calls%s",
                p.actor, r.id, quick >= 3 ? "; gone within 5 s of its spawn 3 times: no body for 120 s" : "");
            p = Puppet{};
            p.retryIn = quick >= 3 ? 120.f : 1.f;
            if (quick >= 3) quick = 0;
            continue;
        }
        if (!PuppetAlive(p.actor)) {
            // Shift 13: a body that ends within 5 s of its spawn 3 times running is not respawned for 120 s (no loop).
            int& quick = g_bodyQuickDeaths[r.id];
            quick = GetTickCount() - g_bodySpawnMs[r.id] < 5000 ? quick + 1 : 0;
            RemovePuppet(p);
            p.retryIn = quick >= 3 ? 120.f : 1.f;
            Log("puppet: body for player %u died or was deleted; %s", r.id,
                quick >= 3 ? "ended within 5 s of its spawn 3 times: no body for 120 s" : "respawning");
            if (quick >= 3) quick = 0;
            continue;
        }
        // Body follows the player's weapon (pistol / rifle-type / melee) when that body is loaded
        // here; the switch waits until the weapon has been held for a second.
        {
            auto wk = g_weaponKind.find(r.id);
            const BodyKind* pref = wk == g_weaponKind.end() ? nullptr : PreferredBody(wk->second);
            p.kindMismatch = (pref && pref != p.kind) ? p.kindMismatch + dt : 0.f;
            if (p.kindMismatch > 1.f) {
                Log("puppet: player %u switched weapon kind %d; changing body %s -> %s", r.id, wk->second,
                    p.kind ? p.kind->cls : "?", pref->cls);
                RemovePuppet(p);
                p.retryIn = 0.f;
                continue;
            }
        }
        // 2026-12-23 (user: in the 1-Welcome PlasmidOD overdose the other player's body lay on the floor and slid
        // around): while its player is in a scripted pose (physics 0 or 3: root motion, forced-camera scenes) for
        // over 1.5 s, the body is hidden; shown again once that player walks, falls or swims.
        {
            const bool scripted = r.physics == 0 || r.physics == 3;
            p.scriptedFor = scripted ? p.scriptedFor + dt : 0.f;
            const bool want = p.scriptedFor > 1.5f;
            if (want != p.sceneHidden && !p.downed) {
                p.sceneHidden = want;
                uint32_t v = want ? 1u : 0u;
                CallFunction(p.actor, L"SetHidden", &v, sizeof(v));
                Log("puppet: player %u %s (physics %u)", r.id, want ? "is in a scripted scene: body hidden" : "left the scripted scene: body shown",
                    static_cast<unsigned>(r.physics));
            }
        }
        if (NeedsNewBodyForModel(p, r.id)) {
            Log("puppet: player %u switched to %s while the body shows another skeletal model; new body", r.id,
                g_weaponClass[r.id].c_str());
            RemovePuppet(p);
            p.retryIn = 0.f;
            continue;
        }
        // The net layer already interpolates (~100 ms behind); just place the body.
        if (!p.placed) {
            p.lastPos = r.location;
            p.placed = true;
        }
        // Accuracy check (the user: the host's jump did not show on the guest, the body looked out of
        // place): how far the engine moved the body since we placed it last frame (its own physics),
        // logged every 5 s with the body's physics mode and the reported vertical speed.
        {
            struct Acc {
                float maxDrift = 0.f, sumDrift = 0.f, maxVz = 0.f;
                int n = 0;
                DWORD at = 0;
            };
            static std::map<uint8_t, Acc> s_acc;
            Acc& ac = s_acc[r.id];
            const int offLoc = FindPropertyOffset(p.actor, "Location");
            FVector cur{};
            if (p.placed && offLoc >= 0) {
                cur = *reinterpret_cast<FVector*>(reinterpret_cast<uintptr_t>(p.actor) + offLoc);
                const float dx = cur.X - p.pos.X, dy = cur.Y - p.pos.Y, dz = cur.Z - p.pos.Z;
                const float d = sqrtf(dx * dx + dy * dy + dz * dz);
                ac.maxDrift = (std::max)(ac.maxDrift, d);
                ac.sumDrift += d;
                ac.maxVz = (std::max)(ac.maxVz, fabsf(r.velocity.Z));
                ++ac.n;
            }
            const DWORD now = GetTickCount();
            if (ac.n && now - ac.at >= 5000) {
                uint8_t phys = 0xFF;
                const int offPhys = FindPropertyOffset(p.actor, "Physics");
                if (offPhys >= 0) ReadByteSafe(reinterpret_cast<uintptr_t>(p.actor) + offPhys, phys);
                Log("puppet acc: player %u body drift between frames avg %.1f max %.1f uu (physics %u), reported vz max %.0f, "
                    "reported age %u ms, speed %.0f",
                    r.id, ac.sumDrift / ac.n, ac.maxDrift, phys, ac.maxVz, r.ageMs,
                    sqrtf(r.velocity.X * r.velocity.X + r.velocity.Y * r.velocity.Y));
                ac = Acc{};
                ac.at = now;
            }
        }
        p.pos = r.location;
        MoveActorTo(p.actor, p.pos, true);
        SetActorRotation(p.actor, FRotator{0, (r.rotation.Yaw + CombatAimYawOffset(r.id)) & 0xFFFF, 0});
        Animate(p, r, dt);
        UpdateWeaponModel(p, r.id);
    }
}
}  // namespace coop
