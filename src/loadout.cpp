// PvP-mode loadout: full arsenal during FFA/TDM/Horde rounds, real inventory back afterwards.
//
// Where things live (re/packages classdumps + disassembly; offsets come from reflection at runtime):
//   ShockPawn.Holdables (array<Holdable>, Travel)     the weapon actors. ShockPawn.GiveWeapon("ShockGame.X")
//       allocates one and AddAvailableHoldable()s it (PlayerAddAvailableHoldable equips it).
//       RemoveAvailableHoldable() only unlists it (and Equip(None)s); vanilla leaves the actor alive.
//   Weapon.UpgradeStats (array<UpgradeableWeaponStat>)  Power to the People: StatName, PointsAllocated,
//       MaxUpgradePoints (1 per stat, 2 stats per weapon). Weapon.AddStatUpgrade(StatName) (native
//       0x22E570) is the vanilla path: PointsAllocated++, then GiveAltFireMod/GiveStrictlySuperiorMod
//       (visible attachment, bGiven) and, unless ShockPlayer.DontRetriggerWeaponModEffectEvents, the
//       'Upgraded' effect events. The gameplay bonus is a Mod in ShockPawn.ModManager.Mods (TMap at +0x50,
//       pairs {HashNext, FName key, Mod*} 16 bytes) that ShockPawn.ModifyStat reads. It also calls
//       PlayerStatsManager.WeaponUpgraded -> achievements.
//   InventoryManager.ItemInventory/ComponentInventory -> Inventory.ItemSlots[120] -> ItemStack{ItemClass,
//       StackSize}: ammo, hypos, film, components. ShockPlayer.GiveItemClass(n, cls) adds,
//       UseUpAmmo/UseUpItem(cls, n) removes. Clip rounds are Weapon.RoundsRemaining (separate).
//   ShockPlayer.PlasmidManager: AvailablePlasmids (array<name>), Tracks[5] (PlasmidTrack: UnlockedSlots,
//       Plasmids[6]); track 1 = active plasmids, 2-4 tonics. Natives AddAvailablePlasmid,
//       RemoveAvailablePlasmid, EquipPlasmid(name, slot), UnEquipPlasmid, Unlock/LockTrackSlot,
//       GetNumTrackSlots. AddAvailablePlasmid replaces a lower tier ("PlasmidReplacement").
//   ShockPlayer.BioAmmo/MaxBioAmmo (EVE), Credits, ADAM.
//   There are cheats (ShockCheatManager GiveAll/GiveAllPlasmids/FillPlasmids/GEP), but GiveAll iterates
//   config arrays that are empty in this build and GiveAllPlasmids execs a missing AllPlasmids.ini; the
//   functions they call are used directly instead.
//
// Achievements: AddAvailablePlasmid, Unlock/LockTrackSlot and AddStatUpgrade report to the player's
//   AwardAchievementsManager / the controller's PlayerStatsManager through UObject::ProcessEvent
//   (vtable slot 3). While we change the inventory, both objects get a private copy of their vtable whose
//   slot 3 drops the call ([PvP] LoadoutBlockAchievements=1). Nothing else uses these objects meanwhile.
//
// Life cycle (each machine, own player only; a Server=1 copy has no player and does nothing):
//   round leaves idle (warmup/countdown/match/results/travel, mode enabled in LoadoutModes)
//       -> snapshot the real inventory (once) -> grant.
//   every LoadoutCheckSeconds while granted: missing weapons/upgrades/plasmids are given again; ammo and
//       EVE are topped up in the modes of LoadoutTopUp; after a death (Vita-Chamber / arena respawn) or a
//       new pawn (level travel, sync load) everything is refilled once.
//   mode off / round idle -> restore the snapshot on the current pawn, then forget it. If the pawn changed
//       meanwhile and no longer carries the loadout (another save was loaded), the snapshot is dropped
//       instead (logged in full).
//   Saves: the SaveGame hook puts the real inventory back for the save and grants again afterwards
//       (LoadoutSaveSwap=1 for story/auto saves; LoadoutSaveSwapSync for the BSCoopSync join/travel save,
//       default 0 because joiners get granted again anyway).
//   Granted weapon actors that leave the inventory are hidden and destroyed once nothing holds them.
#include "loadout.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "config.h"
#include "engine.h"
#include "log.h"
#include "perf.h"
#include "pvpmodes.h"
#include "scripthook.h"
#include "server.h"
#include "worldsync.h"

