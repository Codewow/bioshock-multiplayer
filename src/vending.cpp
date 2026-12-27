// Vending for the autopilot (see vending.h).
//
// Reverse engineering (BioshockHD.exe, RVAs; re/engine tools da.py, calls.py, rtti.py):
//   - VendingStation (ShockGame) -> DispenserMachine -> ShockMachine -> Actor. Runtime offsets (classdump
//     estimate + 0xC): ShockMachine.bIsHacked 0x528 bit0, ShockMachine.CurrentPlayer 0x52C,
//     VendingStation.IsBandito 0x550 bit0, VendingStation.VendingTable 0x554 (VendingLootTable).
//   - VendingLootTable.VendingLootSpec (TArray at +0x4C) of ConfigableVendingLootSpecification, 0x20 bytes:
//     +0 ItemClass, +4 PickupClass, +8 StackSize, +0xC CostAdjustment, +0x10 bits (bit0 DisplayWhenHacked,
//     bit1 DisplayWhenUnHacked), +0x14 SupplySize (0 = unlimited), +0x18 AmountPurchased, +0x1C cost (the
//     price, written only by the screen's refresh: see Price()).
//   - The vending screen's buy: AShockPlayer::execOnMovieEvent (0x1D1A30) -> 0x1E2FE0, which takes the
//     event's "Slot" (int), checks ShockPlayer.CurrentStation (0x968) IsA VendingStation and calls its
//     vtable slot 192 (+0x300). AVendingStation vtable 0x1113ABC: [191] 0x259EB0 = CanAfford(cost)
//     (cost <= CurrentPlayer.Credits 0xAF0), [192] 0x259ED0 = Purchase(int displayIndex), thiscall, ret 4.
//   - 0x259ED0: counts the rows the screen lists (not sold out, Display bit for the hacked state, not
//     filtered by the player's ItemFiltrationList, ammo only for a gun the player owns, health/EVE kits
//     hidden when full, ...); for row == displayIndex: CurrentPlayer.RemoveCredits(cost) (0x1D43F0; a
//     Gatherer's Garden takes ADAM instead), 0x256970(PickupClass, ItemClass, StackSize) = ItemStack into
//     CurrentPlayer.InventoryManager (a pickup at the machine if that fails), PlayerStatsManager
//     .PurchasedItem(ItemClass, Player), ++AmountPurchased, 0x2597B0 (refresh the "Vending" Flash movie,
//     nothing when it is not open). It does not check the money (the screen does, CanAfford): we do.
//   - The vending screen pauses the game (VendingStation.Interacting: SetPause(true)); we never open it.
// To buy one specific row without knowing the screen's filters, the Display bits of every other row are
// cleared for the call (so our row is display index 0) and restored right after. If our row is filtered
// out (e.g. ammo for a gun we do not own), nothing is bought.
#include "vending.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "autocombat.h"
#include "log.h"
#include "net.h"

