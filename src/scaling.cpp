// Difficulty scaling by the number of connected players (n = players incl. the host; a Server=1
// copy does not count itself). Host-controlled: coop.ini [Scaling] on the host decides, and the
// host sends its parameters + n to every client (message 128, reliable; on change, to new peers,
// and every 10 s). Until a client has heard the host, nothing is scaled there.
//
// Multipliers (all configurable, defaults in brackets):
//   health  = min(1 + HealthPerPlayer[0.35]*(n-1), <category cap>)
//             caps: SplicerHealthCap[3.0] BigDaddyHealthCap[2.5] SecurityHealthCap[2.0] BossHealthCap[2.0]
//   damage  = min(1 + DamagePerPlayer[0.15]*(n-1), DamageCap[2.0])  enemy -> player only
//             environmental: 1 + EnvDamagePerPlayer[0]*(n-1); player -> player (PvP, own grenades): never
//   spawns  = min(1 + SpawnPerPlayer[0.25]*(n-1), SpawnCap[2.0]), + at most SpawnMaxExtraPerZone[3]
//             per spawn zone, nothing extra while SpawnHardCapAlive[30] enemies are alive
//   loot    = min(1 + LootPerPlayer[0.25]*(n-1), LootCap[3.0]) * configured [Coop] LootScale
//             (only with LootWithPlayers[1]=1)
//
// 1. Enemy health. Every 0.5 s the level's PawnList is scanned. Hostile ShockAI pawns (not puppets,
//    not Little Sisters, decoys, scouts, swarms or scripted AIs) are classed by superclass:
//    Atlas = boss, Protector = Big Daddy, SecurityElement = turret/bot/camera, Aggressor = Splicer.
//    MaxHealth (ShockPawn, real +0x774 [C: GetMaxHealth native 0x242840 = fld [ecx+0x774]]) and
//    Health (Pawn +0x57C) are written via reflection offsets: MaxHealth = base*m and Health keeps
//    its ratio. When the multiplier changes (players join/leave) the pawn is re-scaled from its
//    recorded base. If something else rewrites MaxHealth (UpdateMaxHealth), the new value becomes
//    the base. Dead pawns are skipped.
// 2. Enemy damage to players. ai.cpp's AShockPawn::TakeDamage detour (0x246890) multiplies the
//    DamageAttenuation argument by PlayerDamageScale(). [C] In 0x246890 DamageAttenuation
//    ([ebp+0x28]) is a linear factor of the per-stimulus amount passed to vslot +0x444 (multiplier
//    = bone factor * crit factor * attenuation * damager factor, 0x246c4d..0x246c80), so scaling it
//    scales every stimulus of the hit and nothing else. Scaled hits: enemy hits on the local
//    player, and (host) hits forwarded to a remote player (ai.cpp OnPuppetHit), whose client
//    applies them through the trampoline without scaling again.
// 3. Spawns. [C] USpawningManager's per-zone repopulation tick (0x341735..) calls 0x3418b0, which
//    picks Min + rand()%(Max-Min+1) from SpawnZoneInfo.DesiredAggressorCount (IntegerRange, +0x48)
//    and spawns from the zone's spawners until that many aggressors are alive. The host raises
//    Min/Max of every zone of Level.SpawningManager.SpawningZones (originals are kept and restored).
//    Only Splicer counts are touched (Big Daddy counts are tied to Little Sisters). Initial placed
//    enemies and scripted ActionSpawnAI encounters are not multiplied. Extra spawns run ONLY on the
//    host and ONLY while enemy replication is active: with local authority each machine runs its
//    own enemies, and extra host spawns would not exist on clients.
// 4. Loot: host calls worldsync SetLootScale(base * loot multiplier); the loot policy message
//    carries it to clients. A manual !lootscale X becomes the new base.
//
// Replication switch: ScalingAppliesLocally() (scaling.h). While false (replication active),
// clients scale nothing themselves.
#include "scaling.h"
#include "pvpmodes.h"
#include "hud.h"

#include <windows.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <imgui.h>

#include "config.h"
#include "engine.h"
#include "log.h"
#include "net.h"
#include "overlay.h"
#include "puppets.h"
#include "worldsync.h"

