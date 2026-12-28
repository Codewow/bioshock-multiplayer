#pragma once
// M4 part 2: shared doors and loot containers, plus the host's loot policy.
// Message types (module range 16-31): 17 door event, 18 container lease request, 19 lease reply,
// 20 container contents, 21 lease release, 22 loot policy (host -> clients).
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace coop {
// --- called from session.cpp ----------------------------------------------------------------------
void StartWorldSync();                       // registers message handlers (once, at startup)
void UpdateWorldSync(float dt);              // game thread, every frame
bool HandleWorldSyncCommand(const char* line);  // "!" debug commands; true if handled

// --- loot policy ([Coop] LootMode=shared|personal, LootScale=1.0 in coop.ini; host decides) ----------
enum class LootMode : uint8_t { Shared = 0, Personal = 1 };
LootMode CurrentLootMode();
bool LootIsPersonal();
float CurrentLootScale();
// Host: changes the multiplier for money/ammo/consumables rolled from now on and sends it to the
// clients (e.g. a later difficulty feature can tie it to the player count). Clients: local only
// until the host's next policy message.
void SetLootScale(float scale);
// Multiplies the stack of a freshly rolled ItemStack when its item class is money, ammo or a
// consumable (never plasmids, tonics, keys, quest items, diaries, ADAM). Returns true if changed.
bool ScaleLootStack(void* itemStack);
// Game thread. A Pickup's ItemStack (rolled now if it was not, scaled once like its own use does), or nullptr.
void* PickupStackForSync(void* pickup);

// --- internal helpers shared by doors.cpp / containers.cpp -----------------------------------------
void StartDoors();
void UpdateDoors(float dt);
bool HandleDoorCommand(const char* line);
// Game thread. Live ShockDoor actors of the current level (the door module's own list, rescanned
// if the map changed or none are known yet). Used by the PvP arena to unlock doors.
std::vector<void*> LevelDoors();
void StartContainers();
void UpdateContainers(float dt);
bool HandleContainerCommand(const char* line);
void OnLootPolicyChanged();
void ContainersTestNoMaterial(bool on);  // test: replay corpse opens with Material None  // containers.cpp: drops leases when switching to personal

// Every live object whose class is (or derives from) className, read from GObjects. Class checks
// are cached per UClass, so a full scan is cheap enough for occasional use (not every frame).
std::vector<void*> ScanObjectsOfClass(const char* className, size_t max = 100000);
// True if `cls` (a UClass*) is className or derives from it.
bool ClassIsChildOf(const void* cls, const char* className);
// SEH-guarded memory access.
bool SafeReadU32(const void* addr, uint32_t& out);
bool SafeWriteU32(void* addr, uint32_t v);
void* ReadPtr(const void* base, size_t offset);
// Actor.Location (0x1D8), guarded.
bool ReadActorLocation(const void* actor, float out[3]);
// Cached path -> object lookup (validated on reuse); cleared on map change.
void* ResolvePath(const std::string& path);
void ClearPathCache();

// Tiny serializer for module message payloads.
struct ByteWriter {
    std::vector<uint8_t> b;
    void u8(uint8_t v) { b.push_back(v); }
    void i32(int32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); }
    void f32(float v) { int32_t x; memcpy(&x, &v, 4); i32(x); }
    void str(const std::string& s) {
        const size_t n = s.size() > 255 ? 255 : s.size();
        u8(static_cast<uint8_t>(n));
        b.insert(b.end(), s.begin(), s.begin() + n);
    }
};
struct ByteReader {
    const uint8_t* p;
    size_t n, i = 0;
    bool ok = true;
    ByteReader(const uint8_t* d, size_t len) : p(d), n(len) {}
    uint8_t u8() { if (i + 1 > n) { ok = false; return 0; } return p[i++]; }
    int32_t i32() {
        if (i + 4 > n) { ok = false; return 0; }
        uint32_t v = p[i] | (p[i + 1] << 8) | (p[i + 2] << 16) | (static_cast<uint32_t>(p[i + 3]) << 24);
        i += 4;
        return static_cast<int32_t>(v);
    }
    float f32() { int32_t x = i32(); float f; memcpy(&f, &x, 4); return f; }
    std::string str() {
        size_t len = u8();
        if (i + len > n) { ok = false; return {}; }
        std::string s(reinterpret_cast<const char*>(p + i), len);
        i += len;
        return s;
    }
};

constexpr uint8_t kMsgDoorEvent = 17;
constexpr uint8_t kMsgLeaseRequest = 18;
constexpr uint8_t kMsgLeaseReply = 19;
constexpr uint8_t kMsgContainerState = 20;
constexpr uint8_t kMsgLeaseRelease = 21;
constexpr uint8_t kMsgLootPolicy = 22;
}  // namespace coop