namespace coop {
namespace {
constexpr uintptr_t kActLocation = 0x1D8;
constexpr uintptr_t kActXLevel = 0xFC;
constexpr uintptr_t kRvaPurchase = 0x259ED0;   // AVendingStation::Purchase(int displayIndex)
constexpr uintptr_t kVtPurchase = 0x300;       // its vtable slot (192)
constexpr int kOffHacked = 0x528, kOffCurrentPlayer = 0x52C, kOffTable = 0x554, kOffSpecs = 0x4C;
constexpr float kDetourRange = 1500.f;
constexpr int kMaxPerVisit = 3;

#pragma pack(push, 4)
struct Spec {
    void* item;
    void* pickup;
    int32_t stack;
    float costAdj;
    uint32_t bits;  // bit0 DisplayWhenHacked, bit1 DisplayWhenUnHacked
    int32_t supply;
    int32_t bought;
    int32_t cost;
};
#pragma pack(pop)
static_assert(sizeof(Spec) == 0x20, "ConfigableVendingLootSpecification is 0x20 bytes");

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
float Now() { return static_cast<float>(GetTickCount64() % 100000000ULL) / 1000.f; }
FVector Loc(const void* a) {
    FVector v{};
    Rd(U(a) + kActLocation, v);
    return v;
}
float Dist(const FVector& a, const FVector& b) {
    const float x = a.X - b.X, y = a.Y - b.Y, z = a.Z - b.Z;
    return sqrtf(x * x + y * y + z * z);
}
int IProp(const void* o, const char* n, int def) {
    const int off = o ? FindPropertyOffset(o, n) : -1;
    int v = def;
    return off >= 0 && Rd(U(o) + off, v) ? v : def;
}
float FProp(const void* o, const char* n, float def) {
    const int off = o ? FindPropertyOffset(o, n) : -1;
    float v = def;
    return off >= 0 && Rd(U(o) + off, v) ? v : def;
}
void* ZoneOf(const void* a) {
    const int off = a ? FindPropertyOffset(a, "Region") : -1;
    uintptr_t z = 0;
    return off >= 0 && Rd(U(a) + off, z) ? reinterpret_cast<void*>(z) : nullptr;
}
std::vector<void*> ObjArr(const void* o, const char* prop, int maxN) {
    std::vector<void*> out;
    const int off = o ? FindPropertyOffset(o, prop) : -1;
    struct Arr { uintptr_t data; int32_t num, max; } arr{};
    if (off < 0 || !Rd(U(o) + off, arr) || arr.num <= 0 || arr.num > maxN) return out;
    for (int i = 0; i < arr.num; ++i) {
        uintptr_t c = 0;
        if (Rd(arr.data + i * 4, c) && c) out.push_back(reinterpret_cast<void*>(c));
    }
    return out;
}
int Credits(void* pawn) { return IProp(pawn, "Credits", 0); }
int CountOf(const std::map<void*, int>& inv, void* cls) {
    auto it = inv.find(cls);
    return it == inv.end() ? 0 : it->second;
}
int CountNamed(const std::map<void*, int>& inv, const char* clsName) {
    int n = 0;
    for (auto& [c, k] : inv)
        if (ObjectName(c) == clsName) n += k;
    return n;
}

// ---- machines -------------------------------------------------------------------------------------
bool OffsetsOk(void* m) {
    static int ok = -1;
    if (ok >= 0) return ok == 1;
    void* table = GetObjectProp(m, "VendingTable");
    const int cp = FindPropertyOffset(m, "CurrentPlayer"), vt = FindPropertyOffset(m, "VendingTable"),
              sp = table ? FindPropertyOffset(table, "VendingLootSpec") : -2;
    uintptr_t vtbl = 0, fn = 0;
    Rd(U(m), vtbl);
    Rd(vtbl + kVtPurchase, fn);
    ok = cp == kOffCurrentPlayer && vt == kOffTable && (sp == kOffSpecs || sp == -2) && fn == ExeBase() + kRvaPurchase ? 1 : 0;
    Log("vending: native purchase check: CurrentPlayer @%#x, VendingTable @%#x, VendingLootSpec @%#x, vtable[192] = exe+%#x (want %#x) -> %s",
        cp, vt, sp, static_cast<unsigned>(fn ? fn - ExeBase() : 0), static_cast<unsigned>(kRvaPurchase), ok ? "OK" : "MISMATCH: buying disabled");
    return ok == 1;
}
bool IsVendor(void* a) { return a && IsA(a, "VendingStation") && !IsA(a, "GrowthStation") && ActorLive(a); }
bool Hacked(void* m) {
    uint8_t b = 0;
    return Rd(U(m) + kOffHacked, b) && (b & 1);
}
const char* Brand(void* m) { return GetBoolProp(m, "IsBandito") == 1 ? "El Ammo Bandito" : "Circus of Values"; }
bool Specs(void* m, Spec*& data, int& num) {
    data = nullptr;
    num = 0;
    uintptr_t table = 0;
    struct Arr { uintptr_t data; int32_t num, max; } arr{};
    if (!Rd(U(m) + kOffTable, table) || !table || !Rd(table + kOffSpecs, arr) || arr.num <= 0 || arr.num > 64 || !arr.data) return false;
    data = reinterpret_cast<Spec*>(arr.data);
    num = arr.num;
    return true;
}
bool ReadSpec(Spec* data, int i, Spec& s) { return Rd(U(data) + i * sizeof(Spec), s); }
// Listed for this machine's hacked state and not sold out (the screen's other filters are not known here).
bool Offered(void* m, const Spec& s) {
    if (!s.item) return false;
    if (s.supply > 0 && s.bought >= s.supply) return false;
    return (s.bits & (Hacked(m) ? 1u : 2u)) != 0;
}
bool Usable(void* m) {
    bool b = true;
    const int size = FunctionParmsSize(m, L"CanBeUsedNow");
    if (size >= 4 && size <= 16) {
        uint8_t parms[16] = {};
        if (CallFunction(m, L"CanBeUsedNow", parms, static_cast<size_t>(size))) b = (parms[0] & 1) != 0;
    }
    return b;
}

// The price the screen shows and charges. Spec.cost is only written by the screen's refresh (0x2597B0, run
// when the "CraftingStation" movie is open), so it is computed here the same way and written before buying:
//   F  = CurrentPlayer.ModifyStat('VendingPrice_PercentBonus', 1.0)   (tonics; 0x244950 = native ModifyStat)
//   c1 = (int)ceil(Item.CreditValue * StackSize * CostAdjustment * F)  (Item = GameInfo.GetItemFromClass)
//   cost = (int)(c1 * F)                                               (vending, not the Gatherer's Garden)
float PriceFactor(void* pawn) {
    float f = 1.f;
    FNameValue n{};
    const int size = pawn ? FunctionParmsSize(pawn, L"ModifyStat") : -1;
    const int ro = size > 0 ? FunctionParamOffset(pawn, L"ModifyStat", "ReturnValue") : -1;
    if (size >= 16 && size <= 32 && ro >= 12 && ro + 4 <= size && LookupName(L"VendingPrice_PercentBonus", n)) {
        uint8_t parms[32] = {};
        memcpy(parms, &n, 8);
        const float base = 1.f;
        memcpy(parms + 8, &base, 4);
        if (CallFunction(pawn, L"ModifyStat", parms, static_cast<size_t>(size))) memcpy(&f, parms + ro, 4);
    }
    return std::isfinite(f) && f > 0.f && f < 10.f ? f : 1.f;
}
float CreditValue(void* anyActor, void* itemClass) {
    static std::map<void*, float> cache;
    auto it = cache.find(itemClass);
    if (it != cache.end()) return it->second;
    void* level = GetObjectProp(anyActor, "Level");
    void* game = level ? GetObjectProp(level, "Game") : nullptr;
    void* item = nullptr;
    const int size = game ? FunctionParmsSize(game, L"GetItemFromClass") : -1;
    if (size == 8) {
        uint8_t parms[8] = {};
        memcpy(parms, &itemClass, 4);
        const int ro = FunctionParamOffset(game, L"GetItemFromClass", "ReturnValue");
        if (ro == 4 && CallFunction(game, L"GetItemFromClass", parms, sizeof(parms))) memcpy(&item, parms + 4, 4);
    }
    if (!item)  // no GameInfo: any loaded item object of that class
        for (void* o : FindObjectsOfClass(ObjectName(itemClass).c_str(), "", 64))
            if (ClassName(o) == ObjectName(itemClass)) {
                item = o;
                break;
            }
    const float v = item ? FProp(item, "CreditValue", -1.f) : -1.f;
    if (v >= 0.f) cache[itemClass] = v;
    return v;
}
int Price(void* pawn, void* m, const Spec& s) {
    const float cv = CreditValue(pawn ? pawn : m, s.item);
    if (cv < 0.f) return -1;
    const float f = PriceFactor(pawn);
    const float x = cv * static_cast<float>(s.stack) * s.costAdj * f;
    const int c1 = static_cast<int>(static_cast<float>(ceil(static_cast<double>(x))));
    return static_cast<int>(static_cast<float>(c1) * f);
}

std::string g_map;
std::vector<void*> g_machines;
float g_scanAt = -1e9f;
std::map<void*, float> g_skipUntil;
void* g_goal = nullptr;
float g_goalSince = 0.f;

std::string Describe(void* m) {
    void* pawn = ReadLocalPlayer().pawn;
    std::string items;
    Spec* data = nullptr;
    int num = 0;
    if (Specs(m, data, num))
        for (int i = 0; i < num; ++i) {
            Spec s{};
            if (!ReadSpec(data, i, s) || !s.item) continue;
            char buf[160];
            snprintf(buf, sizeof(buf), "%s%s x%d $%d%s", items.empty() ? "" : ", ", ObjectName(s.item).c_str(), s.stack, Price(pawn, m, s),
                     !Offered(m, s) ? (s.supply > 0 && s.bought >= s.supply ? " (sold out)" : " (hidden)") : "");
            items += buf;
        }
    const FVector l = Loc(m);
    void* table = GetObjectProp(m, "VendingTable");
    char head[400];
    snprintf(head, sizeof(head), "%s (%s, label '%s', table %s, hacked %d, usable %d) at (%.0f, %.0f, %.0f)", ObjectName(m).c_str(), Brand(m),
             GetNameProp(m, "Label").c_str(), table ? ObjectName(table).c_str() : "None", Hacked(m), Usable(m), l.X, l.Y, l.Z);
    return std::string(head) + ": " + (items.empty() ? "(no items)" : items);
}
void Rescan(bool force) {
    const std::string map = CurrentMapName();
    const float now = Now();
    if (!force && map == g_map && now - g_scanAt < 15.f) return;
    const bool newMap = map != g_map;
    g_scanAt = now;
    g_map = map;
    g_machines.clear();
    for (void* a : FindObjectsOfClass("VendingStation", "", 512))
        if (IsVendor(a)) g_machines.push_back(a);
    if (newMap) {
        g_skipUntil.clear();
        g_goal = nullptr;
        Log("vending: %s: %u machines", map.c_str(), static_cast<unsigned>(g_machines.size()));
        for (void* m : g_machines) Log("vending:   %s", Describe(m).c_str());
    }
}

// ---- needs ----------------------------------------------------------------------------------------
struct Need {
    std::vector<void*> classes;  // any of these
    std::string byName;          // or an item class of this name (a kit class may not be loaded until one is owned)
    std::string what;            // "ammo for Pistol (8 rounds, clip 12)"
    void* gun = nullptr;
};
int Magazine(void* w) {
    const int size = FunctionParmsSize(w, L"GetMagazineSize");
    if (size >= 4 && size <= 16) {
        uint8_t parms[16] = {};
        const int ro = FunctionParamOffset(w, L"GetMagazineSize", "ReturnValue");
        int v = 0;
        if (ro >= 0 && ro + 4 <= size && CallFunction(w, L"GetMagazineSize", parms, static_cast<size_t>(size)) && (memcpy(&v, parms + ro, 4), v > 0))
            return v;
    }
    const int b = IProp(w, "BaseMagazineSize", 0);
    return b > 0 ? b : 1;
}
// Priority order: ammo for guns at or below one clip, EVE hypo at 0, first aid at 0. `all` (test): every
// carried gun's ammo, low or not, after the real needs.
std::vector<Need> Needs(void* pawn, bool all) {
    std::vector<Need> out, extra;
    const auto inv = PlayerInventoryCounts(pawn);
    for (void* w : ObjArr(pawn, "Holdables", 64)) {
        const std::string c = ClassName(w);
        if (c == "Wrench" || c == "ResearchCamera" || GetBoolProp(w, "UsesAmmunition") != 1) continue;
        std::vector<void*> types = ObjArr(w, "AvailableAmmoTypes", 8);
        if (types.empty()) types = ObjArr(w, "AllPossibleAmmoClasses", 8);
        if (types.empty()) continue;
        int total = IProp(w, "RoundsRemaining", 0);
        for (void* t : types) total += CountOf(inv, t);
        const int mag = Magazine(w);
        Need n;
        n.classes = types;
        n.gun = w;
        n.what = "ammo for " + c + " (" + std::to_string(total) + " rounds, clip " + std::to_string(mag) + ")";
        (total <= mag ? out : extra).push_back(n);
    }
    const struct { const char* cls; const char* what; } kits[] = {{"BioAmmoHypo", "EVE hypo"}, {"MedHypo", "first aid"}};
    for (auto& k : kits) {
        if (CountNamed(inv, k.cls) > 0) continue;
        Need n;
        n.byName = k.cls;
        n.what = std::string(k.what) + " (0 carried)";
        out.push_back(n);
    }
    if (all) out.insert(out.end(), extra.begin(), extra.end());
    return out;
}
bool Matches(const Need& n, void* item) {
    if (!item) return false;
    if (!n.byName.empty()) return ObjectName(item) == n.byName;
    return std::find(n.classes.begin(), n.classes.end(), item) != n.classes.end();
}
// Cheapest offered row of this machine for a need that the pawn can pay for; -1 if none.
int BestRow(void* pawn, void* m, const Need& n, int money, const std::vector<int>& skipRows) {
    Spec* data = nullptr;
    int num = 0, best = -1, bestCost = 0;
    if (!Specs(m, data, num)) return -1;
    for (int i = 0; i < num; ++i) {
        Spec s{};
        if (!ReadSpec(data, i, s) || !Offered(m, s) || !Matches(n, s.item)) continue;
        if (std::find(skipRows.begin(), skipRows.end(), i) != skipRows.end()) continue;
        const int price = Price(pawn, m, s);
        if (price < 0 || price > money) continue;
        if (best < 0 || price < bestCost) {
            best = i;
            bestCost = price;
        }
    }
    return best;
}

// ---- the purchase -----------------------------------------------------------------------------------
using Purchase_t = void(__thiscall*)(void* self, int displayIndex);
bool CallPurchase(uintptr_t fn, void* m, int idx) {
    __try {
        reinterpret_cast<Purchase_t>(fn)(m, idx);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
// Buys row `row` as the screen would. Returns true if it was sold (AmountPurchased up or money down).
bool BuyRow(const LocalPlayer& p, void* m, int row, const char* how) {
    Spec* data = nullptr;
    int num = 0;
    Spec s{};
    if (!OffsetsOk(m) || !Specs(m, data, num) || row < 0 || row >= num || !ReadSpec(data, row, s)) return false;
    uintptr_t vtbl = 0, fn = 0;
    if (!Rd(U(m), vtbl) || !Rd(vtbl + kVtPurchase, fn) || fn != ExeBase() + kRvaPurchase) return false;
    // The purchase looks items up through Level.Game (GetItemFromClass, 0x239A80) without a null check.
    void* level = GetObjectProp(m, "Level");
    if (!level || !GetObjectProp(level, "Game")) {
        Log("vending: no Level.Game here: not buying at %s", ObjectName(m).c_str());
        return false;
    }
    void* prevPlayer = nullptr;
    Rd(U(m) + kOffCurrentPlayer, prevPlayer);
    if (prevPlayer && prevPlayer != p.pawn) {
        Log("vending: %s is in use by %s: not buying", ObjectName(m).c_str(), ObjectName(prevPlayer).c_str());
        return false;
    }
    const int price = Price(p.pawn, m, s);
    const int moneyBefore = Credits(p.pawn);
    if (price < 0 || price > moneyBefore) {  // the screen greys these out (CanAfford); the purchase itself does not check
        Log("vending: %s at %s: price %d, money %d: not buying", ObjectName(s.item).c_str(), ObjectName(m).c_str(), price, moneyBefore);
        return false;
    }
    // What the screen's refresh writes before a human can click (Purchase charges Spec.cost).
    Wr<int32_t>(U(data) + row * sizeof(Spec) + 0x1C, price);
    s.cost = price;
    const auto invBefore = PlayerInventoryCounts(p.pawn);
    const int countBefore = CountOf(invBefore, s.item);
    // Every other row hidden for the call: ours is display index 0.
    std::vector<uint32_t> bits(num);
    for (int i = 0; i < num; ++i) {
        Rd(U(data) + i * sizeof(Spec) + 0x10, bits[i]);
        if (i != row) Wr<uint32_t>(U(data) + i * sizeof(Spec) + 0x10, bits[i] & ~3u);
    }
    Wr<void*>(U(m) + kOffCurrentPlayer, p.pawn);
    const bool called = CallPurchase(fn, m, 0);
    Wr<void*>(U(m) + kOffCurrentPlayer, prevPlayer);
    // The table may have been re-read: restore through the same array pointer if it still is the table's.
    Spec* data2 = nullptr;
    int num2 = 0;
    if (Specs(m, data2, num2) && data2 == data && num2 == num)
        for (int i = 0; i < num; ++i) {
            uint32_t now = 0;
            Rd(U(data) + i * sizeof(Spec) + 0x10, now);
            Wr<uint32_t>(U(data) + i * sizeof(Spec) + 0x10, (now & ~3u) | (bits[i] & 3u));
        }
    const int moneyAfter = Credits(p.pawn);
    const auto invAfter = PlayerInventoryCounts(p.pawn);
    const int countAfter = CountOf(invAfter, s.item);
    Spec s2{};
    ReadSpec(data, row, s2);
    const bool paid = s2.bought > s.bought || moneyAfter < moneyBefore;  // the native ++AmountPurchased marks a sale
    if (paid) {
        Log("vending: bought %s x%d for $%d at %s (%s, %s) (money %d -> %d, %s %d -> %d)%s", ObjectName(s.item).c_str(), s.stack, s.cost,
            ObjectName(m).c_str(), Brand(m), how, moneyBefore, moneyAfter, ObjectName(s.item).c_str(), countBefore, countAfter,
            countAfter > countBefore ? "" : " (not in the inventory: dropped as a pickup at the machine?)");
    } else {
        Log("vending: buying %s x%d for $%d at %s failed (%s): call %s, money %d -> %d, count %d -> %d, sold %d -> %d (the screen's filters hide it?)",
            ObjectName(s.item).c_str(), s.stack, s.cost, ObjectName(m).c_str(), how, called ? "ok" : "CRASHED (caught)", moneyBefore,
            moneyAfter, countBefore, countAfter, s.bought, s2.bought);
    }
    return paid;
}

void* NearestMachine(const FVector& from, float maxD) {
    void* best = nullptr;
    float bd = maxD;
    for (void* m : g_machines) {
        if (!IsVendor(m)) continue;
        const float d = Dist(Loc(m), from);
        if (d < bd) {
            bd = d;
            best = m;
        }
    }
    return best;
}
}  // namespace

void* VendingPick(const LocalPlayer& p, std::string& why) {
    if (!p.pawn) return nullptr;
    Rescan(false);
    if (g_machines.empty()) return nullptr;
    const float now = Now();
    const int money = Credits(p.pawn);
    if (money <= 0) return nullptr;
    const auto needs = Needs(p.pawn, false);
    if (needs.empty()) return nullptr;
    void* best = nullptr;
    float bd = kDetourRange;
    std::string bestWhy;
    void* pz = ZoneOf(p.pawn);
    for (void* m : g_machines) {
        if (!IsVendor(m)) continue;
        auto sk = g_skipUntil.find(m);
        if (sk != g_skipUntil.end() && sk->second > now) continue;
        const FVector l = Loc(m);
        const float d = Dist(l, p.location);
        if (d >= bd || fabsf(l.Z - p.location.Z) > 250.f) continue;
        // Reachable enough: same zone, or in plain view.
        const FVector eye{p.location.X, p.location.Y, p.location.Z + 50.f};
        if (ZoneOf(m) != pz && !TraceClear(p.pawn, eye, FVector{l.X, l.Y, l.Z + 30.f}, m)) continue;
        std::string w;
        for (auto& n : needs)
            if (BestRow(p.pawn, m, n, money, {}) >= 0) w += (w.empty() ? "" : ", ") + n.what;
        if (w.empty() || !Usable(m)) continue;
        bd = d;
        best = m;
        bestWhy = w;
    }
    if (best != g_goal) {
        g_goal = best;
        g_goalSince = now;
        if (best) Log("vending: detour to %s (%s) %.0f uu: %s, $%d", ObjectName(best).c_str(), Brand(best), bd, bestWhy.c_str(), money);
    } else if (best && now - g_goalSince > 45.f) {
        VendingSkip(best, 600.f, "45 s without reaching it");
        g_goal = nullptr;
        return nullptr;
    }
    why = bestWhy;
    return best;
}

void* VendingPickFar(const LocalPlayer& p, std::string& why, const std::function<float(void*)>& pathLen, float maxLen) {
    static void* goal = nullptr;
    static float goalSince = 0.f;
    if (!p.pawn) return nullptr;
    Rescan(false);
    const float now = Now();
    const int money = Credits(p.pawn);
    if (money <= 0 || g_machines.empty()) return nullptr;
    std::vector<Need> ammo;
    for (auto& n : Needs(p.pawn, false))
        if (n.gun) ammo.push_back(n);
    if (ammo.empty()) return nullptr;
    void* best = nullptr;
    float bd = maxLen;
    std::string bestWhy;
    for (void* m : g_machines) {
        if (!IsVendor(m) || !Usable(m)) continue;
        auto sk = g_skipUntil.find(m);
        if (sk != g_skipUntil.end() && sk->second > now) continue;
        if (Dist(Loc(m), p.location) >= bd) continue;  // a path is never shorter than the straight line
        std::string w;
        for (auto& n : ammo)
            if (BestRow(p.pawn, m, n, money, {}) >= 0) w += (w.empty() ? "" : ", ") + n.what;
        if (w.empty()) continue;
        const float len = pathLen(m);
        if (len < 0.f || len >= bd) continue;
        bd = len;
        best = m;
        bestWhy = w;
    }
    if (best != goal) {
        goal = best;
        goalSince = now;
        if (best) Log("vending: resupply trip to %s (%s) path %.0f uu: no gun ammo; %s, $%d", ObjectName(best).c_str(), Brand(best), bd, bestWhy.c_str(), money);
    } else if (best && now - goalSince > 300.f) {
        VendingSkip(best, 600.f, "resupply trip: 300 s without reaching it");
        goal = nullptr;
        return nullptr;
    }
    why = bestWhy;
    return best;
}

int VendingVisit(const LocalPlayer& p, void* m, const char* how) {
    if (!p.pawn || !IsVendor(m)) return 0;
    g_skipUntil[m] = Now() + 300.f;
    if (g_goal == m) g_goal = nullptr;
    int bought = 0;
    std::vector<int> failed;
    const bool test = how && strcmp(how, "!vend") == 0;
    for (int k = 0; k < kMaxPerVisit; ++k) {
        const int money = Credits(p.pawn);
        int row = -1;
        std::string what;
        for (auto& n : Needs(p.pawn, test && bought == 0)) {
            row = BestRow(p.pawn, m, n, money, failed);
            if (row >= 0) {
                what = n.what;
                break;
            }
        }
        if (row < 0) break;
        if (BuyRow(p, m, row, what.c_str())) ++bought;
        else failed.push_back(row);
    }
    Log("vending: visit %s (%s, %s): %d bought, $%d left", ObjectName(m).c_str(), Brand(m), how ? how : "?", bought, Credits(p.pawn));
    return bought;
}

void VendingSkip(void* m, float secs, const char* why) {
    if (!m) return;
    g_skipUntil[m] = Now() + secs;
    if (g_goal == m) g_goal = nullptr;
    Log("vending: skipping %s for %.0f s (%s)", ObjectName(m).c_str(), secs, why);
}

bool VendingCommand(const char* line) {
    if (strncmp(line, "vend", 4) != 0 || (line[4] && line[4] != ' ')) return false;
    const char* a = line + 4;
    while (*a == ' ') ++a;
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn) {
        Log("vending: no pawn");
        return true;
    }
    Rescan(true);
    if (strcmp(a, "list") == 0) {
        Log("vending: %s: %u machines; money $%d", g_map.c_str(), static_cast<unsigned>(g_machines.size()), Credits(p.pawn));
        for (void* m : g_machines) Log("vending:   %.0f uu  %s", Dist(Loc(m), p.location), Describe(m).c_str());
        for (auto& n : Needs(p.pawn, true)) Log("vending:   need: %s", n.what.c_str());
        return true;
    }
    void* m = NearestMachine(p.location, 1e9f);
    if (!m) {
        Log("vending: !vend: no vending machine in this level");
        return true;
    }
    Log("vending: !vend: nearest %s, %.0f uu, money $%d", Describe(m).c_str(), Dist(Loc(m), p.location), Credits(p.pawn));
    if (*a) {  // a specific item class
        Spec* data = nullptr;
        int num = 0;
        int row = -1;
        if (Specs(m, data, num))
            for (int i = 0; i < num && row < 0; ++i) {
                Spec s{};
                if (ReadSpec(data, i, s) && s.item && _stricmp(ObjectName(s.item).c_str(), a) == 0 && Offered(m, s)) row = i;
            }
        if (row < 0) Log("vending: !vend: %s is not offered at %s", a, ObjectName(m).c_str());
        else BuyRow(p, m, row, "!vend item");
        return true;
    }
    VendingVisit(p, m, "!vend");
    return true;
}
}  // namespace coop