namespace coop {
namespace {
// ---- memory helpers (SEH; engine memory) ------------------------------------------------------------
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
bool ReadBytes(uintptr_t a, void* dst, size_t n) {
    if (a < 0x10000) return false;
    __try {
        memcpy(dst, reinterpret_cast<const void*>(a), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
uintptr_t U(const void* p) { return reinterpret_cast<uintptr_t>(p); }
void* P(uintptr_t a) { return reinterpret_cast<void*>(a); }

template <typename T>
T Prop(const void* obj, const char* name, T def) {
    const int off = obj ? FindPropertyOffset(obj, name) : -1;
    T v = def;
    if (off < 0 || !Rd(U(obj) + off, v)) return def;
    return v;
}
template <typename T>
bool SetProp(void* obj, const char* name, const T& v) {
    const int off = obj ? FindPropertyOffset(obj, name) : -1;
    return off >= 0 && Wr(U(obj) + off, v);
}
void* PropPtr(const void* obj, const char* name) { return Prop<void*>(obj, name, nullptr); }
// First bool of its 32-bit word (bit 0x1): disableInventoryWarnings, DontRetriggerWeaponModEffectEvents,
// WeaponModAttachment.bGiven, Weapon.UsesAmmunition.
bool BoolBit0(const void* obj, const char* name, bool def) {
    const int off = obj ? FindPropertyOffset(obj, name) : -1;
    uint32_t w = 0;
    if (off < 0 || !Rd(U(obj) + off, w)) return def;
    return (w & 1u) != 0;
}
bool SetBoolBit0(void* obj, const char* name, bool v) {
    const int off = obj ? FindPropertyOffset(obj, name) : -1;
    uint32_t w = 0;
    if (off < 0 || !Rd(U(obj) + off, w)) return false;
    w = v ? (w | 1u) : (w & ~1u);
    return Wr(U(obj) + off, w);
}

struct TArr {
    uintptr_t data = 0;
    int32_t num = 0, max = 0;
};
bool ReadArr(const void* obj, const char* name, TArr& a) {
    const int off = obj ? FindPropertyOffset(obj, name) : -1;
    if (off < 0 || !ReadBytes(U(obj) + off, &a, sizeof(a))) return false;
    return a.num >= 0 && a.num <= 100000 && (a.num == 0 || a.data >= 0x10000);
}
std::vector<void*> ReadPtrArray(const void* obj, const char* name, int maxN = 512) {
    std::vector<void*> out;
    TArr a;
    if (!ReadArr(obj, name, a) || a.num > maxN) return out;
    out.resize(a.num);
    if (a.num && !ReadBytes(a.data, out.data(), a.num * 4)) out.clear();
    return out;
}

bool Deleted(const void* a) {
    const int off = a ? FindPropertyOffset(a, "bDeleteMe") : -1;  // Actor, bit 0x200
    uint32_t v = 0;
    return !a || (off >= 0 && Rd(U(a) + off, v) && (v & 0x200));
}
float Health(void* pawn) { return Prop<float>(pawn, "Health", 0.f); }
FNameValue ObjFName(const void* obj) {  // UObject.Name
    FNameValue n;
    Rd(U(obj) + 0x28, n);
    return n;
}
std::string NameText(const FNameValue& n) { return n.index ? NameEntryText(n) : std::string("None"); }
bool SameName(const FNameValue& a, const FNameValue& b) { return a.index == b.index && a.number == b.number; }
FNameValue NameOf(const char* s) {
    FNameValue n;
    std::wstring w(s, s + strlen(s));
    LookupName(w.c_str(), n);
    return n;
}
std::string Lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}
bool HasI(const std::string& s, const std::string& sub) { return Lower(s).find(Lower(sub)) != std::string::npos; }

// Class objects: UStruct::SuperField at 0x40.
bool ClassDerivesFrom(void* cls, const char* base) {
    uintptr_t c = U(cls);
    for (int d = 0; c && d < 32; ++d) {
        if (ObjectName(P(c)) == base) return true;
        uintptr_t sup = 0;
        if (!Rd(c + 0x40, sup)) break;
        c = sup;
    }
    return false;
}

// ---- script calls with named parameters -----------------------------------------------------------
struct Layout {
    int size = -1;
    std::map<std::string, int> off;
    int at(const char* n) const {
        auto it = off.find(n);
        return it == off.end() ? -1 : it->second;
    }
};
const Layout* GetLayout(void* obj, const wchar_t* name) {
    void* fn = obj ? FindFunctionObject(obj, name) : nullptr;
    if (!fn) return nullptr;
    static std::map<void*, Layout> cache;
    auto it = cache.find(fn);
    if (it != cache.end()) return &it->second;
    Layout L;
    uint16_t size = 0;
    if (!Rd(U(fn) + 0xBA, size)) return nullptr;  // UFunction.ParmsSize
    L.size = size;
    uintptr_t f = 0;
    Rd(U(fn) + 0x5C, f);  // UStruct.Children
    for (int guard = 0; f && guard < 64; ++guard) {
        int off = -1;
        if (Rd(f + 0x74, off)) L.off[ObjectName(P(f))] = off;  // UProperty.Offset
        uintptr_t next = 0;
        if (!Rd(f + 0x44, next)) break;  // UField.Next
        f = next;
    }
    return &(cache[fn] = L);
}

class Inv {
public:
    Inv(void* obj, const wchar_t* name) : obj_(obj), name_(name) {
        L_ = obj ? GetLayout(obj, name) : nullptr;
        if (!L_ || L_->size < 0 || L_->size > 1024) {
            bad_ = true;
            why_ = obj ? "no such function" : "no object";
        } else {
            buf_.assign(static_cast<size_t>(L_->size) + 8, 0);
        }
    }
    template <typename T>
    Inv& Arg(const char* p, const T& v) {
        if (bad_) return *this;
        const int o = L_->at(p);
        if (o < 0 || o + static_cast<int>(sizeof(T)) > L_->size) {
            bad_ = true;
            why_ = std::string("no parameter ") + p;
        } else {
            memcpy(buf_.data() + o, &v, sizeof(T));
        }
        return *this;
    }
    bool Run() {
        if (bad_) {
            static std::set<std::string> told;
            std::string key = std::string(Narrow(name_)) + "|" + why_;
            if (told.insert(key).second) Log("loadout: cannot call %s on %s: %s", Narrow(name_).c_str(),
                                             obj_ ? ClassName(obj_).c_str() : "null", why_.c_str());
            return false;
        }
        ran_ = CallFunction(obj_, name_, buf_.data(), buf_.size());
        return ran_;
    }
    template <typename T>
    T Ret(T def) const {
        if (!ran_ || !L_) return def;
        const int o = L_->at("ReturnValue");
        T v = def;
        if (o >= 0 && o + static_cast<int>(sizeof(T)) <= L_->size) memcpy(&v, buf_.data() + o, sizeof(T));
        return v;
    }
    static std::string Narrow(const wchar_t* w) {
        std::string s;
        for (; w && *w; ++w) s += static_cast<char>(*w < 128 ? *w : '?');
        return s;
    }

private:
    void* obj_;
    const wchar_t* name_;
    const Layout* L_ = nullptr;
    std::vector<uint8_t> buf_;
    bool bad_ = false, ran_ = false;
    std::string why_;
};

struct FStrRaw {
    const wchar_t* data;
    int32_t num, max;
};

// ---- settings (coop.ini [PvP]) ----------------------------------------------------------------------------
struct Settings {
    bool enabled = true;                         // ModeLoadout
    bool modes[4] = {false, true, true, true};   // LoadoutModes (index: 1 ffa, 2 tdm, 3 horde)
    bool topUp[4] = {false, false, false, true}; // LoadoutTopUp
    int checkSec = 2;                            // LoadoutCheckSeconds
    bool refillOnRespawn = true;                 // LoadoutRefillOnRespawn
    bool upgrades = true;                        // LoadoutUpgrades
    std::vector<std::string> weapons;            // LoadoutWeapons
    std::vector<std::vector<std::string>> plasmids;  // LoadoutPlasmids (a|b|c = first that works)
    // LoadoutHordePlasmids: Horde starts with these (user 2026-12-23: "start with fewer, buy more" in the ADAM shop);
    // empty = Horde uses LoadoutPlasmids like FFA/TDM.
    std::vector<std::vector<std::string>> hordePlasmids;
    int plasmidSlots = 6;                        // LoadoutPlasmidSlots
    int eveHypos = 5, medHypos = 0;              // LoadoutEveHypos, LoadoutMedHypos
    float ammoScale = 1.f;                       // LoadoutAmmoScale
    bool saveSwap = true, saveSwapSync = false;  // LoadoutSaveSwap, LoadoutSaveSwapSync
    bool blockAchievements = true;               // LoadoutBlockAchievements
};
Settings g_set;

constexpr const char* kDefWeapons = "Wrench,Pistol,MachineGun,Shotgun,GrenadeLauncher,ChemicalThrower,Crossbow";
constexpr const char* kDefPlasmids =
    "ElectricBoltThree|ElectricBoltTwo|ElectricBolt,IncinerationThree|IncinerationTwo|Incineration,"
    "IcicleAssaultThree|IcicleAssaultTwo|IcicleAssault,Telekinesis,AirBlastTwo|AirBlast,"
    "SpringboardTrapTwo|SpringboardTrap,InsectSwarmPlasmidThree|InsectSwarmPlasmidTwo|InsectSwarmPlasmid";
// Lowest loaded tier first: the shop sells the upgrades.
constexpr const char* kDefHordePlasmids =
    "ElectricBolt|ElectricBoltTwo|ElectricBoltThree,Incineration|IncinerationTwo|IncinerationThree";
const char* const kModeNames[4] = {"off", "ffa", "tdm", "horde"};

std::string IniStr(const wchar_t* key, const char* def) {
    std::wstring wdef(def, def + strlen(def));
    wchar_t buf[2048];
    GetPrivateProfileStringW(L"PvP", key, wdef.c_str(), buf, 2048, ConfigPath().c_str());
    std::string s;
    for (const wchar_t* p = buf; *p; ++p) s += static_cast<char>(*p < 128 ? *p : '?');
    return s;
}
int IniInt(const wchar_t* key, int def, int lo, int hi) {
    int v = static_cast<int>(GetPrivateProfileIntW(L"PvP", key, def, ConfigPath().c_str()));
    return v < lo ? lo : v > hi ? hi : v;
}
std::vector<std::string> Split(const std::string& s, const char* seps) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s + seps[0]) {
        if (strchr(seps, c)) {
            size_t b = cur.find_first_not_of(" \t"), e = cur.find_last_not_of(" \t");
            if (b != std::string::npos) out.push_back(cur.substr(b, e - b + 1));
            cur.clear();
        } else {
            cur += c;
        }
    }
    return out;
}
void ParseModes(const std::string& s, bool out[4]) {
    for (int i = 0; i < 4; ++i) out[i] = false;
    for (auto& m : Split(s, ",; ")) {
        const std::string l = Lower(m);
        if (l == "all") out[1] = out[2] = out[3] = true;
        for (int i = 1; i < 4; ++i)
            if (l == kModeNames[i]) out[i] = true;
    }
}
std::string ModesText(const bool m[4]) {
    std::string s;
    for (int i = 1; i < 4; ++i)
        if (m[i]) s += (s.empty() ? "" : ",") + std::string(kModeNames[i]);
    return s.empty() ? "none" : s;
}

void LoadSettings() {
    g_set.enabled = IniInt(L"ModeLoadout", 1, 0, 1) != 0;
    ParseModes(IniStr(L"LoadoutModes", "ffa,tdm,horde"), g_set.modes);
    ParseModes(IniStr(L"LoadoutTopUp", "horde"), g_set.topUp);
    g_set.checkSec = IniInt(L"LoadoutCheckSeconds", 2, 1, 60);
    g_set.refillOnRespawn = IniInt(L"LoadoutRefillOnRespawn", 1, 0, 1) != 0;
    g_set.upgrades = IniInt(L"LoadoutUpgrades", 1, 0, 1) != 0;
    g_set.weapons = Split(IniStr(L"LoadoutWeapons", kDefWeapons), ",; ");
    g_set.plasmids.clear();
    for (auto& e : Split(IniStr(L"LoadoutPlasmids", kDefPlasmids), ",;")) g_set.plasmids.push_back(Split(e, "| "));
    g_set.hordePlasmids.clear();
    for (auto& e : Split(IniStr(L"LoadoutHordePlasmids", kDefHordePlasmids), ",;")) g_set.hordePlasmids.push_back(Split(e, "| "));
    g_set.plasmidSlots = IniInt(L"LoadoutPlasmidSlots", 6, 0, 6);
    g_set.eveHypos = IniInt(L"LoadoutEveHypos", 5, 0, 99);
    g_set.medHypos = IniInt(L"LoadoutMedHypos", 0, 0, 99);
    g_set.ammoScale = static_cast<float>(IniInt(L"LoadoutAmmoPercent", 100, 1, 1000)) / 100.f;
    g_set.saveSwap = IniInt(L"LoadoutSaveSwap", 1, 0, 1) != 0;
    g_set.saveSwapSync = IniInt(L"LoadoutSaveSwapSync", 0, 0, 1) != 0;
    g_set.blockAchievements = IniInt(L"LoadoutBlockAchievements", 1, 0, 1) != 0;
}

void LogSettings() {
    std::string pl;
    for (auto& alts : g_set.plasmids) {
        std::string a;
        for (auto& x : alts) a += (a.empty() ? "" : "|") + x;
        pl += (pl.empty() ? "" : ", ") + a;
    }
    std::string w;
    for (auto& x : g_set.weapons) w += (w.empty() ? "" : ",") + x;
    Log("loadout: settings ModeLoadout=%d modes=%s topUp=%s check=%ds refillOnRespawn=%d upgrades=%d weapons=%s "
        "plasmids(%d slots)=%s eveHypos=%d medHypos=%d ammo=%.0f%% saveSwap=%d saveSwapSync=%d blockAchievements=%d",
        g_set.enabled, ModesText(g_set.modes).c_str(), ModesText(g_set.topUp).c_str(), g_set.checkSec,
        g_set.refillOnRespawn, g_set.upgrades, w.c_str(), g_set.plasmidSlots, pl.c_str(), g_set.eveHypos,
        g_set.medHypos, g_set.ammoScale * 100.f, g_set.saveSwap, g_set.saveSwapSync, g_set.blockAchievements);
}

// Base carrying capacity per ammo type (re/ini/Weapons.ini MaximumStackSize), x GetStackSizeModifier().
struct AmmoCap {
    const char* cls;
    int cap;
};
const AmmoCap kAmmo[] = {
    {"Pistol_Bullet", 48},          {"Pistol_AntiPersonnel", 24},          {"Pistol_ArmorPiercing", 24},
    {"Shotgun_00Buck", 48},         {"Shotgun_IonicBuck", 24},             {"Shotgun_HighExplosiveBuck", 24},
    {"Crossbow_Bolt", 48},          {"Crossbow_TrapBolt", 24},             {"Crossbow_SuperHeatedBolt", 24},
    {"GrenadeLauncher_FragGrenade", 12}, {"GrenadeLauncher_RPG", 6},       {"GrenadeLauncher_StickyGrenade", 6},
    {"ChemicalThrower_Kerosene", 400}, {"ChemicalThrower_LiquidNitrogen", 200}, {"ChemicalThrower_IonicGel", 200},
    {"MachineGun_Bullet", 360},     {"MachineGun_FrozenBullet", 180},      {"MachineGun_ArmorPiercingBullet", 180},
};
// Upgrade mods the effect system might add under names of their own: cleaned up by weapon name too.
const char* const kWeaponNames[] = {"Pistol", "MachineGun", "Shotgun", "GrenadeLauncher", "ChemicalThrower", "Crossbow"};

// ---- classes by name (cached; FindLoadedClass scans every object) ------------------------------------
// True while obj is still registered in GObjects at its own index (not freed or reused); as combat.cpp.
bool LiveObject(const void* obj) {
    constexpr uintptr_t kRvaGObjData = 0x1897E5C, kRvaGObjNum = 0x1897E60;
    if (!obj) return false;
    const uintptr_t base = ExeBase();
    int32_t idx = -1, num = 0;
    uintptr_t data = 0, at = 0;
    const uintptr_t o = reinterpret_cast<uintptr_t>(obj);
    if (!Rd(o + 4, idx) || !Rd(base + kRvaGObjData, data) || !Rd(base + kRvaGObjNum, num)) return false;
    if (idx < 0 || idx >= num || !Rd(data + idx * 4, at)) return false;
    return at == o;
}

void* ClassByName(const std::string& shortName, void* anyObj) {
    struct Entry {
        void* cls;
        DWORD tick;
    };
    static std::map<std::string, Entry> cache;
    auto it = cache.find(shortName);
    // 2026-12-24 (7-Science arrival, guest): a class loaded on demand is freed at the next level change, and the cached
    // pointer then named garbage ("?1048705 0/5", "Probe411 0/7") in the travel restore, which gave and took items of it.
    // A cached class counts only while it is still that live object.
    if (it != cache.end() && it->second.cls && (!LiveObject(it->second.cls) || ObjectName(it->second.cls) != shortName)) {
        Log("loadout: cached class %s was freed (level change): looking it up again", shortName.c_str());
        cache.erase(it);
        it = cache.end();
    }
    if (it != cache.end() && (it->second.cls || GetTickCount() - it->second.tick < 30000)) return it->second.cls;
    void* cls = FindLoadedClass(shortName.c_str());
    if (!cls && anyObj) {  // not loaded yet: Object.DynamicLoadObject("ShockGame.X", class'Class', true)
        void* classCls = FindLoadedClass("Class");
        std::wstring path = L"ShockGame.";
        path += std::wstring(shortName.begin(), shortName.end());
        FStrRaw s{path.c_str(), static_cast<int32_t>(path.size() + 1), static_cast<int32_t>(path.size() + 1)};
        Inv c(anyObj, L"DynamicLoadObject");
        c.Arg("ObjectName", s).Arg("ObjectClass", classCls);
        uint32_t one = 1;
        c.Arg("MayFail", one);
        if (classCls && c.Run()) cls = c.Ret<void*>(nullptr);
        Log("loadout: class %s not loaded; DynamicLoadObject -> %p", shortName.c_str(), cls);
    }
    cache[shortName] = Entry{cls, GetTickCount()};
    return cls;
}

// ---- achievement guard -----------------------------------------------------------------------------------
constexpr uintptr_t kRvaProcessEvent = 0x725EF0;  // UObject::ProcessEvent, vtable slot 3
constexpr int kVtblCopy = 160;
struct VSwap {
    uintptr_t obj = 0, origVptr = 0;
    uintptr_t fake[kVtblCopy] = {};
};
VSwap g_vswap[2];
int g_blockedEvents = 0;
std::vector<std::string> g_blockedNames;

void __fastcall BlockedProcessEvent(void* self, void* /*edx*/, void* func, void* /*parms*/, void* /*result*/) {
    ++g_blockedEvents;
    if (g_blockedNames.size() < 40) g_blockedNames.push_back(ClassName(self) + "." + ObjectName(func));
}

bool SwapIn(VSwap& s, void* obj, const char* what) {
    s.obj = 0;
    uintptr_t vptr = 0, slot3 = 0;
    if (!obj || !Rd(U(obj), vptr) || !Rd(vptr + 12, slot3)) return false;
    if (slot3 != ExeBase() + kRvaProcessEvent) {
        static bool told = false;
        if (!told) Log("loadout: %s vtable slot 3 is %p, not UObject::ProcessEvent; achievements not blocked", what,
                       P(slot3));
        told = true;
        return false;
    }
    for (int i = 0; i < kVtblCopy; ++i)
        if (!Rd(vptr + 4 * i, s.fake[i])) s.fake[i] = 0;
    s.fake[3] = reinterpret_cast<uintptr_t>(&BlockedProcessEvent);
    if (!Wr(U(obj), reinterpret_cast<uintptr_t>(s.fake))) return false;
    s.obj = U(obj);
    s.origVptr = vptr;
    return true;
}
void SwapOut(VSwap& s) {
    if (!s.obj) return;
    uintptr_t cur = 0;
    if (Rd(s.obj, cur) && cur == reinterpret_cast<uintptr_t>(s.fake)) Wr(s.obj, s.origVptr);
    s.obj = 0;
}

// Everything that changes the inventory runs inside one of these: no other module's script hooks,
// inventory warnings/pop-ups off, achievement reports dropped.
int g_opDepth = 0;
class OpGuard {
public:
    OpGuard(void* pawn, void* controller) : pawn_(pawn) {
        if (g_opDepth++ > 0) return;
        outer_ = true;
        oldWarn_ = BoolBit0(pawn, "disableInventoryWarnings", false);
        SetBoolBit0(pawn, "disableInventoryWarnings", true);
        blockedBefore_ = g_blockedEvents;
        if (g_set.blockAchievements) {
            SwapIn(g_vswap[0], PropPtr(pawn, "AwardAchievementsManager"), "AwardAchievementsManager");
            void* psm = nullptr;
            if (controller) {
                Inv c(controller, L"GetPlayerStatsManager");
                if (c.Run()) psm = c.Ret<void*>(nullptr);
            }
            SwapIn(g_vswap[1], psm, "PlayerStatsManager");
        }
    }
    ~OpGuard() {
        if (!outer_) {
            --g_opDepth;
            return;
        }
        SwapOut(g_vswap[0]);
        SwapOut(g_vswap[1]);
        SetBoolBit0(pawn_, "disableInventoryWarnings", oldWarn_);
        if (g_blockedEvents != blockedBefore_) {
            std::string names;
            for (auto& n : g_blockedNames) names += (names.empty() ? "" : ", ") + n;
            Log("loadout: dropped %d achievement/stat events (%s)", g_blockedEvents - blockedBefore_, names.c_str());
        }
        g_blockedNames.clear();
        --g_opDepth;
    }
    OpGuard(const OpGuard&) = delete;
    OpGuard& operator=(const OpGuard&) = delete;

private:
    void* pawn_;
    bool outer_ = false, oldWarn_ = false;
    int blockedBefore_ = 0;
    ScopedNoScriptHooks noHooks_;
};

// ---- reading the inventory ---------------------------------------------------------------------------------
std::vector<void*> Holdables(void* pawn) {
    std::vector<void*> out;
    for (void* h : ReadPtrArray(pawn, "Holdables", 64))
        if (h && !Deleted(h)) out.push_back(h);
    return out;
}
void* HoldableOf(void* pawn, const std::string& cls) {
    for (void* h : Holdables(pawn))
        if (ClassName(h) == cls) return h;
    for (void* h : Holdables(pawn))
        if (IsA(h, cls.c_str())) return h;
    return nullptr;
}

struct StatVal {
    FNameValue name;
    int points = 0, maxPoints = 0;
    void* obj = nullptr;
};
std::vector<StatVal> Stats(void* weapon) {
    std::vector<StatVal> out;
    for (void* s : ReadPtrArray(weapon, "UpgradeStats", 16)) {
        if (!s) continue;
        StatVal v;
        v.obj = s;
        v.name = Prop<FNameValue>(s, "StatName", FNameValue{});
        v.points = Prop<int>(s, "PointsAllocated", 0);
        v.maxPoints = Prop<int>(s, "MaxUpgradePoints", 0);
        out.push_back(v);
    }
    return out;
}
const char* const kModProps[] = {"AltFireModAttachment", "StrictlySuperiorModAttachment",
                                 "StrictlySuperiorModAttachmentTwo"};

// Item class -> count, both inventories.
std::map<void*, int> ReadItems(void* pawn) {
    std::map<void*, int> out;
    void* im = PropPtr(pawn, "InventoryManager");
    for (const char* invName : {"ItemInventory", "ComponentInventory"}) {
        void* inv = PropPtr(im, invName);
        const int off = inv ? FindPropertyOffset(inv, "ItemSlots") : -1;
        if (off < 0) continue;
        uintptr_t slots[120] = {};
        if (!ReadBytes(U(inv) + off, slots, sizeof(slots))) continue;
        for (uintptr_t st : slots) {
            if (!st) continue;
            void* cls = PropPtr(P(st), "ItemClass");
            const int n = Prop<int>(P(st), "StackSize", 0);
            if (cls && n > 0) out[cls] += n;
        }
    }
    return out;
}

struct Tracks {
    bool ok = false;
    int unlocked[5] = {};
    FNameValue eq[5][6] = {};
};
Tracks ReadTracks(void* pawn) {
    Tracks t;
    void* pm = PropPtr(pawn, "PlasmidManager");
    const int off = pm ? FindPropertyOffset(pm, "Tracks") : -1;
    if (off < 0) return t;
    uintptr_t tr[5] = {};
    if (!ReadBytes(U(pm) + off, tr, sizeof(tr))) return t;
    t.ok = true;
    for (int i = 1; i < 5; ++i) {
        if (!tr[i]) continue;
        t.unlocked[i] = Prop<int>(P(tr[i]), "UnlockedSlots", 0);
        const int po = FindPropertyOffset(P(tr[i]), "Plasmids");
        if (po >= 0) ReadBytes(tr[i] + po, t.eq[i], sizeof(t.eq[i]));
    }
    return t;
}
std::vector<FNameValue> ReadAvailable(void* pawn) {
    std::vector<FNameValue> out;
    TArr a;
    void* pm = PropPtr(pawn, "PlasmidManager");
    if (!pm || !ReadArr(pm, "AvailablePlasmids", a) || a.num > 256) return out;
    out.resize(a.num);
    if (a.num && !ReadBytes(a.data, out.data(), a.num * sizeof(FNameValue))) out.clear();
    return out;
}
bool Contains(const std::vector<FNameValue>& v, const FNameValue& n) {
    for (auto& x : v)
        if (SameName(x, n)) return true;
    return false;
}

// ShockPawn.ModManager.Mods: TMap<FName, Mod*> pairs {int HashNext; FName Key; Mod* Value} (16 bytes).
bool ReadModKeys(void* pawn, std::vector<FNameValue>& out) {
    out.clear();
    void* mm = PropPtr(pawn, "ModManager");
    if (!mm) return false;
    int off = FindPropertyOffset(mm, "Mods");
    if (off < 0) off = 0x50;
    TArr a;
    if (!ReadBytes(U(mm) + off, &a, sizeof(a)) || a.num < 0 || a.num > 4096 || (a.num && a.data < 0x10000)) return false;
    struct Pair {
        int32_t hashNext;
        FNameValue key;
        uint32_t value;
    };
    std::vector<Pair> pairs(a.num);
    if (a.num && !ReadBytes(a.data, pairs.data(), a.num * sizeof(Pair))) return false;
    for (size_t i = 0; i < pairs.size(); ++i) {
        if (i < 4 && pairs[i].value && !IsA(P(pairs[i].value), "Mod")) {
            static bool told = false;
            if (!told) Log("loadout: ModManager.Mods layout unexpected (value %08x is %s); mods not tracked",
                           pairs[i].value, ClassName(P(pairs[i].value)).c_str());
            told = true;
            out.clear();
            return false;
        }
        out.push_back(pairs[i].key);
    }
    return true;
}

// ---- snapshot -----------------------------------------------------------------------------------------------------
struct WeaponSnap {
    std::string cls;
    int rounds = 0, statPoints = 0;
    void* ammoSel = nullptr;
    std::vector<std::pair<FNameValue, int>> stats;
    std::vector<std::pair<std::string, bool>> attach;  // attachment property -> bGiven
};
struct Snapshot {
    bool valid = false;
    DWORD tick = 0;
    std::string map;
    void* pawn = nullptr;
    std::vector<WeaponSnap> weapons;
    std::string active;  // class of the held weapon
    std::map<void*, int> items;
    std::vector<FNameValue> available;
    Tracks tracks;
    uint32_t trackFlags = 0;
    bool haveTrackFlags = false;
    float eve = 0.f;
    int credits = 0, adam = 0;
    bool modsOk = false;
    std::vector<FNameValue> mods;
};
Snapshot g_snap;
std::string g_curKey;   // map + level object of the current load (loadout Frame)
std::string g_snapKey;  // g_curKey when g_snap was taken

// Granted state (valid while g_snap.valid).
std::set<std::string> g_grantedWeapons;     // classes we added
std::vector<FNameValue> g_grantedMods;      // mods that appeared while we upgraded
std::vector<FNameValue> g_resolvedPlasmids; // plasmids we equip (track 1, slots 0..)
std::vector<std::vector<std::string>> g_matchPlasmids;  // Horde: this match's list (start list + ADAM shop buys)
int g_matchRound = -1;
int RoundMode();
const std::vector<std::vector<std::string>>& ActivePlasmids() {
    return RoundMode() == 3 && !g_set.hordePlasmids.empty() ? g_matchPlasmids : g_set.plasmids;
}
void* g_appliedPawn = nullptr;
bool g_manual = false;          // !loadout give: granted by hand, kept until !loadout restore
bool g_holdOff = false;         // !loadout restore during a round: no auto grant until the round changes
int g_holdRound = -1, g_holdState = -1;
bool g_wasDead = false;
DWORD g_lastCheck = 0;
bool g_saveSwapped = false;
std::string g_heldBeforeSave;

struct PendingDestroy {
    void* actor;
    DWORD since;
    uintptr_t level = 0;  // Actor.XLevel when dropped: a reload frees it
};
std::vector<PendingDestroy> g_pendingDestroy;

WeaponSnap SnapWeapon(void* w) {
    WeaponSnap s;
    s.cls = ClassName(w);
    s.rounds = Prop<int>(w, "RoundsRemaining", 0);
    s.statPoints = Prop<int>(w, "NumberOfStatPointsUpgraded", 0);
    s.ammoSel = PropPtr(w, "CurrentAmmoSelection");
    for (auto& st : Stats(w)) s.stats.push_back({st.name, st.points});
    for (const char* prop : kModProps) {
        void* att = PropPtr(w, prop);
        if (att) s.attach.push_back({prop, BoolBit0(att, "bGiven", false)});
    }
    return s;
}

void TakeSnapshot(void* pawn) {
    Snapshot s;
    s.valid = true;
    s.tick = GetTickCount();
    s.map = CurrentMapName();
    g_snapKey = g_curKey;
    s.pawn = pawn;
    for (void* h : Holdables(pawn))
        if (IsA(h, "Weapon")) s.weapons.push_back(SnapWeapon(h));
    void* act = PropPtr(pawn, "ActiveHoldable");
    s.active = act ? ClassName(act) : "";
    s.items = ReadItems(pawn);
    s.available = ReadAvailable(pawn);
    s.tracks = ReadTracks(pawn);
    const int fo = FindPropertyOffset(pawn, "HasReplacedActiveTrack");
    s.haveTrackFlags = fo >= 0 && Rd(U(pawn) + fo, s.trackFlags);
    s.eve = Prop<float>(pawn, "BioAmmo", 0.f);
    s.credits = Prop<int>(pawn, "Credits", 0);
    s.adam = Prop<int>(pawn, "ADAM", 0);
    s.modsOk = ReadModKeys(pawn, s.mods);
    g_snap = s;
    g_grantedWeapons.clear();
    g_grantedMods.clear();
    g_resolvedPlasmids.clear();
}

// ---- logging ------------------------------------------------------------------------------------------------------------
std::string AmmoName(void* cls) { return cls ? ObjectName(cls) : "None"; }
std::string WeaponLine(const WeaponSnap& w) {
    std::string st;
    for (auto& [n, p] : w.stats) st += (st.empty() ? "" : " ") + NameText(n) + "=" + std::to_string(p);
    std::string at;
    for (auto& [n, g] : w.attach) at += (at.empty() ? "" : " ") + n + "=" + (g ? "1" : "0");
    char b[512];
    snprintf(b, sizeof(b), "%s clip %d ammo %s upgrades[%s] points %d mods[%s]", w.cls.c_str(), w.rounds,
             AmmoName(w.ammoSel).c_str(), st.c_str(), w.statPoints, at.c_str());
    return b;
}
std::string TrackLine(const Tracks& t, int i) {
    std::string s = "track " + std::to_string(i) + ": " + std::to_string(t.unlocked[i]) + " slots [";
    for (int k = 0; k < 6; ++k) s += (k ? " " : "") + NameText(t.eq[i][k]);
    return s + "]";
}
void LogInventory(const char* title, void* pawn, const Snapshot* snap) {
    if (snap) {
        Log("loadout: %s (snapshot of %s, %.0f s ago, pawn %p):", title, snap->map.c_str(),
            (GetTickCount() - snap->tick) / 1000.f, snap->pawn);
        for (auto& w : snap->weapons) Log("loadout:   weapon %s", WeaponLine(w).c_str());
        Log("loadout:   held %s", snap->active.c_str());
        std::string it;
        for (auto& [c, n] : snap->items) it += (it.empty() ? "" : ", ") + ObjectName(c) + " " + std::to_string(n);
        Log("loadout:   items: %s", it.c_str());
        std::string av;
        for (auto& n : snap->available) av += (av.empty() ? "" : " ") + NameText(n);
        Log("loadout:   available plasmids/tonics: %s", av.c_str());
        for (int i = 1; i < 5; ++i) Log("loadout:   %s", TrackLine(snap->tracks, i).c_str());
        Log("loadout:   track flags %08x%s, EVE %.1f, money %d, ADAM %d, %u mods%s", snap->trackFlags,
            snap->haveTrackFlags ? "" : " (not found)", snap->eve, snap->credits, snap->adam,
            static_cast<unsigned>(snap->mods.size()), snap->modsOk ? "" : " (not readable)");
        return;
    }
    Log("loadout: %s (pawn %p, hp %.0f):", title, pawn, Health(pawn));
    for (void* h : Holdables(pawn))
        if (IsA(h, "Weapon")) Log("loadout:   weapon %s", WeaponLine(SnapWeapon(h)).c_str());
    void* act = PropPtr(pawn, "ActiveHoldable");
    Log("loadout:   held %s", act ? ClassName(act).c_str() : "None");
    {
        // 2026-12-24 duplicate check (BS2 gave every weapon twice after travel): holdables per class, and live Weapon
        // objects owned by this pawn that are not in its holdable list (left behind by a double give)
        std::map<std::string, int> per;
        std::set<void*> mine;
        for (void* h : Holdables(pawn)) ++per[ClassName(h)], mine.insert(h);
        std::string dup;
        for (auto& [c, n] : per)
            if (n > 1) dup += " " + c + " x" + std::to_string(n);
        int orphans = 0;
        std::string orph;
        for (void* w : FindObjectsOfClass("Weapon", "", 4096))
            if (w && !mine.count(w) && (PropPtr(w, "Owner") == pawn || PropPtr(w, "Instigator") == pawn)) {
                ++orphans;
                if (orph.size() < 200) orph += " " + ObjectName(w);
            }
        Log("loadout:   duplicates: %u holdable classes, %s; owned weapons outside the list: %d%s", static_cast<unsigned>(per.size()),
            dup.empty() ? "no class twice" : ("TWICE:" + dup).c_str(), orphans, orph.c_str());
    }
    std::string it;
    for (auto& [c, n] : ReadItems(pawn)) it += (it.empty() ? "" : ", ") + ObjectName(c) + " " + std::to_string(n);
    Log("loadout:   items: %s", it.c_str());
    std::string av;
    for (auto& n : ReadAvailable(pawn)) av += (av.empty() ? "" : " ") + NameText(n);
    Log("loadout:   available plasmids/tonics: %s", av.c_str());
    Tracks t = ReadTracks(pawn);
    for (int i = 1; i < 5; ++i) Log("loadout:   %s", TrackLine(t, i).c_str());
    std::vector<FNameValue> mods;
    const bool modsOk = ReadModKeys(pawn, mods);
    std::string extra;
    if (g_snap.valid && modsOk)
        for (auto& m : mods)
            if (!Contains(g_snap.mods, m)) extra += (extra.empty() ? "" : " ") + NameText(m);
    {
        void* pc = GetObjectProp(pawn, "Controller");
        Log("loadout:   health %.1f/%.1f, god mode %d", Health(pawn), Prop<float>(pawn, "MaxHealth", 0.f), pc ? GetBoolProp(pc, "bGodMode") : -1);
    }
    Log("loadout:   EVE %.1f/%.1f, money %d, ADAM %d, %u mods%s%s%s", Prop<float>(pawn, "BioAmmo", 0.f),
        Prop<float>(pawn, "MaxBioAmmo", 0.f), Prop<int>(pawn, "Credits", 0), Prop<int>(pawn, "ADAM", 0),
        static_cast<unsigned>(mods.size()), modsOk ? "" : " (not readable)",
        extra.empty() ? "" : "; not in snapshot: ", extra.c_str());
}

// ---- engine operations ---------------------------------------------------------------------------------------------------
int ItemCount(void* pawn, void* cls) {
    auto items = ReadItems(pawn);
    auto it = items.find(cls);
    return it == items.end() ? 0 : it->second;
}
bool GiveItems(void* pawn, void* cls, int n) {
    if (n <= 0 || !cls) return false;
    Inv c(pawn, L"GiveItemClass");
    c.Arg("Amount", n).Arg("ItemClass", cls);
    return c.Run();
}
bool TakeItems(void* pawn, void* cls, int n) {
    if (n <= 0 || !cls) return false;
    const bool ammo = ClassDerivesFrom(cls, "Ammunition");
    Inv c(pawn, ammo ? L"UseUpAmmo" : L"UseUpItem");
    c.Arg("ItemClass", cls).Arg("AmountUsed", n);
    return c.Run();
}
void SetActorHidden(void* a, bool hidden) {
    if (!a) return;
    Inv c(a, L"SetHidden");
    uint32_t v = hidden ? 1 : 0;
    c.Arg("NewHidden", v).Run();
}
void DestroyActor(void* a) {
    uint8_t parms[16] = {};
    if (a && !Deleted(a)) CallFunction(a, L"Destroy", parms, sizeof(parms));
}
int MagazineSize(void* w) {
    Inv c(w, L"GetMagazineSize");
    return c.Run() ? c.Ret<int>(0) : 0;
}
void FillClip(void* w) {
    if (!IsA(w, "Weapon") || !BoolBit0(w, "UsesAmmunition", true)) return;
    const int cur = Prop<int>(w, "RoundsRemaining", 0);
    const int mag = MagazineSize(w);
    if (cur >= 0 && mag > 0 && mag < 10000 && cur < mag) SetProp(w, "RoundsRemaining", mag);
}
bool EquipByClass(void* pawn, const std::string& cls) {
    if (cls.empty()) return false;
    void* h = HoldableOf(pawn, cls);
    uintptr_t clsObj = 0;
    if (!h || !Rd(U(h) + 0x30, clsObj) || !clsObj) return false;  // UObject.Class
    Inv c(pawn, L"EquipHoldableByClassName");  // compares Holdables[i].Class.Name
    c.Arg("HoldableClassName", ObjFName(P(clsObj)));
    return c.Run();
}
void RefreshUi(void* pawn) {
    for (const wchar_t* f : {L"UpdateUIAmmoTotals", L"UpdateUIBioAmmoBank", L"UpdateUIStats", L"ResetUIHyposAndAmmos"}) {
        uint8_t parms[16] = {};
        if (FindFunctionObject(pawn, f)) CallFunction(pawn, f, parms, sizeof(parms));
    }
}
bool GiveWeapon(void* pawn, const std::string& cls) {
    std::wstring path = L"ShockGame.";
    path += std::wstring(cls.begin(), cls.end());
    FStrRaw s{path.c_str(), static_cast<int32_t>(path.size() + 1), static_cast<int32_t>(path.size() + 1)};
    Inv c(pawn, L"GiveWeapon");
    c.Arg("WeaponName", s);
    return c.Run() && HoldableOf(pawn, cls);
}
// Takes a weapon actor out of the inventory; it (and its attachments) are destroyed once nothing holds it.
void DropWeapon(void* pawn, void* w) {
    Inv c(pawn, L"RemoveAvailableHoldable");
    c.Arg("inHoldable", w).Run();
    SetActorHidden(w, true);
    for (const char* prop : kModProps) SetActorHidden(PropPtr(w, prop), true);
    uintptr_t xl = 0;
    Rd(U(w) + 0xFC, xl);
    g_pendingDestroy.push_back({w, GetTickCount(), xl});
}
void PumpPendingDestroy(void* pawn) {
    for (size_t i = 0; i < g_pendingDestroy.size();) {
        PendingDestroy& d = g_pendingDestroy[i];
        const bool held = pawn && (PropPtr(pawn, "ActiveHoldable") == d.actor || PropPtr(pawn, "PendingHoldable") == d.actor);
        // 12:11:27: the pending list outlived a same-map reload ("destroying dropped weapon None"): an entry of an
        // older load is forgotten, never touched.
        if (d.level != LocalLevelObject()) {
            g_pendingDestroy.erase(g_pendingDestroy.begin() + i);
            continue;
        }
        const bool gone = Deleted(d.actor) || ClassName(d.actor).empty() || ClassName(d.actor) == "?" || ClassName(d.actor) == "None";
        if (gone || (!held && GetTickCount() - d.since > 1500) || GetTickCount() - d.since > 15000) {
            if (!gone && !held) {
                std::vector<void*> parts;
                for (const char* prop : kModProps) parts.push_back(PropPtr(d.actor, prop));
                parts.push_back(PropPtr(d.actor, "AmmoModel"));
                Log("loadout: destroying dropped weapon %s %p", ClassName(d.actor).c_str(), d.actor);
                for (void* a : parts)
                    if (a) DestroyActor(a);
                DestroyActor(d.actor);
            } else if (!gone) {
                Log("loadout: dropped weapon %s %p still held after 15 s; left hidden", ClassName(d.actor).c_str(), d.actor);
            }
            g_pendingDestroy.erase(g_pendingDestroy.begin() + i);
        } else {
            ++i;
        }
    }
}

// ---- grant -------------------------------------------------------------------------------------------------------------------
bool InSnapshot(const std::string& cls) {
    for (auto& w : g_snap.weapons)
        if (w.cls == cls) return true;
    return false;
}

// Weapon upgrades through the vanilla path (Weapon.AddStatUpgrade); falls back to writing PointsAllocated.
int UpgradeWeapons(void* pawn) {
    int done = 0;
    std::vector<FNameValue> before, after;
    const bool modsOk = ReadModKeys(pawn, before);
    for (void* w : Holdables(pawn)) {
        if (!IsA(w, "PlayerWeapon")) continue;
        const int doneBefore = done;
        for (auto& st : Stats(w)) {
            for (int k = st.points; k < st.maxPoints && k < 4; ++k) {
                Inv c(w, L"AddStatUpgrade");
                c.Arg("StatName", st.name).Run();
                const int now = Prop<int>(st.obj, "PointsAllocated", 0);
                if (now <= k) {
                    Log("loadout: AddStatUpgrade(%s) on %s did not count; writing PointsAllocated", NameText(st.name).c_str(),
                        ClassName(w).c_str());
                    SetProp(st.obj, "PointsAllocated", st.maxPoints);
                    break;
                }
            }
            if (st.points < st.maxPoints) {
                ++done;
                Log("loadout: upgraded %s %s %d -> %d/%d", ClassName(w).c_str(), NameText(st.name).c_str(), st.points,
                    Prop<int>(st.obj, "PointsAllocated", 0), st.maxPoints);
            }
        }
        // Mod attachments the upgrade should have shown (the vanilla path gives them itself).
        for (const char* prop : kModProps) {
            void* att = PropPtr(w, prop);
            if (att && !BoolBit0(att, "bGiven", false) && done > doneBefore) Log("loadout:   %s.%s not given after upgrade", ClassName(w).c_str(), prop);
        }
    }
    if (done && modsOk && ReadModKeys(pawn, after)) {
        std::string added;
        for (auto& m : after)
            if (!Contains(before, m)) {
                if (!Contains(g_grantedMods, m)) g_grantedMods.push_back(m);
                added += (added.empty() ? "" : " ") + NameText(m);
            }
        Log("loadout: %d upgrades applied; mods added: %s", done, added.empty() ? "(none yet)" : added.c_str());
    }
    return done;
}

std::vector<std::string> DesiredWeapons() {
    std::vector<std::string> out;
    for (auto& w : g_set.weapons) {
        const size_t dot = w.rfind('.');
        out.push_back(dot == std::string::npos ? w : w.substr(dot + 1));
    }
    return out;
}

// Track-1 layout: resolve each entry to the first alternative the player has or can get.
void ResolvePlasmids(void* pawn) {
    g_resolvedPlasmids.clear();
    for (auto& alts : ActivePlasmids()) {
        if (static_cast<int>(g_resolvedPlasmids.size()) >= g_set.plasmidSlots) break;
        bool got = false;
        for (auto& name : alts) {
            FNameValue n = NameOf(name.c_str());
            if (!n.index) continue;  // name unknown: class never loaded
            Inv has(pawn, L"IsPlasmidAvailable");
            has.Arg("PlasmidName", n).Run();
            bool avail = (has.Ret<uint32_t>(0) & 1) != 0;
            if (!avail) {
                Inv add(pawn, L"AddAvailablePlasmid");
                add.Arg("PlasmidName", n).Run();
                Inv has2(pawn, L"IsPlasmidAvailable");
                has2.Arg("PlasmidName", n).Run();
                avail = (has2.Ret<uint32_t>(0) & 1) != 0;
                Log("loadout: plasmid %s %s", name.c_str(), avail ? "added" : "could not be added");
            }
            if (avail && !Contains(g_resolvedPlasmids, n)) {
                g_resolvedPlasmids.push_back(n);
                got = true;
                break;
            }
        }
        if (!got) Log("loadout: none of the plasmids for one entry (%s...) is available", alts.empty() ? "?" : alts[0].c_str());
    }
}

int TrackSlots(void* pawn, uint8_t track) {
    Inv c(pawn, L"GetNumTrackSlots");
    c.Arg<uint8_t>("Track", track);
    return c.Run() ? c.Ret<int>(-1) : -1;
}
void SetTrackSlots(void* pawn, uint8_t track, int want) {
    for (int guard = 0; guard < 8; ++guard) {
        const int cur = TrackSlots(pawn, track);
        if (cur < 0 || cur == want) return;
        Inv c(pawn, cur < want ? L"UnlockTrackSlot" : L"LockTrackSlot");
        c.Arg<uint8_t>("Track", track);
        if (!c.Run() || TrackSlots(pawn, track) == cur) {
            Log("loadout: track %u slots stay at %d (wanted %d)", track, cur, want);
            return;
        }
    }
}
void UnequipTrack(void* pawn, int track) {
    Tracks t = ReadTracks(pawn);
    for (int k = 0; k < 6; ++k) {
        if (!t.eq[track][k].index) continue;
        Inv c(pawn, L"UnEquipPlasmid");
        c.Arg("PlasmidName", t.eq[track][k]).Run();
    }
}
void EquipLayout(void* pawn, int track, const FNameValue* names, int n) {
    for (int k = 0; k < n && k < 6; ++k) {
        if (!names[k].index) continue;
        Inv c(pawn, L"EquipPlasmid");
        c.Arg("PlasmidName", names[k]).Arg("slotNumber", k).Run();
    }
    (void)track;
}
bool TrackMatches(void* pawn, int track, const FNameValue* names, int n) {
    Tracks t = ReadTracks(pawn);
    if (!t.ok) return true;
    for (int k = 0; k < 6; ++k) {
        const FNameValue want = k < n ? names[k] : FNameValue{};
        if (!SameName(t.eq[track][k], want)) return false;
    }
    return true;
}
void GrantPlasmids(void* pawn, bool force) {
    if (g_set.plasmidSlots <= 0 || ActivePlasmids().empty()) return;
    if (g_resolvedPlasmids.empty() || force) ResolvePlasmids(pawn);
    const int n = static_cast<int>(g_resolvedPlasmids.size());
    if (!n) return;
    if (TrackSlots(pawn, 1) < std::max(n, g_set.plasmidSlots)) SetTrackSlots(pawn, 1, std::max(n, g_set.plasmidSlots));
    for (auto& p : g_resolvedPlasmids) {  // replaced by a tier change, or a sync load: add again
        Inv has(pawn, L"IsPlasmidAvailable");
        has.Arg("PlasmidName", p).Run();
        if (!(has.Ret<uint32_t>(0) & 1)) {
            Inv add(pawn, L"AddAvailablePlasmid");
            add.Arg("PlasmidName", p).Run();
        }
    }
    if (TrackMatches(pawn, 1, g_resolvedPlasmids.data(), n)) return;
    UnequipTrack(pawn, 1);
    EquipLayout(pawn, 1, g_resolvedPlasmids.data(), n);
    std::string s;
    for (auto& p : g_resolvedPlasmids) s += (s.empty() ? "" : " ") + NameText(p);
    Log("loadout: plasmids equipped: %s (%s)", s.c_str(),
        TrackMatches(pawn, 1, g_resolvedPlasmids.data(), n) ? "ok" : "MISMATCH, see status");
}

int FillAmmo(void* pawn) {
    float mod = 1.f;
    {
        Inv c(pawn, L"GetStackSizeModifier");
        if (c.Run()) mod = c.Ret<float>(1.f);
        if (!(mod > 0.f && mod < 20.f)) mod = 1.f;
    }
    int filled = 0;
    std::string shortList;
    for (const AmmoCap& a : kAmmo) {
        void* cls = ClassByName(a.cls, pawn);
        if (!cls) continue;
        const int cap = std::max(1, static_cast<int>(std::lround(a.cap * mod * g_set.ammoScale)));
        const int cur = ItemCount(pawn, cls);
        if (cur >= cap) continue;
        GiveItems(pawn, cls, cap - cur);
        const int now = ItemCount(pawn, cls);
        ++filled;
        if (now < cap) shortList += std::string(shortList.empty() ? "" : ", ") + a.cls + " " + std::to_string(now) + "/" + std::to_string(cap);
    }
    if (!shortList.empty()) Log("loadout: ammo not accepted in full: %s", shortList.c_str());
    for (auto& [name, want] : {std::make_pair("BioAmmoHypo", g_set.eveHypos), std::make_pair("MedHypo", g_set.medHypos)}) {
        if (want <= 0) continue;
        void* cls = ClassByName(name, pawn);
        const int cur = cls ? ItemCount(pawn, cls) : 0;
        if (cls && cur < want) GiveItems(pawn, cls, want - cur);
    }
    return filled;
}
void FillEve(void* pawn) {
    const float cur = Prop<float>(pawn, "BioAmmo", 0.f), mx = Prop<float>(pawn, "MaxBioAmmo", 0.f);
    if (mx > 0.f && cur < mx) {
        Inv c(pawn, L"AddBioAmmo");
        c.Arg("numBioAmmo", mx - cur).Run();
    }
}

// full: first grant on this pawn. refill: ammo, clips, EVE to full.
void Apply(const LocalPlayer& lp, bool full, bool refill, const char* why) {
    void* pawn = lp.pawn;
    const DWORD t0 = GetTickCount();
    OpGuard guard(pawn, lp.controller);
    int gave = 0;
    for (auto& cls : DesiredWeapons()) {
        if (HoldableOf(pawn, cls)) continue;
        const bool ok = GiveWeapon(pawn, cls);
        ++gave;
        if (ok && !InSnapshot(cls)) g_grantedWeapons.insert(cls);
        Log("loadout: gave %s%s", cls.c_str(), ok ? "" : " - FAILED (class not loadable?)");
        if (ok) FillClip(HoldableOf(pawn, cls));
    }
    const int upgraded = g_set.upgrades ? UpgradeWeapons(pawn) : 0;
    if (refill || gave || upgraded)
        for (void* w : Holdables(pawn)) FillClip(w);
    const int ammo = refill ? FillAmmo(pawn) : 0;
    if (refill) FillEve(pawn);
    GrantPlasmids(pawn, full && g_resolvedPlasmids.empty());
    if (full) {
        std::string held = g_snap.active;
        if (held.empty() || !HoldableOf(pawn, held) || held == "ResearchCamera") held = "Pistol";
        void* act = PropPtr(pawn, "ActiveHoldable");
        if (!act || ClassName(act) != held) EquipByClass(pawn, held);
    }
    if (full || gave || upgraded || ammo || refill) RefreshUi(pawn);
    g_appliedPawn = pawn;
    if (full || gave || upgraded)
        Log("loadout: granted (%s): %d weapons given, %d upgrades, %d ammo types filled, refill %d, %lu ms", why, gave,
            upgraded, ammo, refill, GetTickCount() - t0);
}

// ---- restore -----------------------------------------------------------------------------------------------------------------
// Puts the snapshot back on `pawn`. keep = snapshot stays (save swap); otherwise it is forgotten.
void Restore(const LocalPlayer& lp, bool keep, const char* why) {
    void* pawn = lp.pawn;
    const DWORD t0 = GetTickCount();
    std::vector<std::string> problems;
    {
        OpGuard guard(pawn, lp.controller);
        // 1. Plasmids and tonics: only tracks that differ from the snapshot are touched.
        Tracks now = ReadTracks(pawn);
        std::vector<FNameValue> avail = ReadAvailable(pawn);
        for (int i = 1; i < 5; ++i) {
            bool differs = now.unlocked[i] != g_snap.tracks.unlocked[i];
            for (int k = 0; k < 6; ++k) differs |= !SameName(now.eq[i][k], g_snap.tracks.eq[i][k]);
            if (differs && now.ok && g_snap.tracks.ok) UnequipTrack(pawn, i);
        }
        for (auto& n : avail)
            if (!Contains(g_snap.available, n)) {
                Inv c(pawn, L"RemoveAvailablePlasmid");
                c.Arg("PlasmidName", n).Run();
            }
        for (auto& n : g_snap.available) {
            Inv has(pawn, L"IsPlasmidAvailable");
            has.Arg("PlasmidName", n).Run();
            if (!(has.Ret<uint32_t>(0) & 1)) {
                Inv add(pawn, L"AddAvailablePlasmid");
                add.Arg("PlasmidName", n).Run();
            }
        }
        for (int i = 1; i < 5; ++i) {
            if (!g_snap.tracks.ok) break;
            if (TrackSlots(pawn, static_cast<uint8_t>(i)) != g_snap.tracks.unlocked[i])
                SetTrackSlots(pawn, static_cast<uint8_t>(i), g_snap.tracks.unlocked[i]);
            if (!TrackMatches(pawn, i, g_snap.tracks.eq[i], 6)) {
                UnequipTrack(pawn, i);
                EquipLayout(pawn, i, g_snap.tracks.eq[i], 6);
            }
        }
        if (g_snap.haveTrackFlags) {
            const int fo = FindPropertyOffset(pawn, "HasReplacedActiveTrack");
            if (fo >= 0) Wr(U(pawn) + fo, g_snap.trackFlags);
        }

        // 2. Weapons: drop what was granted, give back what is missing, then per-weapon state.
        for (void* w : Holdables(pawn))
            if (IsA(w, "Weapon") && !InSnapshot(ClassName(w))) {
                Log("loadout: taking back %s", ClassName(w).c_str());
                DropWeapon(pawn, w);
            }
        for (auto& ws : g_snap.weapons)
            if (!HoldableOf(pawn, ws.cls)) {
                const bool ok = GiveWeapon(pawn, ws.cls);
                Log("loadout: %s was missing; given back%s", ws.cls.c_str(), ok ? "" : " - FAILED");
                if (!ok) problems.push_back("weapon " + ws.cls + " missing");
            }
        for (auto& ws : g_snap.weapons) {
            void* w = HoldableOf(pawn, ws.cls);
            if (!w) continue;
            for (auto& st : Stats(w))
                for (auto& [n, p] : ws.stats)
                    if (SameName(n, st.name) && st.points != p) SetProp(st.obj, "PointsAllocated", p);
            SetProp(w, "NumberOfStatPointsUpgraded", ws.statPoints);
            for (auto& [prop, given] : ws.attach) {
                void* att = PropPtr(w, prop.c_str());
                if (att && !given && BoolBit0(att, "bGiven", false)) {
                    SetBoolBit0(att, "bGiven", false);
                    SetActorHidden(att, true);
                }
            }
            if (ws.ammoSel && PropPtr(w, "CurrentAmmoSelection") != ws.ammoSel) {
                Inv c(w, L"SetCurrentAmmoSelection");
                c.Arg("AmmoClass", ws.ammoSel).Run();
            }
        }

        // 3. Mods the upgrades added (the gameplay side of the upgrades).
        std::vector<FNameValue> mods;
        if (g_snap.modsOk && ReadModKeys(pawn, mods)) {
            std::string removed, left;
            for (auto& m : mods) {
                if (Contains(g_snap.mods, m)) continue;
                const std::string txt = NameText(m);
                bool ours = Contains(g_grantedMods, m);
                for (const char* wn : kWeaponNames) ours |= HasI(txt, wn);
                if (ours) {
                    Inv c(pawn, L"RemoveMod");
                    c.Arg("modName", m).Run();
                    removed += (removed.empty() ? "" : " ") + txt;
                } else {
                    left += (left.empty() ? "" : " ") + txt;
                }
            }
            if (!removed.empty() || !left.empty())
                Log("loadout: mods removed: %s; new mods left alone: %s", removed.empty() ? "-" : removed.c_str(),
                    left.empty() ? "-" : left.c_str());
        } else if (!g_grantedMods.empty()) {
            problems.push_back("weapon upgrade mods could not be checked");
        }

        // 4. Items (ammo, hypos, film, components) to the exact snapshot counts.
        auto cur = ReadItems(pawn);
        std::set<void*> classes;
        for (auto& [c, n] : cur) classes.insert(c);
        for (auto& [c, n] : g_snap.items) classes.insert(c);
        for (void* c : classes) {
            const int want = g_snap.items.count(c) ? g_snap.items.at(c) : 0;
            const int have = cur.count(c) ? cur.at(c) : 0;
            if (have > want) TakeItems(pawn, c, have - want);
            else if (have < want) GiveItems(pawn, c, want - have);
        }

        // 5. Clips (after the ammo selection, which reloads), EVE, money, ADAM.
        for (auto& ws : g_snap.weapons) {
            void* w = HoldableOf(pawn, ws.cls);
            if (w) SetProp(w, "RoundsRemaining", ws.rounds);
        }
        const float eve = Prop<float>(pawn, "BioAmmo", 0.f);
        if (fabsf(eve - g_snap.eve) > 0.01f) {
            Inv c(pawn, eve > g_snap.eve ? L"RemoveBioAmmo" : L"AddBioAmmo");
            c.Arg("numBioAmmo", fabsf(eve - g_snap.eve)).Run();
        }
        const int money = Prop<int>(pawn, "Credits", 0);
        if (money != g_snap.credits) {
            Inv c(pawn, money > g_snap.credits ? L"RemoveCredits" : L"AddCredits");
            c.Arg("numCredits", abs(money - g_snap.credits)).Run();
        }
        const int adam = Prop<int>(pawn, "ADAM", 0);
        if (adam != g_snap.adam) {
            Inv c(pawn, adam > g_snap.adam ? L"RemoveADAM" : L"AddADAM");
            c.Arg("numADAM", abs(adam - g_snap.adam)).Run();
        }
        if (!g_snap.active.empty()) EquipByClass(pawn, g_snap.active);
        RefreshUi(pawn);
    }

    // 6. Check.
    for (auto& ws : g_snap.weapons) {
        void* w = HoldableOf(pawn, ws.cls);
        if (!w) continue;
        WeaponSnap now = SnapWeapon(w);
        if (now.rounds != ws.rounds) problems.push_back(ws.cls + " clip " + std::to_string(now.rounds) + "/" + std::to_string(ws.rounds));
        for (size_t i = 0; i < now.stats.size() && i < ws.stats.size(); ++i)
            if (now.stats[i].second != ws.stats[i].second) problems.push_back(ws.cls + " upgrade " + NameText(ws.stats[i].first));
    }
    for (void* w : Holdables(pawn))
        if (IsA(w, "Weapon") && !InSnapshot(ClassName(w))) problems.push_back("still has " + ClassName(w));
    auto items = ReadItems(pawn);
    for (auto& [c, n] : g_snap.items) {
        const int have = items.count(c) ? items.at(c) : 0;
        if (have != n) problems.push_back(ObjectName(c) + " " + std::to_string(have) + "/" + std::to_string(n));
    }
    for (auto& [c, n] : items)
        if (!g_snap.items.count(c)) problems.push_back("extra " + ObjectName(c) + " " + std::to_string(n));
    Tracks t = ReadTracks(pawn);
    for (int i = 1; i < 5 && g_snap.tracks.ok; ++i) {
        if (t.unlocked[i] != g_snap.tracks.unlocked[i])
            problems.push_back("track " + std::to_string(i) + " slots " + std::to_string(t.unlocked[i]) + "/" +
                               std::to_string(g_snap.tracks.unlocked[i]));
        for (int k = 0; k < 6; ++k)
            if (!SameName(t.eq[i][k], g_snap.tracks.eq[i][k]))
                problems.push_back("track " + std::to_string(i) + " slot " + std::to_string(k) + " " + NameText(t.eq[i][k]) +
                                   " (was " + NameText(g_snap.tracks.eq[i][k]) + ")");
    }
    auto avail = ReadAvailable(pawn);
    for (auto& n : g_snap.available)
        if (!Contains(avail, n)) problems.push_back("plasmid/tonic " + NameText(n) + " not available");
    for (auto& n : avail)
        if (!Contains(g_snap.available, n)) problems.push_back("extra plasmid/tonic " + NameText(n));
    if (fabsf(Prop<float>(pawn, "BioAmmo", 0.f) - g_snap.eve) > 0.5f)
        problems.push_back("EVE " + std::to_string(Prop<float>(pawn, "BioAmmo", 0.f)) + "/" + std::to_string(g_snap.eve));
    if (Prop<int>(pawn, "Credits", 0) != g_snap.credits) problems.push_back("money");
    if (Prop<int>(pawn, "ADAM", 0) != g_snap.adam) problems.push_back("ADAM");

    std::string pr;
    for (auto& p : problems) pr += (pr.empty() ? "" : "; ") + p;
    Log("loadout: real inventory restored (%s) in %lu ms: %s", why, GetTickCount() - t0,
        problems.empty() ? "everything matches the snapshot" : ("DIFFERENCES: " + pr).c_str());
    if (!keep) {
        g_snap = Snapshot{};
        g_grantedWeapons.clear();
        g_grantedMods.clear();
        g_resolvedPlasmids.clear();
        g_appliedPawn = nullptr;
    }
}

// ---- travel snapshot (2026-12-23, user-approved save-free level transitions; gamesync.cpp TravelSync=snapshot) -------
// Text, one record per line: W weapon, H held, I item, A available plasmid/tonic, T track, F track flags, E EVE,
// C money, D ADAM, P health/max health/max EVE. Names travel as text (FName indices differ between copies).
std::string NameOut(const FNameValue& n) { return NameText(n) + "#" + std::to_string(n.number); }
bool NameIn(const std::string& t, FNameValue& out) {
    const size_t h = t.rfind('#');
    const std::string base = h == std::string::npos ? t : t.substr(0, h);
    if (base == "None") {
        out = FNameValue{};
        return true;
    }
    if (!LookupName(std::wstring(base.begin(), base.end()).c_str(), out)) return false;
    if (h != std::string::npos) out.number = atoi(t.c_str() + h + 1);
    return true;
}
std::vector<std::string> SplitOn(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    for (char ch : s) {
        if (ch == sep) {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur += ch;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}
}  // namespace

std::string LoadoutSerialize(void* pawn) {
    if (!pawn) return "";
    std::string o;
    char b[256];
    for (void* h : Holdables(pawn)) {
        if (!IsA(h, "Weapon")) continue;
        WeaponSnap w = SnapWeapon(h);
        std::string st, at;
        for (auto& [n, pt] : w.stats) st += (st.empty() ? "" : ",") + NameOut(n) + ":" + std::to_string(pt);
        for (auto& [n, g] : w.attach) at += (at.empty() ? "" : ",") + n + ":" + (g ? "1" : "0");
        o += "W " + w.cls + " " + std::to_string(w.rounds) + " " + std::to_string(w.statPoints) + " " + AmmoName(w.ammoSel) + " " +
             (st.empty() ? "-" : st) + " " + (at.empty() ? "-" : at) + "\n";
    }
    void* act = PropPtr(pawn, "ActiveHoldable");
    if (act) o += "H " + ClassName(act) + "\n";
    for (auto& [c, n] : ReadItems(pawn)) o += "I " + ObjectName(c) + " " + std::to_string(n) + "\n";
    for (auto& n : ReadAvailable(pawn)) o += "A " + NameOut(n) + "\n";
    Tracks t = ReadTracks(pawn);
    for (int i = 1; i < 5 && t.ok; ++i) {
        o += "T " + std::to_string(i) + " " + std::to_string(t.unlocked[i]);
        for (int k = 0; k < 6; ++k) o += " " + NameOut(t.eq[i][k]);
        o += "\n";
    }
    const int fo = FindPropertyOffset(pawn, "HasReplacedActiveTrack");
    uint32_t fl = 0;
    if (fo >= 0 && Rd(U(pawn) + fo, fl)) o += "F " + std::to_string(fl) + "\n";
    snprintf(b, sizeof(b), "E %.3f\nC %d\nD %d\nP %.3f %.3f %.3f\n", Prop<float>(pawn, "BioAmmo", 0.f), Prop<int>(pawn, "Credits", 0),
             Prop<int>(pawn, "ADAM", 0), Prop<float>(pawn, "Health", 0.f), Prop<float>(pawn, "MaxHealth", 0.f),
             Prop<float>(pawn, "MaxBioAmmo", 0.f));
    o += b;
    return o;
}

namespace {
int ClampCount(int v, int hi) { return v < 0 ? 0 : v > hi ? hi : v; }
float ClampStat(float v, float lo, float hi) { return !(v == v) ? lo : v < lo ? lo : v > hi ? hi : v; }
}  // namespace

bool LoadoutApplySerialized(const std::string& text, std::string& report) {
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn) {
        report = "no pawn";
        return false;
    }
    if (g_snap.valid) {
        report = "the PvP loadout is granted: not applied";
        return false;
    }
    Snapshot s;
    s.valid = true;
    s.tick = GetTickCount();
    s.map = CurrentMapName();
    s.pawn = lp.pawn;
    float hp = -1.f, maxHp = -1.f, maxEve = -1.f;
    std::vector<std::string> bad;
    for (const std::string& line : SplitOn(text, '\n')) {
        if (line.size() < 3 || line[1] != ' ') continue;
        const char kind = line[0];
        const std::string rest = line.substr(2);
        const std::vector<std::string> tok = SplitOn(rest, ' ');
        if (kind == 'W' && tok.size() == 6) {
            WeaponSnap w;
            w.cls = tok[0];
            void* wc = ClassByName(w.cls, lp.pawn);
            if (!wc || !ClassIsChildOf(wc, "Weapon")) {
                bad.push_back("weapon class " + w.cls);
                continue;
            }
            w.rounds = ClampCount(atoi(tok[1].c_str()), 1000);
            w.statPoints = ClampCount(atoi(tok[2].c_str()), 64);
            w.ammoSel = tok[3] != "None" ? ClassByName(tok[3], lp.pawn) : nullptr;
            if (w.ammoSel && !ClassIsChildOf(w.ammoSel, "Ammunition")) w.ammoSel = nullptr;
            if (tok[4] != "-")
                for (auto& kv : SplitOn(tok[4], ',')) {
                    const size_t col = kv.rfind(':');
                    FNameValue n;
                    if (col != std::string::npos && NameIn(kv.substr(0, col), n) && w.stats.size() < 16)
                        w.stats.push_back({n, ClampCount(atoi(kv.c_str() + col + 1), 16)});
                }
            if (tok[5] != "-")
                for (auto& kv : SplitOn(tok[5], ',')) {
                    const size_t col = kv.rfind(':');
                    if (col != std::string::npos && col + 1 < kv.size() && w.attach.size() < 16)
                        w.attach.push_back({kv.substr(0, col), kv[col + 1] == '1'});
                }
            if (s.weapons.size() < 32) s.weapons.push_back(w);
        } else if (kind == 'H') {
            s.active = rest;
        } else if (kind == 'I' && tok.size() == 2) {
            // Inventory stacks hold Item classes only (ItemStack.ItemClass is class<Item>).
            void* cls = ClassByName(tok[0], lp.pawn);
            if (cls && ClassIsChildOf(cls, "Item") && s.items.size() < 128) s.items[cls] = ClampCount(s.items[cls] + ClampCount(atoi(tok[1].c_str()), 9999), 9999);
            else bad.push_back("item class " + tok[0]);
        } else if (kind == 'A') {
            FNameValue n;
            if (NameIn(rest, n) && s.available.size() < 64) s.available.push_back(n);
            else bad.push_back("plasmid name " + rest);
        } else if (kind == 'T' && tok.size() == 8) {
            const int ti = atoi(tok[0].c_str());
            if (ti >= 1 && ti < 5) {
                s.tracks.ok = true;
                s.tracks.unlocked[ti] = ClampCount(atoi(tok[1].c_str()), 6);
                for (int k = 0; k < 6; ++k)
                    if (!NameIn(tok[2 + k], s.tracks.eq[ti][k])) bad.push_back("track name " + tok[2 + k]);
            }
        } else if (kind == 'F') {
            s.trackFlags = static_cast<uint32_t>(strtoul(rest.c_str(), nullptr, 10));
            s.haveTrackFlags = true;
        } else if (kind == 'E') {
            s.eve = ClampStat(static_cast<float>(atof(rest.c_str())), 0.f, 10000.f);
        } else if (kind == 'C') {
            s.credits = ClampCount(atoi(rest.c_str()), 100000);
        } else if (kind == 'D') {
            s.adam = ClampCount(atoi(rest.c_str()), 1000000);
        } else if (kind == 'P' && tok.size() == 3) {
            hp = ClampStat(static_cast<float>(atof(tok[0].c_str())), -1.f, 10000.f);
            maxHp = ClampStat(static_cast<float>(atof(tok[1].c_str())), -1.f, 10000.f);
            maxEve = ClampStat(static_cast<float>(atof(tok[2].c_str())), -1.f, 10000.f);
        }
    }
    s.modsOk = false;  // upgrade mods: the travelled pawn keeps its own
    // Maxima first (health and EVE are clamped to them).
    if (maxEve > 0.f) SetProp(lp.pawn, "MaxBioAmmo", maxEve);
    if (maxHp > 0.f) SetProp(lp.pawn, "MaxHealth", maxHp);
    Snapshot saved = g_snap;
    auto gw = g_grantedWeapons;
    auto gm = g_grantedMods;
    auto gp = g_resolvedPlasmids;
    g_snap = s;
    g_grantedWeapons.clear();
    g_grantedMods.clear();
    Restore(lp, true, "host travel snapshot");
    g_snap = saved;
    g_grantedWeapons = gw;
    g_grantedMods = gm;
    g_resolvedPlasmids = gp;
    if (hp > 0.f) SetProp(lp.pawn, "Health", maxHp > 0.f && hp > maxHp ? maxHp : hp);
    report = bad.empty() ? "applied" : "applied; unresolved: ";
    for (size_t i = 0; i < bad.size(); ++i) report += (i ? ", " : "") + bad[i];
    return true;
}

namespace {
// A pawn that is not the one we granted to (level change, load) while the mode is off: only restore if
// it still carries the loadout; if another save was loaded, the snapshot does not belong to it.
bool LooksGranted(void* pawn) {
    int markers = 0, hits = 0;
    for (auto& cls : g_grantedWeapons) {
        ++markers;
        if (HoldableOf(pawn, cls)) ++hits;
    }
    if (!g_resolvedPlasmids.empty()) {
        ++markers;
        if (TrackMatches(pawn, 1, g_resolvedPlasmids.data(), static_cast<int>(g_resolvedPlasmids.size()))) ++hits;
    }
    return markers > 0 && hits == markers;
}

// ---- decisions ------------------------------------------------------------------------------------------------------------------
bool PawnUsable(const LocalPlayer& lp) {
    if (!lp.pawn || !lp.controller || Deleted(lp.pawn) || !IsA(lp.pawn, "ShockPlayer")) return false;
    const std::string map = CurrentMapName();
    return !map.empty() && _strnicmp(map.c_str(), "Entry", 5) != 0;
}
int RoundMode() { return PvpModesLoadoutMode(); }
bool WantedByMode() {
    if (!g_set.enabled || ServerModeActive()) return false;
    const int m = RoundMode();
    if (m <= 0 || m > 3 || !g_set.modes[m]) return false;
    if (g_holdOff) {
        if (static_cast<int>(PvpModesRoundId()) == g_holdRound && PvpModesStateCode() == g_holdState) return false;
        g_holdOff = false;
        Log("loadout: round changed; automatic loadout on again");
    }
    return true;
}
bool TopUpNow() {
    const int m = g_manual ? 0 : RoundMode();
    return m > 0 && m < 4 && g_set.topUp[m];
}

void Frame(float /*dt*/) {
    PERF_SCOPE("loadout");
    const DWORD now = GetTickCount();
    static DWORD last = 0;
    if (now - last < 250) return;
    last = now;
    if (g_opDepth) return;
    LocalPlayer lp = ReadLocalPlayer();
    const bool usable = PawnUsable(lp);
    if (usable) PumpPendingDestroy(lp.pawn);
    // PvP test 2026-12-22 (TDM started from 7-BossFight): the mode reached the guests while they were still on the
    // story map; they took the snapshot and resolved the plasmid FNames there. After the sync load into 3-Arcadia the
    // same name indices meant sound cues and scripts: AddAvailablePlasmid/EquipPlasmid faulted every 2 s
    // (exe+0x2a8f3c). Names of an unloaded level are not kept: on a map change, resolve again, and a snapshot of
    // another map is dropped (its weapons/plasmids/mods are that map's objects and names).
    {
        // Same-map restart (PvP matrix, 1-Medical): a sync load of the same map also purges the names, so the key is
        // the map name plus the pawn's level object (Actor.XLevel, +0xFC; a new object on every load).
        static std::string s_map;
        std::string map = usable ? CurrentMapName() : std::string();
        if (!map.empty()) {
            uintptr_t xl = 0;
            Rd(U(lp.pawn) + 0xFC, xl);
            char b[24];
            snprintf(b, sizeof(b), "@%08X", static_cast<unsigned>(xl));
            map += b;
        }
        if (!map.empty() && map != s_map) {
            if (!s_map.empty() && (!g_resolvedPlasmids.empty() || !g_grantedMods.empty() || g_snap.valid))
                Log("loadout: map %s -> %s: plasmid/mod names resolved again%s", s_map.c_str(), map.c_str(),
                    g_snap.valid && g_snapKey != map ? "; snapshot of the other map/load dropped" : "");
            s_map = map;
            g_curKey = map;
            // PvP matrix 2026-12-22 (same-map restart): 6 dropped weapons of the old load were "destroyed" after the
            // reload (Destroy on freed objects, exe+0x6e5787). The old load's pending list goes with it.
            if (!g_pendingDestroy.empty()) Log("loadout: %u dropped weapon(s) of the old load forgotten", static_cast<unsigned>(g_pendingDestroy.size()));
            g_pendingDestroy.clear();
            g_resolvedPlasmids.clear();
            g_grantedMods.clear();
            if (g_snap.valid && g_snapKey != map) {
                g_snap = Snapshot{};
                g_grantedWeapons.clear();
                g_appliedPawn = nullptr;
            }
        }
    }
    // Horde: each round (match) starts again from LoadoutHordePlasmids; the shop adds to it.
    if (RoundMode() == 3 && !g_set.hordePlasmids.empty() && static_cast<int>(PvpModesRoundId()) != g_matchRound) {
        g_matchRound = static_cast<int>(PvpModesRoundId());
        g_matchPlasmids = g_set.hordePlasmids;
        g_resolvedPlasmids.clear();  // the next grant/check equips the start list
        Log("loadout: Horde round %d: plasmids back to the start list (%u entries)", g_matchRound,
            static_cast<unsigned>(g_matchPlasmids.size()));
    }
    const bool want = g_manual || WantedByMode();
    if (!want) {
        if (!g_snap.valid || !usable || Health(lp.pawn) <= 0.f) return;
        if (lp.pawn != g_appliedPawn && !LooksGranted(lp.pawn)) {
            Log("loadout: mode over, but this pawn (%p, map %s) does not carry the loadout (another save loaded?); "
                "dropping the snapshot instead of restoring it", lp.pawn, CurrentMapName().c_str());
            LogInventory("dropped snapshot", nullptr, &g_snap);
            g_snap = Snapshot{};
            g_appliedPawn = nullptr;
            return;
        }
        Restore(lp, false, "round over / mode off");
        g_matchRound = -1;  // the next Horde match starts from the start list again (round ids restart at 1)
        return;
    }
    if (!usable) return;
    if (Health(lp.pawn) <= 0.f) {
        if (!g_wasDead) Log("loadout: player died; refill after the respawn");
        g_wasDead = true;
        return;
    }
    if (!g_snap.valid) {
        TakeSnapshot(lp.pawn);
        LogInventory("real inventory saved", nullptr, &g_snap);
        Apply(lp, true, true, g_manual ? "!loadout give" : "round started");
        g_wasDead = false;
        g_lastCheck = now;
        LogInventory("loadout", lp.pawn, nullptr);
        return;
    }
    if (lp.pawn != g_appliedPawn) {
        Log("loadout: new pawn %p (was %p, map %s): granting again", lp.pawn, g_appliedPawn, CurrentMapName().c_str());
        Apply(lp, true, true, "new pawn");
        g_wasDead = false;
        g_lastCheck = now;
        return;
    }
    if (g_wasDead) {
        g_wasDead = false;
        Log("loadout: respawned");
        Apply(lp, false, g_set.refillOnRespawn || TopUpNow(), "respawn");
        g_lastCheck = now;
        return;
    }
    if (now - g_lastCheck >= static_cast<DWORD>(g_set.checkSec) * 1000u) {
        g_lastCheck = now;
        Apply(lp, false, TopUpNow(), "check");
    }
}

void PrintStatus() {
    LogSettings();
    const int m = RoundMode();
    Log("loadout: round mode %s (round %u, state %d), wanted %d, manual %d, hold-off %d, granted %d, applied pawn %p, "
        "%u granted weapons, %u granted mods, %u plasmids, %u weapons waiting to be destroyed, %d achievement events "
        "dropped so far",
        m >= 0 && m < 4 ? kModeNames[m] : "?", PvpModesRoundId(), PvpModesStateCode(), WantedByMode(), g_manual, g_holdOff,
        g_snap.valid, g_appliedPawn, static_cast<unsigned>(g_grantedWeapons.size()),
        static_cast<unsigned>(g_grantedMods.size()), static_cast<unsigned>(g_resolvedPlasmids.size()),
        static_cast<unsigned>(g_pendingDestroy.size()), g_blockedEvents);
    if (g_snap.valid) LogInventory("snapshot (real inventory)", nullptr, &g_snap);
    LocalPlayer lp = ReadLocalPlayer();
    if (PawnUsable(lp)) LogInventory("current inventory", lp.pawn, nullptr);
    else Log("loadout: no usable local player right now");
}
}  // namespace

// ---- public ------------------------------------------------------------------------------------------------------------------------
void StartLoadout() {
    LoadSettings();
    AddFrameCallback(&Frame);
    LogSettings();
}

// Horde ADAM shop: gives and equips a gene tonic (plasmid class name, tracks 2-4) on the local player for this match.
// Only while the loadout is granted: Restore() at the round's end removes plasmids that were not in the snapshot and
// puts the snapshot's tracks back, so nothing bought reaches a save (the save swap also stores the snapshot).
static bool g_tonicTest = false;  // "!loadout tonic <Class>": test equip without the Horde snapshot (logged CHEAT)
// Mod objects (tonic stat modifiers) on this pawn whose Label names the plasmid class (Label is
// "ShockPlayerPlasmidEquipped_<Class>_spec_N"). One set per equipped tonic is the vanilla count.
static int CountTonicMods(void* pawn, const char* className) {
    const std::string want = std::string("PlasmidEquipped_") + className + "_spec_";
    int n = 0;
    for (void* m : FindObjectsOfClass("Mod", "", 4096)) {
        void* mgr = GetObjectProp(m, "Manager");
        if (!mgr || GetObjectProp(mgr, "PawnOwner") != pawn) continue;
        if (GetNameProp(m, "Label").find(want) != std::string::npos) ++n;
    }
    return n;
}
bool LoadoutBuyTonic(const char* className, std::string& msg) {
    LocalPlayer lp = ReadLocalPlayer();
    if ((!g_snap.valid && !g_tonicTest) || !PawnUsable(lp)) {
        msg = "loadout not granted (no snapshot to restore later)";
        return false;
    }
    void* pawn = lp.pawn;
    const FNameValue n = NameOf(className);
    if (!n.index) {
        msg = "unknown name";
        return false;
    }
    OpGuard guard(pawn, lp.controller);
    Tracks t0 = ReadTracks(pawn);
    if (!t0.ok) {
        msg = "no plasmid tracks";
        return false;
    }
    for (int tr = 1; tr < 5; ++tr)
        for (int k = 0; k < 6; ++k)
            if (SameName(t0.eq[tr][k], n)) {
                msg = "already equipped";
                return false;
            }
    {
        Inv has(pawn, L"IsPlasmidAvailable");
        has.Arg("PlasmidName", n).Run();
        if (!(has.Ret<uint32_t>(0) & 1)) {
            Inv add(pawn, L"AddAvailablePlasmid");
            add.Arg("PlasmidName", n).Run();
        }
        Inv has2(pawn, L"IsPlasmidAvailable");
        has2.Arg("PlasmidName", n).Run();
        if (!(has2.Ret<uint32_t>(0) & 1)) {
            msg = "could not be added (class not usable here)";
            return false;
        }
    }
    // Which track? EquipPlasmid picks the plasmid's own track; probe at slot 0, then move it to a free slot.
    auto findIn = [&](const Tracks& t, int& trOut, int& kOut) {
        for (int tr = 2; tr < 5; ++tr)
            for (int k = 0; k < 6; ++k)
                if (SameName(t.eq[tr][k], n)) {
                    trOut = tr, kOut = k;
                    return true;
                }
        return false;
    };
    {
        Inv e(pawn, L"EquipPlasmid");
        e.Arg("PlasmidName", n).Arg("slotNumber", 0).Run();
    }
    const int modsFirst = CountTonicMods(pawn, className);
    Tracks t1 = ReadTracks(pawn);
    int tr = -1, k = -1;
    if (!findIn(t1, tr, k)) {
        // Slot 0 may be locked (no tonic slots in this save): unlock one on every tonic track and retry.
        for (int x = 2; x < 5; ++x)
            if (TrackSlots(pawn, static_cast<uint8_t>(x)) < 1) SetTrackSlots(pawn, static_cast<uint8_t>(x), 1);
        Inv e(pawn, L"EquipPlasmid");
        e.Arg("PlasmidName", n).Arg("slotNumber", 0).Run();
        t1 = ReadTracks(pawn);
        if (!findIn(t1, tr, k)) {
            msg = "could not be equipped";
            return false;
        }
    }
    const FNameValue displaced = t0.eq[tr][k];
    if (displaced.index) {  // it took slot 0 from another tonic: give that one its slot back, use a free one
        int freeK = -1;
        for (int x = 0; x < 6 && freeK < 0; ++x)
            if (!t0.eq[tr][x].index) freeK = x;
        if (freeK < 0) {
            Inv u(pawn, L"UnEquipPlasmid");
            u.Arg("PlasmidName", n).Run();
            Inv e(pawn, L"EquipPlasmid");
            e.Arg("PlasmidName", displaced).Arg("slotNumber", k).Run();
            msg = "track " + std::to_string(tr) + " is full (6 tonics)";
            return false;
        }
        if (TrackSlots(pawn, static_cast<uint8_t>(tr)) < freeK + 1) SetTrackSlots(pawn, static_cast<uint8_t>(tr), freeK + 1);
        // 2026-12-24: re-equipping it straight into the free slot left the first equip's stat mods in place (two sets:
        // Wrench Jockey counted twice). Take it off first, so each equip adds exactly one set.
        // The displaced tonic kept its mods too when the slot was taken: take it off before it goes back.
        const std::string dn = NameText(displaced);
        const int dBefore = CountTonicMods(pawn, dn.c_str());
        Inv u0(pawn, L"UnEquipPlasmid");
        u0.Arg("PlasmidName", n).Run();
        Inv ud(pawn, L"UnEquipPlasmid");
        ud.Arg("PlasmidName", displaced).Run();
        const int dOff = CountTonicMods(pawn, dn.c_str());
        Inv e1(pawn, L"EquipPlasmid");
        e1.Arg("PlasmidName", displaced).Arg("slotNumber", k).Run();
        Inv e2(pawn, L"EquipPlasmid");
        e2.Arg("PlasmidName", n).Arg("slotNumber", freeK).Run();
        k = freeK;
        Log("loadout: tonic %s moved to slot %d; %s mods %d while displaced, %d off, %d back", className, freeK + 1, dn.c_str(), dBefore,
            dOff, CountTonicMods(pawn, dn.c_str()));
    }
    Tracks t2 = ReadTracks(pawn);
    int tr2 = -1, k2 = -1;
    const bool ok = findIn(t2, tr2, k2) && (!displaced.index || SameName(t2.eq[tr][0], displaced));
    msg = "track " + std::to_string(tr2) + " slot " + std::to_string(k2 + 1) + ", mods after first equip " + std::to_string(modsFirst) +
          ", now " + std::to_string(CountTonicMods(pawn, className)) + (displaced.index ? " (moved off slot 1: " + NameText(displaced) + ")" : "");
    return ok;
}
std::string PlasmidFamily(const std::string& n) {
    std::string f = n;
    for (auto& c : f) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    for (const char* t : {"three", "two"}) {
        const size_t k = strlen(t);
        if (f.size() > k && f.compare(f.size() - k, k, t) == 0) {
            f.resize(f.size() - k);
            break;
        }
    }
    return f;
}
// The local player has a plasmid/tonic of this family (ElectricBolt, ElectricBoltTwo...) available.
bool LoadoutHasPlasmidFamily(const char* family) {
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn) return false;
    const std::string fam = PlasmidFamily(family);
    for (auto& n : ReadAvailable(lp.pawn))
        if (PlasmidFamily(NameText(n)) == fam) return true;
    return false;
}
// Horde ADAM shop: the plasmid of this family on track 1 now ("" if none).
std::string LoadoutPlasmidOfFamily(const char* family) {
    const std::string fam = PlasmidFamily(family);
    for (auto& n : g_resolvedPlasmids) {
        const std::string t = NameText(n);
        if (PlasmidFamily(t) == fam) return t;
    }
    return std::string();
}
// Horde ADAM shop: a new plasmid, or a family's next tier in place of the lower one, for this match.
bool LoadoutHordeSetPlasmid(const char* className, std::string& msg) {
    LocalPlayer lp = ReadLocalPlayer();
    if (RoundMode() != 3 || g_set.hordePlasmids.empty() || !g_snap.valid || !PawnUsable(lp)) {
        msg = "not a Horde round with the loadout granted";
        return false;
    }
    const std::string fam = PlasmidFamily(className);
    const auto before = g_matchPlasmids;
    bool replaced = false;
    for (auto& alts : g_matchPlasmids) {
        bool same = false;
        for (auto& a : alts) same |= PlasmidFamily(a) == fam;
        if (same) {
            alts = {className};
            replaced = true;
            break;
        }
    }
    if (!replaced) {
        if (static_cast<int>(g_matchPlasmids.size()) >= (std::min)(6, g_set.plasmidSlots)) {
            msg = "all plasmid slots are full";
            return false;
        }
        g_matchPlasmids.push_back({className});
    }
    {
        OpGuard guard(lp.pawn, lp.controller);
        GrantPlasmids(lp.pawn, true);
    }
    const FNameValue n = NameOf(className);
    if (!n.index || !Contains(g_resolvedPlasmids, n)) {
        msg = "could not be equipped (class not usable here)";
        g_matchPlasmids = before;  // back to what worked
        OpGuard guard(lp.pawn, lp.controller);
        GrantPlasmids(lp.pawn, true);
        return false;
    }
    msg = replaced ? "upgraded" : "added";
    return true;
}
bool LoadoutGrantedNow() { return g_snap.valid; }

bool LoadoutTonicEquipped(const char* className) {
    LocalPlayer lp = ReadLocalPlayer();
    if (!PawnUsable(lp)) return false;
    const FNameValue n = NameOf(className);
    if (!n.index) return false;
    Tracks t = ReadTracks(lp.pawn);
    for (int tr = 2; tr < 5; ++tr)
        for (int k = 0; k < 6; ++k)
            if (SameName(t.eq[tr][k], n)) return true;
    return false;
}

void LoadoutBeforeSave(bool syncSave) {
    g_saveSwapped = false;
    if (!g_snap.valid || g_opDepth) return;
    if (syncSave ? !g_set.saveSwapSync : !g_set.saveSwap) {
        Log("loadout: %s save while the loadout is granted; saved as it is (LoadoutSaveSwap%s=0)",
            syncSave ? "sync" : "game", syncSave ? "Sync" : "");
        return;
    }
    LocalPlayer lp = ReadLocalPlayer();
    if (!PawnUsable(lp) || Health(lp.pawn) <= 0.f) {
        Log("loadout: WARNING: %s save while the loadout is granted and no live player to swap; saved as it is",
            syncSave ? "sync" : "game");
        return;
    }
    if (lp.pawn != g_appliedPawn && !LooksGranted(lp.pawn)) {
        Log("loadout: %s save: this pawn does not carry the loadout; saved as it is", syncSave ? "sync" : "game");
        return;
    }
    if (!g_manual && !WantedByMode()) {  // mode already over, restore still pending: do it now, for good
        Log("loadout: %s save after the round: restoring the real inventory now", syncSave ? "sync" : "game");
        Restore(lp, false, "before a save, round over");
        return;
    }
    void* act = PropPtr(lp.pawn, "ActiveHoldable");
    g_heldBeforeSave = act ? ClassName(act) : "";
    Log("loadout: %s save: putting the real inventory back for it", syncSave ? "sync" : "game");
    Restore(lp, true, "for a save");
    g_saveSwapped = true;
}

void LoadoutAfterSave() {
    if (!g_saveSwapped) return;
    g_saveSwapped = false;
    LocalPlayer lp = ReadLocalPlayer();
    if (!PawnUsable(lp) || !g_snap.valid) return;
    Apply(lp, true, true, "after the save");
    if (!g_heldBeforeSave.empty()) EquipByClass(lp.pawn, g_heldBeforeSave);
}

bool LoadoutCommand(const char* line) {
    if (strncmp(line, "loadout", 7) != 0 || (line[7] != 0 && line[7] != ' ')) return false;
    const char* a = line + 7;
    while (*a == ' ') ++a;
    LocalPlayer lp = ReadLocalPlayer();
    if (!*a || !strcmp(a, "status")) {
        PrintStatus();
    } else if (!strcmp(a, "give")) {
        if (!PawnUsable(lp) || Health(lp.pawn) <= 0.f) {
            Log("loadout: give: no live local player");
        } else if (ServerModeActive()) {
            Log("loadout: give: not on a Server=1 copy");
        } else {
            g_manual = true;
            g_holdOff = false;
            if (!g_snap.valid) {
                TakeSnapshot(lp.pawn);
                LogInventory("real inventory saved", nullptr, &g_snap);
            }
            Apply(lp, true, true, "!loadout give");
            LogInventory("loadout", lp.pawn, nullptr);
            Log("loadout: given by hand; it stays until !loadout restore");
        }
    } else if (!strncmp(a, "tonic ", 6)) {
        std::string msg;
        g_tonicTest = true;
        const bool ok = LoadoutBuyTonic(a + 6, msg);
        g_tonicTest = false;
        Log("loadout: CHEAT test tonic %s on this player only: %s (%s)", a + 6, ok ? "equipped" : "not equipped", msg.c_str());
        PrintStatus();
    } else if (!strncmp(a, "testplasmids ", 13) && PawnUsable(lp)) {
        // testplasmids <A,B,...>: this player's active track becomes exactly these plasmids (test aid for the
        // cast-at-target plasmid tests; logged CHEAT; achievements blocked by the OpGuard like every grant).
        const auto keep = g_set.plasmids;
        g_set.plasmids.clear();
        for (auto& e : Split(a + 13, ",;")) g_set.plasmids.push_back(Split(e, "| "));
        {
            OpGuard guard(lp.pawn, lp.controller);
            GrantPlasmids(lp.pawn, true);
        }
        g_set.plasmids = keep;
        g_resolvedPlasmids.clear();
        Log("loadout: CHEAT test plasmids on this player only: %s", a + 13);
        PrintStatus();
    } else if (!strncmp(a, "bank ", 5) && PawnUsable(lp)) {
        // bank <Class>: gives this player a plasmid/tonic without equipping it, so it waits in the Gene Bank (test)
        const FNameValue n = NameOf(a + 5);
        bool was = false, now = false;
        if (n.index) {
            Inv has(lp.pawn, L"IsPlasmidAvailable");
            has.Arg("PlasmidName", n).Run();
            was = (has.Ret<uint32_t>(0) & 1) != 0;
            if (!was) {
                Inv add(lp.pawn, L"AddAvailablePlasmid");
                add.Arg("PlasmidName", n).Run();
            }
            Inv has2(lp.pawn, L"IsPlasmidAvailable");
            has2.Arg("PlasmidName", n).Run();
            now = (has2.Ret<uint32_t>(0) & 1) != 0;
        }
        Log("loadout: CHEAT test bank %s on this player only: available before %d, now %d (not equipped)", a + 5, was, now);
        PrintStatus();
    } else if (!strncmp(a, "research", 8) && PawnUsable(lp)) {
        // research: this player's ResearchTracks (ShockPlayer, [Travel]): name, score/max, leveled up
        const int off = FindPropertyOffset(lp.pawn, "ResearchTracks");
        struct {
            uintptr_t data;
            int32_t num, max;
        } arr{};
        std::string out;
        int scored = 0;
        if (off >= 0 && ReadBytes(U(lp.pawn) + off, &arr, sizeof(arr)) && arr.data && arr.num > 0 && arr.num < 200)
            for (int i = 0; i < arr.num; ++i) {
                int32_t nameIdx = 0, cur = 0, mx = 0;
                const uintptr_t e = arr.data + static_cast<uintptr_t>(i) * 40;
                ReadBytes(e, &nameIdx, 4);
                ReadBytes(e + 0x1c, &cur, 4);
                ReadBytes(e + 0x20, &mx, 4);
                // the level, as the game's scripts read it (GetResearchLevelForTrack)
                struct {
                    int32_t name[2];
                    int32_t ret;
                } q{{nameIdx, 0}, -1};
                CallFunction(lp.pawn, L"GetResearchLevelForTrack", &q, sizeof(q));
                if (!cur && q.ret <= 0 && !strstr(a, "all")) continue;
                ++scored;
                char b[128];
                snprintf(b, sizeof(b), "%s%s %d/%d level %d", out.empty() ? "" : ", ", NameText(nameIdx).c_str(), cur, mx, q.ret);
                out += b;
            }
        Log("loadout: research on this player: %d tracks, %d with a score: %s", arr.num, scored, out.empty() ? "-" : out.c_str());
    } else if ((!strncmp(a, "adam ", 5) || !strncmp(a, "eve ", 4) || !strncmp(a, "money ", 6)) && PawnUsable(lp)) {
        // "!loadout adam|eve|money <n>" (logged CHEAT, per-player isolation test 2026-12-24): sets this player's own pool.
        const char* prop = a[0] == 'a' ? "ADAM" : a[0] == 'e' ? "BioAmmo" : "Credits";
        const char* v = strchr(a, ' ') + 1;
        const int off = FindPropertyOffset(lp.pawn, prop);
        if (off >= 0) {
            const uintptr_t at = U(lp.pawn) + off;
            if (a[0] == 'e') {
                const float before = Prop<float>(lp.pawn, prop, 0.f);
                *reinterpret_cast<float*>(at) = static_cast<float>(atof(v));
                Log("loadout: CHEAT %s %.1f -> %.1f on this player only", prop, before, Prop<float>(lp.pawn, prop, 0.f));
            } else {
                const int before = Prop<int>(lp.pawn, prop, 0);
                *reinterpret_cast<int*>(at) = atoi(v);
                Log("loadout: CHEAT %s %d -> %d on this player only", prop, before, Prop<int>(lp.pawn, prop, 0));
            }
        }
        PrintStatus();
    } else if (!strncmp(a, "giveitem ", 9) && PawnUsable(lp)) {
        // giveitem <Class> [n] (logged CHEAT, test aid, 2026-12-25): ShockPlayer.GiveItemClass on this player, so the
        // game's own inventory message runs the scripts. Pass 2 lost the ResearchCamera at the 2-SubBay backup tube
        // (it runs only when a cheat skipped the Fisheries collect tube) and could not take the 4-Recreation photos.
        // An unknown class lists loaded classes with that text in the name.
        char name[96] = {};
        int n = 1;
        sscanf_s(a + 9, "%95s %d", name, (unsigned)sizeof(name), &n);
        void* cls = name[0] ? FindLoadedClass(name) : nullptr;
        if (!cls) {
            std::string list;
            for (auto& c : FindLoadedClasses(name, 30)) list += c + " ";
            Log("loadout: giveitem: no class '%s'; loaded classes with it: %s", name, list.empty() ? "-" : list.c_str());
        } else {
            // Only inventory items: "Camera" and "Film" are engine classes of the same name (they gave nothing).
            std::string chain;
            bool item = false;
            uintptr_t c = U(cls);
            for (int d = 0; c && d < 32; ++d) {
                const std::string nm = ObjectName(P(c));
                chain += (chain.empty() ? "" : "<") + nm;
                item |= nm.find("Item") != std::string::npos || nm == "Ammunition";
                uintptr_t sup = 0;
                if (!Rd(c + 0x40, sup)) break;
                c = sup;
            }
            if (!item) {
                std::string list;
                for (auto& lc : FindLoadedClasses(name, 30)) list += lc + " ";
                Log("loadout: giveitem: %s is not an inventory item (%s); loaded classes with it: %s", name, chain.c_str(), list.c_str());
            } else
                Log("loadout: CHEAT giveitem %s x%d -> %d (count now %d; %s)", name, n, GiveItems(lp.pawn, cls, n), ItemCount(lp.pawn, cls),
                    chain.c_str());
        }
    } else if (!strncmp(a, "untonic ", 8)) {
        const FNameValue n = NameOf(a + 8);
        if (PawnUsable(lp) && n.index) {
            const int before = CountTonicMods(lp.pawn, a + 8);
            OpGuard guard(lp.pawn, lp.controller);
            Inv u(lp.pawn, L"UnEquipPlasmid");
            u.Arg("PlasmidName", n).Run();
            Log("loadout: CHEAT test untonic %s on this player only: mods %d -> %d", a + 8, before, CountTonicMods(lp.pawn, a + 8));
        }
        PrintStatus();
    } else if (!strcmp(a, "restore")) {
        g_manual = false;
        if (!g_snap.valid) {
            Log("loadout: restore: nothing to restore (no snapshot)");
        } else if (!PawnUsable(lp) || Health(lp.pawn) <= 0.f) {
            Log("loadout: restore: no live local player; it happens automatically once there is one and the mode is off");
        } else {
            Restore(lp, false, "!loadout restore");
            LogInventory("after restore", lp.pawn, nullptr);
        }
        if (WantedByMode()) {
            g_holdOff = true;
            g_holdRound = PvpModesRoundId();
            g_holdState = PvpModesStateCode();
            Log("loadout: a round is running; no automatic loadout until the round state changes (!loadout give for now)");
        }
    } else if (!strcmp(a, "restock")) {
        // Shift 15 (user 22:13: "full restock the bots"). Logged CHEAT.
        if (!PawnUsable(lp) || Health(lp.pawn) <= 0.f) Log("loadout: restock: no live local player");
        else LoadoutRestock(lp.pawn, "user request");
    } else if (!strcmp(a, "refill")) {
        if (g_snap.valid && PawnUsable(lp)) Apply(lp, false, true, "!loadout refill");
        else Log("loadout: refill: not granted");
    } else if (!strcmp(a, "on") || !strcmp(a, "off")) {
        g_set.enabled = !strcmp(a, "on");
        Log("loadout: ModeLoadout %d for this session (coop.ini [PvP] ModeLoadout keeps the default)", g_set.enabled);
    } else if (!strncmp(a, "topup ", 6)) {
        ParseModes(a + 6, g_set.topUp);
        Log("loadout: top-up in %s for this session", ModesText(g_set.topUp).c_str());
    } else if (!strcmp(a, "reload")) {
        LoadSettings();
        LogSettings();
    } else if (!strcmp(a, "snapshot")) {
        if (g_snap.valid) LogInventory("snapshot (real inventory)", nullptr, &g_snap);
        else Log("loadout: no snapshot");
    } else {
        Log("loadout: usage: !loadout status | give | restore | refill | snapshot | on | off | topup ffa,tdm,horde|none "
            "| reload");
    }
    return true;
}
// Shift 15 (user 22:13 "full restock the bots"; 22:17 "so combat never stalls"): ammo of every type for the guns
// carried to the loadout cap (x stack-size modifier), clips full, health and EVE full, EVE hypos and first aid to 9.
// No weapons are given. Logged CHEAT.
void LoadoutRestock(void* pawn, const char* why) {
        LogInventory("restock: before", pawn, nullptr);
        float mod = 1.f;
        {
            Inv c(pawn, L"GetStackSizeModifier");
            if (c.Run()) mod = c.Ret<float>(1.f);
            if (!(mod > 0.f && mod < 20.f)) mod = 1.f;
        }
        std::set<std::string> carried;
        for (void* w : Holdables(pawn)) {
            carried.insert(ClassName(w));
            FillClip(w);
        }
        std::string got;
        for (const AmmoCap& ac : kAmmo) {
            const std::string gun = std::string(ac.cls).substr(0, std::string(ac.cls).find('_'));
            if (!carried.count(gun)) continue;
            void* cls = ClassByName(ac.cls, pawn);
            if (!cls) continue;
            const int cap = std::max(1, static_cast<int>(std::lround(ac.cap * mod)));
            const int cur = ItemCount(pawn, cls);
            if (cur < cap) GiveItems(pawn, cls, cap - cur);
            got += " " + std::string(ac.cls) + " " + std::to_string(cur) + "->" + std::to_string(ItemCount(pawn, cls));
        }
        for (const char* k : {"BioAmmoHypo", "MedHypo"}) {
            void* cls = ClassByName(k, pawn);
            const int cur = cls ? ItemCount(pawn, cls) : 0;
            if (cls && cur < 9) GiveItems(pawn, cls, 9 - cur);
            got += std::string(" ") + k + " " + std::to_string(cur) + "->" + std::to_string(cls ? ItemCount(pawn, cls) : 0);
        }
        const float h0 = Health(pawn), hm = Prop<float>(pawn, "MaxHealth", 0.f);
        if (hm > 0.f && h0 < hm) SetProp(pawn, "Health", hm);
        const float e0 = Prop<float>(pawn, "BioAmmo", 0.f);
        FillEve(pawn);
        RefreshUi(pawn);
        Log("loadout: CHEAT (%s) restock: health %.0f->%.0f (max %.0f), EVE %.0f->%.0f;%s", why, h0, Health(pawn), hm, e0,
            Prop<float>(pawn, "BioAmmo", 0.f), got.c_str());
        LogInventory("restock: after", pawn, nullptr);
}
// Autocombat's last-resort ammo top-up (logged CHEAT there).
bool LoadoutGiveItems(void* pawn, void* cls, int n) { return GiveItems(pawn, cls, n); }
}  // namespace coop