namespace coop {
namespace {
constexpr uint8_t kMsgScaleParams = 128;  // host -> clients: parameters + player count
constexpr uint8_t kWire = 1;
constexpr uintptr_t kActLevel = 0xF8;
constexpr uintptr_t kObjClass = 0x30;
constexpr uintptr_t kZoneDesiredAggressorsFallback = 0x48;  // SpawnZoneInfo (non-actor: exact) [C]

enum Cat : int { kCatNone = 0, kCatSplicer, kCatBigDaddy, kCatSecurity, kCatBoss, kCatCount };
const char* const kCatName[kCatCount] = {"none", "splicer", "bigdaddy", "security", "boss"};

struct Params {
    bool enabled = true;
    bool lootWithPlayers = true;
    float healthK = 0.f;  // user 2026-12-21: scale enemy numbers only, not health or damage (HealthPerPlayer re-enables)
    float healthCap[kCatCount] = {1.f, 3.0f, 2.5f, 2.0f, 2.0f};
    float damageK = 0.f, damageCap = 2.0f, envK = 0.f;  // likewise (DamagePerPlayer re-enables)
    float spawnK = 0.25f, spawnCap = 2.0f;
    int spawnMaxExtraPerZone = 3, spawnHardCapAlive = 30;
    float spawnStressRepop = 0.f;  // TEST ONLY (SpawnStressRepopSec): zone AggressorRepopulationTimeDelta -> (N, 2N) s
    float spawnStress = 0.f;  // TEST ONLY (SpawnStressMult): fixed spawn multiplier, no 2x / per-zone limits
    float lootK = 0.25f, lootCap = 3.0f;
};

// --- state (game thread unless noted) ------------------------------------------------------------
Params g_cfg;              // host: from coop.ini (+ !scale on/off)
Params g_host;             // client: last received from the host
bool g_haveHost = false;   // client: host parameters received
int g_hostN = 1;           // client: host's player count
int g_simN = 0;            // !scale players N (0 = real count)
bool g_replication = false;
std::string g_map;
float g_healthTimer = 0.f, g_spawnTimer = 0.f, g_sendTimer = 0.f;
uint32_t g_lastSentHash = 0;
uint32_t g_lastPeers = 0xFFFFFFFF;
// loot (host)
float g_lootBase = -1.f, g_lootLastSet = -1.f;

struct Scaled {
    uintptr_t cls;
    float base;  // unscaled MaxHealth
    float mult;  // multiplier currently applied
};
std::map<void*, Scaled> g_scaled;
std::map<uintptr_t, int> g_catCache;  // UClass* -> Cat
struct ZoneOrig {
    int32_t min, max;        // original DesiredAggressorCount
    int32_t wroteMin, wroteMax;
};
std::map<void*, ZoneOrig> g_zones;
void* g_zoneMgr = nullptr;

struct Stats {
    unsigned scaledPawns = 0, rescales = 0, damageScaled = 0, zonesScaled = 0;
} g_stats;

// Overlay snapshot (render thread reads under lock).
std::mutex g_uiLock;
struct Ui {
    bool show = false, enabled = false, local = true, spawnsActive = false, fromHost = false;
    int n = 1;
    float health[kCatCount] = {};
    float damage = 1.f, env = 1.f, spawn = 1.f, loot = 1.f;
    unsigned pawns = 0, zones = 0;
} g_ui;

// --- helpers -------------------------------------------------------------------------------------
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
uintptr_t P(uintptr_t a) {
    uintptr_t v = 0;
    return Rd(a, v) ? v : 0;
}

float IniF(const wchar_t* key, float def, float lo, float hi) {
    wchar_t buf[64], d[32];
    swprintf_s(d, L"%g", def);
    GetPrivateProfileStringW(L"Scaling", key, d, buf, 64, ConfigPath().c_str());
    const float v = static_cast<float>(_wtof(buf));
    return (v >= lo && v <= hi) ? v : def;
}
int IniI(const wchar_t* key, int def, int lo, int hi) {
    const int v = static_cast<int>(GetPrivateProfileIntW(L"Scaling", key, def, ConfigPath().c_str()));
    return (v >= lo && v <= hi) ? v : def;
}

void LoadScalingConfig() {
    Params p;
    p.enabled = IniI(L"Enabled", 1, 0, 1) != 0;
    p.lootWithPlayers = IniI(L"LootWithPlayers", 1, 0, 1) != 0;
    p.healthK = IniF(L"HealthPerPlayer", p.healthK, 0.f, 5.f);
    p.healthCap[kCatSplicer] = IniF(L"SplicerHealthCap", p.healthCap[kCatSplicer], 1.f, 10.f);
    p.healthCap[kCatBigDaddy] = IniF(L"BigDaddyHealthCap", p.healthCap[kCatBigDaddy], 1.f, 10.f);
    p.healthCap[kCatSecurity] = IniF(L"SecurityHealthCap", p.healthCap[kCatSecurity], 1.f, 10.f);
    p.healthCap[kCatBoss] = IniF(L"BossHealthCap", p.healthCap[kCatBoss], 1.f, 10.f);
    p.damageK = IniF(L"DamagePerPlayer", p.damageK, 0.f, 5.f);
    p.damageCap = IniF(L"DamageCap", p.damageCap, 1.f, 10.f);
    p.envK = IniF(L"EnvDamagePerPlayer", p.envK, 0.f, 5.f);
    p.spawnK = IniF(L"SpawnPerPlayer", p.spawnK, 0.f, 5.f);
    p.spawnCap = IniF(L"SpawnCap", p.spawnCap, 1.f, 2.f);  // hard limit 2x
    p.spawnMaxExtraPerZone = IniI(L"SpawnMaxExtraPerZone", p.spawnMaxExtraPerZone, 0, 8);
    p.spawnHardCapAlive = IniI(L"SpawnHardCapAlive", p.spawnHardCapAlive, 1, 60);
    // Shift 21 stress test of SpawnHardCapAlive: 0 (default) = off. Host only (only the host spawns extras).
    p.spawnStress = IniF(L"SpawnStressMult", 0.f, 0.f, 8.f);
    p.spawnStressRepop = p.spawnStress > 0.f ? IniF(L"SpawnStressRepopSec", 0.f, 0.f, 60.f) : 0.f;
    if (p.spawnStressRepop > 0.f) Log("scale: STRESS TEST SpawnStressRepopSec=%.1f: zone repopulation every %.0f-%.0f s (game: 30-60)", p.spawnStressRepop, p.spawnStressRepop, 2.f * p.spawnStressRepop);
    if (p.spawnStress > 0.f) Log("scale: STRESS TEST SpawnStressMult=%.1f: zone counts x%.1f regardless of players, no 2x/per-zone limits (alive cap still applies)", p.spawnStress, p.spawnStress);
    p.lootK = IniF(L"LootPerPlayer", p.lootK, 0.f, 5.f);
    p.lootCap = IniF(L"LootCap", p.lootCap, 1.f, 10.f);
    g_cfg = p;
    Log("scale: config Enabled=%d health +%.2f/player (caps splicer %.1f, bigdaddy %.1f, security %.1f, boss %.1f), "
        "damage +%.2f/player (cap %.1f, env +%.2f), spawns +%.2f/player (cap %.1f, +%d/zone, alive cap %d), "
        "loot +%.2f/player (cap %.1f, LootWithPlayers=%d)",
        p.enabled, p.healthK, p.healthCap[1], p.healthCap[2], p.healthCap[3], p.healthCap[4], p.damageK, p.damageCap,
        p.envK, p.spawnK, p.spawnCap, p.spawnMaxExtraPerZone, p.spawnHardCapAlive, p.lootK, p.lootCap,
        p.lootWithPlayers);
}

// The parameters in force on this machine (host: own; client: the host's, once received).
const Params* Active() {
    if (IsHost()) return &g_cfg;
    return g_haveHost ? &g_host : nullptr;
}
int RealPlayerCount() {
    if (!IsHost()) return g_hostN;
    int n = 1;
    if (IsNetActive()) n += static_cast<int>(GetNetStatus().peers);
    if (Cfg().server) n -= 1;  // a server copy is not a player
    return n < 1 ? 1 : n;
}
int PlayerCount() {
    if (g_simN > 0) return g_simN;
    return RealPlayerCount();
}
float Curve(float k, float cap) {
    const int n = PlayerCount();
    float m = 1.f + k * static_cast<float>(n - 1);
    if (m > cap) m = cap;
    return m < 0.1f ? 0.1f : m;
}
bool On() {
    const Params* p = Active();
    return p && p->enabled;
}
// Health/damage scaling runs on this machine (host always; clients only until replication).
bool RunsHere() { return IsHost() || ScalingAppliesLocally(); }

float HealthMult(int cat) {
    const Params* p = Active();
    if (!p || !p->enabled || cat <= kCatNone || cat >= kCatCount) return 1.f;
    return Curve(p->healthK, p->healthCap[cat]);
}
float DamageMult() {
    const Params* p = Active();
    return (p && p->enabled) ? Curve(p->damageK, p->damageCap) : 1.f;
}
float EnvMult() {
    const Params* p = Active();
    return (p && p->enabled) ? Curve(p->envK, 10.f) : 1.f;
}
float SpawnMult() {
    const Params* p = Active();
    if (p && p->enabled && IsHost() && g_cfg.spawnStress > 0.f) return g_cfg.spawnStress;  // stress test only
    return (p && p->enabled) ? Curve(p->spawnK, p->spawnCap > 2.f ? 2.f : p->spawnCap) : 1.f;
}
float LootMult() {
    const Params* p = Active();
    return (p && p->enabled && p->lootWithPlayers) ? Curve(p->lootK, p->lootCap) : 1.f;
}
bool SpawnsActive() { return On() && IsHost() && g_replication; }

int CategoryOf(const void* pawn) {
    const uintptr_t cls = P(U(pawn) + kObjClass);
    if (!cls) return kCatNone;
    auto it = g_catCache.find(cls);
    if (it != g_catCache.end()) return it->second;
    const void* c = reinterpret_cast<const void*>(cls);
    int cat = kCatNone;
    if (!ClassIsChildOf(c, "ShockAI")) cat = kCatNone;
    else if (ClassIsChildOf(c, "Atlas")) cat = kCatBoss;
    else if (ClassIsChildOf(c, "Protector")) cat = kCatBigDaddy;
    else if (ClassIsChildOf(c, "SecurityElement")) cat = kCatSecurity;
    else if (ClassIsChildOf(c, "Aggressor")) cat = kCatSplicer;
    g_catCache[cls] = cat;
    return cat;
}

bool Deleted(void* a) {
    const int off = FindPropertyOffset(a, "bDeleteMe");  // Actor, bit 0x200
    uint32_t v = 0;
    return off >= 0 && Rd(U(a) + off, v) && (v & 0x200);
}

std::vector<void*> LevelPawns(void* localPawn) {
    std::vector<void*> out;
    void* level = localPawn ? reinterpret_cast<void*>(P(U(localPawn) + kActLevel)) : nullptr;
    const int off = level ? FindPropertyOffset(level, "PawnList") : -1;
    if (off < 0) return out;
    const uintptr_t data = P(U(level) + off);
    int32_t num = 0;
    if (!data || !Rd(U(level) + off + 4, num) || num <= 0 || num > 4096) return out;
    for (int32_t i = 0; i < num; ++i)
        if (uintptr_t p = P(data + i * 4)) out.push_back(reinterpret_cast<void*>(p));
    return out;
}

// --- 1. enemy health -----------------------------------------------------------------------------
unsigned g_aliveHostile = 0;

// The class default object (UClass::Defaults data, a full object image whose Class field is the class).
// Its offset in UClass is found once by probing for a pointer whose target names the class at +0x30.
uintptr_t ClassDefaults(uintptr_t cls) {
    static int off = -1;
    if (!cls) return 0;
    if (off >= 0) {
        const uintptr_t d = P(cls + off);
        return d && P(d + kObjClass) == cls ? d : 0;
    }
    for (int o = 0x34; o < 0x600; o += 4) {
        const uintptr_t d = P(cls + o);
        if (d && d != cls && P(d + kObjClass) == cls) {
            off = o;
            Log("scale: class defaults at UClass+%#x", o);
            return d;
        }
    }
    return 0;
}
// 16:58 5-Hephaestus: SpawnedBouncerElite0 had 33,506 hp = 4,100 x 1.35^6. The scaled MaxHealth went into
// every save, and each load scaled it again. Saves now hold the base (ScalingBeforeSave); a pawn first
// seen with MaxHealth = class default x m^k (k >= 1, the multiplier now in use) is put back on the default.
float Rebase(uintptr_t cls, int offM, float mx, float m) {
    const uintptr_t d = ClassDefaults(cls);
    float def = 0.f;
    if (!d || !Rd(d + offM, def) || !(def > 0.f) || def > 1e7f || mx < def * 1.2f || m <= 1.01f) return 0.f;
    float f = m;
    for (int k = 1; k <= 16; ++k, f *= m)
        if (fabsf(mx / def - f) < 0.01f * f) return def;
    return 0.f;
}

void UpdateHealth(void* localPawn) {
    // Horde: no health scaling (LAN request: waves grow in numbers instead).
    const bool apply = On() && RunsHere() && !PvpModesHordeActive();
    std::map<void*, Scaled> seen;
    g_aliveHostile = 0;
    for (void* p : LevelPawns(localPawn)) {
        if (p == localPawn || PuppetOwnerOf(p) >= 0 || PvpModesIsBot(p)) continue;  // bots: fixed match health
        const int cat = CategoryOf(p);
        if (cat == kCatNone || Deleted(p)) continue;
        const int offH = FindPropertyOffset(p, "Health");
        const int offM = FindPropertyOffset(p, "MaxHealth");
        float h = 0.f, mx = 0.f;
        if (offH < 0 || offM < 0 || !Rd(U(p) + offH, h) || !Rd(U(p) + offM, mx)) continue;
        if (h <= 0.f) continue;  // dead: leave alone
        ++g_aliveHostile;
        if (!(mx > 0.f) || mx > 1e7f) continue;
        const uintptr_t cls = P(U(p) + kObjClass);
        auto it = g_scaled.find(p);
        Scaled e{cls, mx, 1.f};
        const float want = apply ? HealthMult(cat) : 1.f;
        if (it != g_scaled.end() && it->second.cls == cls) {
            e = it->second;
            const float expect = e.base * e.mult;
            if (fabsf(mx - expect) > 0.01f * (expect > 1.f ? expect : 1.f)) e = Scaled{cls, mx, 1.f};  // rebaselined
        } else if (const float def = apply ? Rebase(cls, offM, mx, want) : 0.f) {
            // Only where scaling runs (the host). Shift 9: on the guest, replicas carry the host's scaled
            // MaxHealth; the rebase put them back every tick and the host's next update scaled them again
            // (16,748 log lines in one guest log, replica health 1251 -> 927).
            const float nh = (std::max)(1.f, h * def / mx);
            if (Wr(U(p) + offM, def) && Wr(U(p) + offH, nh)) {
                Log("scale: %s MaxHealth %.0f is its class default %.0f scaled again by saves: back to %.0f (health %.0f -> %.0f)",
                    ObjectName(p).c_str(), mx, def, def, h, nh);
                mx = def;
                h = nh;
                e = Scaled{cls, def, 1.f};
            }
        }
        if (fabsf(want - e.mult) > 0.001f) {
            const float curMax = e.base * e.mult;
            const float newMax = e.base * want;
            float newH = h / curMax * newMax;
            if (newH > newMax) newH = newMax;
            if (newH < 1.f) newH = h < 1.f ? h : 1.f;
            if (Wr(U(p) + offM, newMax) && Wr(U(p) + offH, newH)) {
                if (e.mult == 1.f) ++g_stats.scaledPawns;
                else ++g_stats.rescales;
                e.mult = want;
            }
        }
        if (e.mult != 1.f) seen[p] = e;
    }
    g_scaled.swap(seen);
}

// Before the game saves: put every scaled pawn back on its base MaxHealth (health keeps its ratio), so a
// load does not scale an already scaled value again. UpdateHealth scales them again on the next pass.
void ScalingBeforeSaveImpl() {
    int n = 0;
    for (auto& kv : g_scaled) {
        Scaled& e = kv.second;
        if (e.mult == 1.f || Deleted(kv.first) || P(U(kv.first) + kObjClass) != e.cls) continue;
        const int offH = FindPropertyOffset(kv.first, "Health");
        const int offM = FindPropertyOffset(kv.first, "MaxHealth");
        float h = 0.f;
        if (offH < 0 || offM < 0 || !Rd(U(kv.first) + offH, h) || h <= 0.f) continue;
        const float nh = (std::max)(1.f, h / e.mult);
        if (Wr(U(kv.first) + offM, e.base) && Wr(U(kv.first) + offH, nh)) {
            e.mult = 1.f;
            ++n;
        }
    }
    if (n) Log("scale: save: %d scaled pawn(s) back on their base health for the save", n);
}

// --- 3. spawns (host) ----------------------------------------------------------------------------
void* SpawningManager(void* localPawn) {
    void* level = localPawn ? reinterpret_cast<void*>(P(U(localPawn) + kActLevel)) : nullptr;
    const int off = level ? FindPropertyOffset(level, "SpawningManager") : -1;
    void* mgr = off >= 0 ? reinterpret_cast<void*>(P(U(level) + off)) : nullptr;
    return (mgr && IsA(mgr, "SpawningManager")) ? mgr : nullptr;
}
std::vector<void*> SpawnZones(void* mgr) {
    std::vector<void*> out;
    const int off = mgr ? FindPropertyOffset(mgr, "SpawningZones") : -1;
    if (off < 0) return out;
    const uintptr_t data = P(U(mgr) + off);
    int32_t num = 0;
    if (!data || !Rd(U(mgr) + off + 4, num) || num <= 0 || num > 512) return out;
    for (int32_t i = 0; i < num; ++i) {
        void* z = reinterpret_cast<void*>(P(data + i * 4));
        if (z && IsA(z, "SpawnZoneInfo")) out.push_back(z);
    }
    return out;
}
int ZoneOffset(void* zone) {
    const int off = FindPropertyOffset(zone, "DesiredAggressorCount");
    return off >= 0 ? off : static_cast<int>(kZoneDesiredAggressorsFallback);
}
void RestoreZones() {
    for (auto& [z, o] : g_zones) {
        const uintptr_t a = U(z) + ZoneOffset(z);
        int32_t mn = 0, mx = 0;
        // Only put back what we wrote (the object may be gone or reused).
        if (Rd(a, mn) && Rd(a + 4, mx) && mn == o.wroteMin && mx == o.wroteMax) {
            Wr(a, o.min);
            Wr(a + 4, o.max);
        }
    }
    if (!g_zones.empty()) Log("scale: spawn zones restored (%u)", static_cast<unsigned>(g_zones.size()));
    g_zones.clear();
    g_stats.zonesScaled = 0;
}
void UpdateSpawns(void* localPawn) {
    if (!SpawnsActive()) {
        if (!g_zones.empty()) RestoreZones();
        return;
    }
    void* mgr = SpawningManager(localPawn);
    if (mgr != g_zoneMgr) {
        g_zones.clear();  // new level: the old zone objects are gone
        g_zoneMgr = mgr;
    }
    if (!mgr) return;
    const Params* p = Active();
    float m = SpawnMult();
    if (g_aliveHostile >= static_cast<unsigned>(p->spawnHardCapAlive)) m = 1.f;  // performance cap
    unsigned scaled = 0;
    for (void* z : SpawnZones(mgr)) {
        const uintptr_t a = U(z) + ZoneOffset(z);
        int32_t mn = 0, mx = 0;
        if (!Rd(a, mn) || !Rd(a + 4, mx)) continue;
        auto it = g_zones.find(z);
        if (it == g_zones.end() || mn != it->second.wroteMin || mx != it->second.wroteMax) {
            if (mn < 0 || mx < mn || mx > 64) continue;  // implausible: not touched
            it = g_zones.insert_or_assign(z, ZoneOrig{mn, mx, mn, mx}).first;
        }
        ZoneOrig& o = it->second;
        int32_t nMax = static_cast<int32_t>(floorf(static_cast<float>(o.max) * m + 0.5f));
        if (p->spawnStress > 0.f) {
            if (nMax > 64) nMax = 64;  // stress test: no per-zone limits
        } else {
            if (nMax > o.max + p->spawnMaxExtraPerZone) nMax = o.max + p->spawnMaxExtraPerZone;
            if (nMax > o.max * 2) nMax = o.max * 2;
        }
        int32_t nMin = static_cast<int32_t>(floorf(static_cast<float>(o.min) * m + 0.5f));
        if (nMin > nMax) nMin = nMax;
        if (nMin < o.min) nMin = o.min;
        if (nMin != o.wroteMin || nMax != o.wroteMax) {
            if (Wr(a, nMin) && Wr(a + 4, nMax)) {
                Log("scale: zone %s desired splicers %d-%d -> %d-%d", ObjectName(z).c_str(), o.min, o.max, nMin, nMax);
                o.wroteMin = nMin;
                o.wroteMax = nMax;
            }
        }
        if (o.wroteMax != o.max || o.wroteMin != o.min) ++scaled;
        if (p->spawnStressRepop > 0.f) {  // stress test only: faster repopulation (not restored; test saves only)
            const int ro = FindPropertyOffset(z, "AggressorRepopulationTimeDelta");
            float r0 = 0.f, r1 = 0.f;
            const float want0 = p->spawnStressRepop, want1 = 2.f * p->spawnStressRepop;
            if (ro > 0 && Rd(U(z) + ro, r0) && Rd(U(z) + ro + 4, r1) && (r0 != want0 || r1 != want1) && Wr(U(z) + ro, want0) &&
                Wr(U(z) + ro + 4, want1)) {
                // The next repopulation was already scheduled with the old 420-750 s delta: due now.
                const int no = FindPropertyOffset(z, "NextAggressorRepopulationTime");
                float next = -1.f;
                if (no > 0) Rd(U(z) + no, next);
                const bool reset = no > 0 && Wr(U(z) + no, 0.f);
                Log("scale: STRESS zone %s repopulation %.0f-%.0f s -> %.0f-%.0f s (next was %.0f, reset %d)", ObjectName(z).c_str(), r0, r1,
                    want0, want1, next, reset);
            }
        }
    }
    g_stats.zonesScaled = scaled;
}

// --- 4. loot (host) ------------------------------------------------------------------------------
void UpdateLoot() {
    if (!IsHost()) {
        g_lootBase = g_lootLastSet = -1.f;
        return;
    }
    const float cur = CurrentLootScale();
    if (g_lootBase < 0.f || fabsf(cur - g_lootLastSet) > 0.0005f) g_lootBase = cur;  // config or !lootscale
    float want = g_lootBase * LootMult();
    if (want > 99.f) want = 99.f;
    if (fabsf(want - cur) > 0.0005f) SetLootScale(want);
    g_lootLastSet = CurrentLootScale();
}

// --- net -----------------------------------------------------------------------------------------
std::vector<uint8_t> EncodeParams() {
    ByteWriter w;
    const Params& p = g_cfg;
    w.u8(kWire);
    w.u8(static_cast<uint8_t>((p.enabled ? 1 : 0) | (p.lootWithPlayers ? 2 : 0)));
    w.u8(static_cast<uint8_t>(PlayerCount() > 255 ? 255 : PlayerCount()));
    w.f32(p.healthK);
    for (int c = 1; c < kCatCount; ++c) w.f32(p.healthCap[c]);
    w.f32(p.damageK);
    w.f32(p.damageCap);
    w.f32(p.envK);
    w.f32(p.spawnK);
    w.f32(p.spawnCap);
    w.u8(static_cast<uint8_t>(p.spawnMaxExtraPerZone));
    w.u8(static_cast<uint8_t>(p.spawnHardCapAlive));
    w.f32(p.lootK);
    w.f32(p.lootCap);
    return w.b;
}
uint32_t Hash(const std::vector<uint8_t>& b) {
    uint32_t h = 2166136261u;
    for (uint8_t x : b) h = (h ^ x) * 16777619u;
    return h;
}
float Clampf(float v, float lo, float hi) { return (v >= lo && v <= hi) ? v : lo; }

void OnParamsMsg(uint8_t from, const uint8_t* data, size_t len) {
    if (IsHost() || from != kToHost) return;  // only the host decides
    ByteReader r(data, len);
    if (r.u8() != kWire) return;
    Params p;
    const uint8_t flags = r.u8();
    const int n = r.u8();
    p.enabled = (flags & 1) != 0;
    p.lootWithPlayers = (flags & 2) != 0;
    p.healthK = Clampf(r.f32(), 0.f, 5.f);
    for (int c = 1; c < kCatCount; ++c) p.healthCap[c] = Clampf(r.f32(), 1.f, 10.f);
    p.damageK = Clampf(r.f32(), 0.f, 5.f);
    p.damageCap = Clampf(r.f32(), 1.f, 10.f);
    p.envK = Clampf(r.f32(), 0.f, 5.f);
    p.spawnK = Clampf(r.f32(), 0.f, 5.f);
    p.spawnCap = Clampf(r.f32(), 1.f, 2.f);
    p.spawnMaxExtraPerZone = r.u8();
    p.spawnHardCapAlive = r.u8();
    p.lootK = Clampf(r.f32(), 0.f, 5.f);
    p.lootCap = Clampf(r.f32(), 1.f, 10.f);
    if (!r.ok) return;
    const bool changed = !g_haveHost || g_hostN != n || g_host.enabled != p.enabled;
    g_host = p;
    g_hostN = n < 1 ? 1 : n;
    g_haveHost = true;
    if (changed)
        Log("scale: host parameters: %s, %d players -> health x%.2f (splicer), damage x%.2f, loot x%.2f",
            p.enabled ? "on" : "off", g_hostN, HealthMult(kCatSplicer), DamageMult(), LootMult());
}

void UpdateBroadcast(float dt) {
    if (!IsHost() || !IsNetActive()) {
        g_lastSentHash = 0;
        g_lastPeers = 0xFFFFFFFF;
        return;
    }
    g_sendTimer += dt;
    const uint32_t peers = GetNetStatus().peers;
    auto bytes = EncodeParams();
    const uint32_t h = Hash(bytes);
    if (h != g_lastSentHash || peers != g_lastPeers || g_sendTimer >= 10.f) {
        if (peers > 0) SendMsg(kMsgScaleParams, bytes.data(), bytes.size(), kToAll, true);
        if (h != g_lastSentHash || peers != g_lastPeers)
            Log("scale: %d player(s): health x%.2f/x%.2f/x%.2f/x%.2f (splicer/bigdaddy/security/boss), damage x%.2f, "
                "spawns x%.2f%s, loot x%.2f%s",
                PlayerCount(), HealthMult(kCatSplicer), HealthMult(kCatBigDaddy), HealthMult(kCatSecurity),
                HealthMult(kCatBoss), DamageMult(), SpawnMult(), SpawnsActive() ? "" : " (inactive: no replication)",
                LootMult(), On() ? "" : "  [scaling OFF]");
        g_lastSentHash = h;
        g_lastPeers = peers;
        g_sendTimer = 0.f;
    }
}

void PublishUi() {
    std::lock_guard<std::mutex> lk(g_uiLock);
    g_ui.show = IsNetActive() || g_simN > 0;
    g_ui.enabled = On();
    g_ui.local = RunsHere();
    g_ui.spawnsActive = SpawnsActive();
    g_ui.fromHost = !IsHost() && g_haveHost;
    g_ui.n = PlayerCount();
    for (int c = 1; c < kCatCount; ++c) g_ui.health[c] = HealthMult(c);
    g_ui.damage = DamageMult();
    g_ui.env = EnvMult();
    g_ui.spawn = SpawnMult();
    g_ui.loot = LootMult();
    g_ui.pawns = static_cast<unsigned>(g_scaled.size());
    g_ui.zones = g_stats.zonesScaled;
}

void DrawScaling(bool panelVisible) {
    if (!panelVisible) return;
    Ui u;
    {
        std::lock_guard<std::mutex> lk(g_uiLock);
        u = g_ui;
    }
    if (!u.show) return;
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 260.f * HudScale(), 120.f * HudScale()), ImGuiCond_Once);
    ImGui::SetNextWindowBgAlpha(0.75f);
    ImGui::Begin("Difficulty", nullptr,
                 ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
    if (!u.enabled) {
        ImGui::TextDisabled("scaling off (%d players)", u.n);
    } else {
        ImGui::Text("%d players%s", u.n, u.fromHost ? " (host settings)" : "");
        ImGui::Text("health  x%.2f splicer  x%.2f BD", u.health[kCatSplicer], u.health[kCatBigDaddy]);
        ImGui::Text("        x%.2f security x%.2f boss", u.health[kCatSecurity], u.health[kCatBoss]);
        ImGui::Text("damage  x%.2f", u.damage);
        if (u.env != 1.f) ImGui::Text("env dmg x%.2f", u.env);
        if (u.spawnsActive) ImGui::Text("spawns  x%.2f (%u zones)", u.spawn, u.zones);
        else ImGui::TextDisabled("spawns  x1 (needs host-run enemies)");
        ImGui::Text("loot    x%.2f", u.loot);
        if (!u.local) ImGui::TextDisabled("health from host replication");
        else ImGui::TextDisabled("%u enemies scaled here", u.pawns);
    }
    ImGui::End();
}
}  // namespace

