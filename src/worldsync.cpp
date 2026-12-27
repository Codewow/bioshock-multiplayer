// M4 part 2 glue: loot policy (host setting sent to clients), shared helpers for doors.cpp and
// containers.cpp, and the per-frame / debug-command dispatch called from session.cpp.
#include "worldsync.h"

#include <windows.h>
#include <cmath>
#include <cstdlib>
#include <map>
#include <set>

#include "engine.h"
#include "log.h"
#include "perf.h"
#include "net.h"
#include "sigscan.h"

namespace coop {
namespace {
// Same signature as engine.cpp (GObjects TArray: Data at +0, Num at +4).
constexpr char kSigGObjects[] = "A1 ?? ?? ?? ?? 8B CF 89 3C B0 8B C6 99 89 47 04 89 57 08 E8 ?? ?? ?? ?? 8B 4D F4";
constexpr uintptr_t kObjClass = 0x30;
constexpr uintptr_t kStructSuper = 0x40;
constexpr uintptr_t kActLocation = 0x1D8;
constexpr uintptr_t kStackItemClass = 0x50;  // ItemStack.ItemClass (confirmed, re/m4_world_objects.md)
constexpr uintptr_t kStackSize = 0x54;       // ItemStack.StackSize (confirmed)

uintptr_t g_gobjects = 0;
bool g_gobjectsTried = false;

LootMode g_mode = LootMode::Shared;
float g_scale = 1.f;
bool g_policyFromHost = false;
std::set<uint8_t> g_policySentTo;  // host: clients that already got the policy
std::map<std::string, void*> g_pathCache;

std::wstring IniPath() {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring p(exe);
    return p.substr(0, p.find_last_of(L"\\/")) + L"\\coop.ini";
}

void LoadLootConfig() {
    const std::wstring ini = IniPath();
    wchar_t buf[64];
    GetPrivateProfileStringW(L"Coop", L"LootMode", L"shared", buf, 64, ini.c_str());
    g_mode = _wcsicmp(buf, L"personal") == 0 ? LootMode::Personal : LootMode::Shared;
    GetPrivateProfileStringW(L"Coop", L"LootScale", L"1.0", buf, 64, ini.c_str());
    float s = static_cast<float>(_wtof(buf));
    g_scale = (s > 0.01f && s < 100.f) ? s : 1.f;
    Log("loot: config LootMode=%s LootScale=%.2f", g_mode == LootMode::Personal ? "personal" : "shared", g_scale);
}

void SendPolicy(uint8_t to) {
    ByteWriter w;
    w.u8(static_cast<uint8_t>(g_mode));
    w.f32(g_scale);
    SendMsg(kMsgLootPolicy, w.b.data(), w.b.size(), to);
}

void OnLootPolicy(uint8_t from, const uint8_t* p, size_t n) {
    if (IsHost() || from != 0) return;  // only the host decides
    ByteReader r(p, n);
    uint8_t mode = r.u8();
    float scale = r.f32();
    if (!r.ok || mode > 1 || !(scale > 0.01f && scale < 100.f)) return;
    const LootMode old = g_mode;
    g_mode = static_cast<LootMode>(mode);
    g_scale = scale;
    g_policyFromHost = true;
    Log("loot: host policy LootMode=%s LootScale=%.2f", mode ? "personal" : "shared", scale);
    if (old != g_mode) OnLootPolicyChanged();
}

// Host: send the policy to every client once (new joiners included).
void UpdatePolicyBroadcast() {
    // Net mode can change at runtime (menu): when this copy starts hosting, its own coop.ini
    // decides again and every client gets the policy afresh.
    static bool wasHosting = false;
    const bool hosting = IsHost() && IsNetActive();
    if (hosting != wasHosting) {
        wasHosting = hosting;
        g_policySentTo.clear();
        if (hosting) {
            const LootMode old = g_mode;
            LoadLootConfig();
            g_policyFromHost = false;
            if (old != g_mode) OnLootPolicyChanged();
        }
    }
    if (!hosting) return;
    auto remotes = RemotePlayers();
    std::set<uint8_t> present;
    for (auto& r : remotes) present.insert(r.id);
    for (uint8_t id : present) {
        if (g_policySentTo.insert(id).second) {
            SendPolicy(id);
            Log("loot: sent policy to player %u", id);
        }
    }
    // Forget players that left so a rejoin gets the policy again.
    for (auto it = g_policySentTo.begin(); it != g_policySentTo.end();) {
        if (!present.count(*it)) it = g_policySentTo.erase(it);
        else ++it;
    }
}

bool ParseFloatArg(const char* s, float& out) {
    char* end = nullptr;
    out = strtof(s, &end);
    return end != s;
}
}  // namespace

// ---- helpers ---------------------------------------------------------------------------------------
bool SafeReadU32(const void* addr, uint32_t& out) {
    if (reinterpret_cast<uintptr_t>(addr) < 0x10000) return false;
    __try {
        out = *reinterpret_cast<const volatile uint32_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeWriteU32(void* addr, uint32_t v) {
    if (reinterpret_cast<uintptr_t>(addr) < 0x10000) return false;
    __try {
        *reinterpret_cast<volatile uint32_t*>(addr) = v;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void* ReadPtr(const void* base, size_t offset) {
    uint32_t v = 0;
    if (!base || !SafeReadU32(reinterpret_cast<const uint8_t*>(base) + offset, v)) return nullptr;
    return reinterpret_cast<void*>(static_cast<uintptr_t>(v));
}

bool ReadActorLocation(const void* actor, float out[3]) {
    if (!actor) return false;
    const uint8_t* a = reinterpret_cast<const uint8_t*>(actor) + kActLocation;
    uint32_t v[3];
    for (int i = 0; i < 3; ++i)
        if (!SafeReadU32(a + 4 * i, v[i])) return false;
    memcpy(out, v, sizeof(v));
    return true;
}

bool ClassIsChildOf(const void* cls, const char* className) {
    for (int depth = 0; cls && depth < 40; ++depth) {
        if (ObjectName(cls) == className) return true;
        cls = ReadPtr(cls, kStructSuper);
    }
    return false;
}

std::vector<void*> ScanObjectsOfClass(const char* className, size_t max) {
    std::vector<void*> out;
    if (!g_gobjectsTried) {
        g_gobjectsTried = true;
        g_gobjects = ResolveAbs32(kSigGObjects, 1);
        Log("worldsync: GObjects at %p", reinterpret_cast<void*>(g_gobjects));
    }
    if (!g_gobjects) return out;
    void* data = ReadPtr(reinterpret_cast<void*>(g_gobjects), 0);
    uint32_t num = 0;
    if (!data || !SafeReadU32(reinterpret_cast<void*>(g_gobjects + 4), num) || num > 4000000) return out;
    // Audit 2026-12-27: its own GObjects walk with an ordered-map lookup per object (doors, story, containers: 5-10 ms a
    // call). FindObjectsOfClass (FName class match, object snapshot) gives a superset in the same order; the exact
    // class-name test below keeps the answer as before. The answers per class are kept for this call only (the old
    // cache kept them forever, wrong once a class object's address was reused on a level change).
    std::map<uintptr_t, bool> cache;
    for (void* obj : FindObjectsOfClass(className, "", 4000000)) {
        if (out.size() >= max) break;
        void* cls = ReadPtr(obj, kObjClass);
        if (!cls) continue;
        auto it = cache.find(reinterpret_cast<uintptr_t>(cls));
        bool match;
        if (it == cache.end()) {
            match = ClassIsChildOf(cls, className);
            cache[reinterpret_cast<uintptr_t>(cls)] = match;
        } else {
            match = it->second;
        }
        if (match) out.push_back(obj);
    }
    return out;
}

void* ResolvePath(const std::string& path) {
    auto it = g_pathCache.find(path);
    if (it != g_pathCache.end()) {
        if (it->second && ObjectPath(it->second) == path) return it->second;
        g_pathCache.erase(it);
    }
    void* obj = FindObjectByPath(path);
    if (obj) g_pathCache[path] = obj;
    return obj;
}

void ClearPathCache() { g_pathCache.clear(); }

// ---- loot policy -----------------------------------------------------------------------------------
LootMode CurrentLootMode() { return g_mode; }
bool LootIsPersonal() { return g_mode == LootMode::Personal; }
float CurrentLootScale() { return g_scale; }

void SetLootScale(float scale) {
    if (!(scale > 0.01f && scale < 100.f)) return;
    g_scale = scale;
    Log("loot: LootScale set to %.2f", scale);
    if (IsHost() && IsNetActive()) SendPolicy(kToAll);
}

bool ScaleLootStack(void* stack) {
    if (!stack || fabsf(g_scale - 1.f) < 0.001f) return false;
    if (!IsA(stack, "ItemStack")) return false;
    void* itemCls = ReadPtr(stack, kStackItemClass);
    uint32_t size = 0;
    uint8_t* sizeAddr = reinterpret_cast<uint8_t*>(stack) + kStackSize;
    if (!itemCls || !SafeReadU32(sizeAddr, size) || static_cast<int32_t>(size) <= 0 || size > 100000) return false;
    // Money, ammo and consumables only. Plasmids/tonics (Freebie), ADAM, keys (QuestItem), diaries,
    // weapon mods, upgrades and portable machines stay as they are.
    if (ClassIsChildOf(itemCls, "PortableMachine")) return false;
    bool scalable = false;
    for (const char* c : {"Credits", "Ammunition", "UsableItem", "Consumable", "CraftingComponent", "Battery", "AutoHack"}) {
        if (ClassIsChildOf(itemCls, c)) {
            scalable = true;
            break;
        }
    }
    if (!scalable) return false;
    int32_t n = static_cast<int32_t>(floorf(static_cast<float>(size) * g_scale + 0.5f));
    if (n < 1) n = 1;
    if (n == static_cast<int32_t>(size)) return false;
    SafeWriteU32(sizeAddr, static_cast<uint32_t>(n));
    Log("loot: scaled %s x%u -> x%d", ObjectName(itemCls).c_str(), size, n);
    return true;
}

// ---- session entry points --------------------------------------------------------------------------
void StartWorldSync() {
    LoadLootConfig();
    RegisterMsgHandler(kMsgLootPolicy, &OnLootPolicy);
    StartDoors();
    StartContainers();
}

void UpdateWorldSync(float dt) {
    static std::string lastMap;
    std::string map = CurrentMapName();
    static uintptr_t lastLevel = 0;  // a same-map reload frees the cached objects too (stale volume -> bad call)
    if (LevelSwapped(lastLevel) | (map != lastMap)) {
        lastMap = map;
        ClearPathCache();
    }
    UpdatePolicyBroadcast();
    { PERF_SCOPE("doors"); UpdateDoors(dt); }
    { PERF_SCOPE("containers"); UpdateContainers(dt); }
}

bool HandleWorldSyncCommand(const char* line) {
    if (strcmp(line, "loot") == 0) {
        Log("loot: mode=%s scale=%.2f (%s)", LootIsPersonal() ? "personal" : "shared", g_scale,
            IsHost() ? "host setting" : (g_policyFromHost ? "from host" : "local ini, host not heard yet"));
        return true;
    }
    if (strncmp(line, "lootscale ", 10) == 0) {
        float s = 1.f;
        if (ParseFloatArg(line + 10, s)) SetLootScale(s);
        return true;
    }
    if (strncmp(line, "lootmode ", 9) == 0) {
        if (!IsHost()) {
            Log("loot: only the host can change the loot mode");
            return true;
        }
        const LootMode old = g_mode;
        g_mode = _stricmp(line + 9, "personal") == 0 ? LootMode::Personal : LootMode::Shared;
        Log("loot: LootMode set to %s", LootIsPersonal() ? "personal" : "shared");
        if (IsNetActive()) SendPolicy(kToAll);
        if (old != g_mode) OnLootPolicyChanged();
        return true;
    }
    return HandleDoorCommand(line) || HandleContainerCommand(line);
}
}  // namespace coop