// --- public --------------------------------------------------------------------------------------
void ScalingBeforeSave() { ScalingBeforeSaveImpl(); }
std::string ScalingSpawnSummary() {
    const Params* p = Active();
    const int cap = p ? p->spawnHardCapAlive : 0;
    char b[160];
    snprintf(b, sizeof(b), "alive hostile %u, spawns %s x%.2f, %u zones raised, cap %d%s", g_aliveHostile,
             SpawnsActive() ? "on" : "off", SpawnMult(), g_stats.zonesScaled, cap,
             SpawnsActive() && g_aliveHostile >= static_cast<unsigned>(cap) ? " (AT CAP)" : "");
    return b;
}

void StartScaling() {
    LoadScalingConfig();
    RegisterMsgHandler(kMsgScaleParams, &OnParamsMsg);
    AddOverlayDrawCallback(&DrawScaling);
}

void SetEnemyReplicationActive(bool active) {
    if (active != g_replication) Log("scale: enemy replication %s", active ? "active (host-only scaling, extra spawns on)" : "inactive (scaling on every machine)");
    g_replication = active;
}
bool ScalingAppliesLocally() { return !g_replication; }

float PlayerDamageScale(bool fromEnemy, bool fromPlayer) {
    if (fromPlayer || !On() || !RunsHere()) return 1.f;
    const float f = fromEnemy ? DamageMult() : EnvMult();
    if (f != 1.f) ++g_stats.damageScaled;
    return f;
}

float EnemyHealthScale(const void* pawn) { return pawn ? HealthMult(CategoryOf(pawn)) : 1.f; }

namespace {
void UpdateScalingImpl(float dt) {
    const std::string map = CurrentMapName();
    static uintptr_t s_lvlSwap8 = 0;  // same-map reloads too (see LevelSwapped)
    if (LevelSwapped(s_lvlSwap8) | (map != g_map)) {
        g_map = map;
        g_scaled.clear();
        g_zones.clear();  // objects of the old level are gone: nothing to restore
        g_zoneMgr = nullptr;
        g_catCache.clear();
    }
    UpdateBroadcast(dt);
    UpdateLoot();
    LocalPlayer lp = ReadLocalPlayer();
    g_healthTimer += dt;
    if (lp.pawn && g_healthTimer >= 0.5f) {
        g_healthTimer = 0.f;
        UpdateHealth(lp.pawn);
    }
    g_spawnTimer += dt;
    if (lp.pawn && g_spawnTimer >= 2.f) {
        g_spawnTimer = 0.f;
        UpdateSpawns(lp.pawn);
    }
    PublishUi();
}
}  // namespace

void UpdateScaling(float dt) {
    __try {
        UpdateScalingImpl(dt);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool HandleScalingCommand(const char* line) {
    if (strncmp(line, "scale", 5) != 0 || (line[5] != 0 && line[5] != ' ')) return false;
    const char* a = line + 5;
    while (*a == ' ') ++a;
    if (*a == 0 || strcmp(a, "status") == 0) {
        Log("scale: %s, %s; players %d (real %d%s), replication %s, runs here %d",
            On() ? "ON" : "off", IsHost() ? "host settings" : (g_haveHost ? "from host" : "host not heard yet"),
            PlayerCount(), RealPlayerCount(), g_simN > 0 ? ", simulated" : "", g_replication ? "active" : "inactive",
            RunsHere());
        Log("scale: health x%.2f splicer, x%.2f bigdaddy, x%.2f security, x%.2f boss; damage x%.2f (env x%.2f); "
            "spawns x%.2f (%s, %u zones raised, %u hostile alive); loot x%.2f (LootScale now %.2f)",
            HealthMult(kCatSplicer), HealthMult(kCatBigDaddy), HealthMult(kCatSecurity), HealthMult(kCatBoss),
            DamageMult(), EnvMult(), SpawnMult(), SpawnsActive() ? "active" : "inactive", g_stats.zonesScaled,
            g_aliveHostile, LootMult(), CurrentLootScale());
        Log("scale: %u enemies scaled now (%u first scalings, %u rescales, %u player hits scaled)",
            static_cast<unsigned>(g_scaled.size()), g_stats.scaledPawns, g_stats.rescales, g_stats.damageScaled);
        for (auto& [p, e] : g_scaled)
            Log("scale:   %s (%s) MaxHealth %.0f -> %.0f (x%.2f)", ObjectName(p).c_str(), kCatName[CategoryOf(p)],
                e.base, e.base * e.mult, e.mult);
        return true;
    }
    if (strncmp(a, "players", 7) == 0) {
        int n = atoi(a + 7);
        if (n < 0 || n > 64) n = 0;
        g_simN = n;
        Log("scale: player count %s", n > 0 ? ("simulated as " + std::to_string(n)).c_str() : "back to real");
        if (!IsHost()) Log("scale: (client: local test only; the host's count is used again with 'players 0')");
        return true;
    }
    if (strcmp(a, "on") == 0 || strcmp(a, "off") == 0) {
        if (!IsHost()) {
            Log("scale: only the host can switch scaling");
            return true;
        }
        g_cfg.enabled = strcmp(a, "on") == 0;
        Log("scale: scaling %s", g_cfg.enabled ? "on" : "off");
        return true;
    }
    if (strncmp(a, "replication ", 12) == 0) {  // testing aid for the switch the replication module owns
        SetEnemyReplicationActive(strcmp(a + 12, "on") == 0);
        return true;
    }
    if (strcmp(a, "reload") == 0) {
        LoadScalingConfig();
        return true;
    }
    Log("scale: usage: !scale [status] | players N (0 = real) | on | off | replication on|off | reload");
    return true;
}
}  // namespace coop
