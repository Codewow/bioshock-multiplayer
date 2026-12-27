// PvP game modes: round system (host-authoritative), FFA, TDM and Horde.
//
// Round states (host decides, clients mirror message 90):
//   idle       mode off (or on the main menu)
//   warmup     players free, PvP damage on, nothing scored. Ends after [PvP] WarmupSeconds once at least
//              MinPlayers are in the map (WarmupSeconds=0: only !round start ends it)
//   countdown  CountdownSeconds; PvP hits blocked. At its start every machine heals its own player and
//              the host picks a spawn point for every player (arena.cpp: reachable points near the
//              players' breadcrumb trails, far from enemies; it also clears the level in FFA/TDM)
//   match      scoring. Ends on the time limit, the kill limit (FFA: a player, TDM: a team) or, in
//              Horde, when every wave is cleared or every player is dead at the same time
//   results    ResultsSeconds of scoreboard + winner; PvP hits blocked. Then the next map of
//              MapRotation (gamesync's host travel, "!travel <map>"), or back to warmup
//   travel     waiting for the host's level change (-> warmup on the new map; 90 s timeout)
//
// Scores of a match live here (not in pvp.cpp's lifetime table): the host counts kills from
// pvp.cpp's kill feed (hook PvpModesOnKill) and Horde deaths from the players' dead flags, and sends
// the table (message 91) with every team assignment. Late joiners get both within 1-2 s (periodic).
//
// TDM: two teams, auto-balanced as players appear (smaller team first), rebalanced at each countdown
// if the sizes differ by more than one. Friendly fire off = pvp.cpp drops hits between teammates
// (hook PvpModesAllowHit on both the attacker and the victim side). Name tags take the team colour.
//
// Horde (players vs AI; PvP forced off, host-run enemy replication forced on so clients see the
// host's enemies): the host spawns Splicer classes that are loaded in the map at navigation points
// 600-2200 uu from the nearest player, a few at a time. Wave n: HordeBaseEnemies + 4(n-1) enemies,
// x(1 + 0.5 per extra player), tougher classes unlock as waves go up. No enemy health scaling in Horde
// (difficulty scaling skips it): waves grow in numbers. Between waves: HordeIntermission seconds of downtime. Stuck enemies
// (no player within 600 uu and no hit for [Horde] StuckEnemySeconds) are teleported near a player and
// told to attack, removed after StuckRescues tries; the last N enemies of a wave get red markers
// (message 93). Every round boundary removes the previous round's enemies. Score = waves survived, kills.
#include "pvpmodes.h"
#include "autocombat.h"
#include "loadout.h"
#include "menu.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#include <imgui.h>
#include "config.h"
#include "engine.h"
#include "gamesync.h"
#include "hud.h"
#include "log.h"
#include "perf.h"
#include "net.h"
#include "overlay.h"
#include "ai.h"
#include "arena.h"
#include "pvp.h"
#include "puppets.h"
#include "combat.h"
#include "rep.h"
#include "server.h"
#include "scripthook.h"
#include "pvpmatch.h"
#include "player_cap.h"

namespace coop {
namespace {
// ---- Messages (PvP range 80-95: pvp.cpp has 80-84; 85-89 left free for it) ------------------------
constexpr uint8_t kMsgRound = 90;   // host -> all: mode, round state, timers, team scores, horde wave
constexpr uint8_t kMsgTable = 91;   // host -> all: per-player team + match kills/deaths
constexpr uint8_t kWire = 1;
constexpr uint8_t kNone = 0xFF;

enum Mode : uint8_t { kOff = 0, kFfa = 1, kTdm = 2, kHorde = 3, kModes };
enum State : uint8_t { kIdle = 0, kWarmup, kCountdown, kMatch, kResults, kTravel, kStates };
const char* const kModeName[kModes] = {"off", "ffa", "tdm", "horde"};
const char* const kModeTitle[kModes] = {"Off", "Free-for-all", "Team Deathmatch", "Horde"};
const char* const kStateName[kStates] = {"idle", "warmup", "countdown", "match", "results", "travel"};
const char* const kTeamName[2] = {"Red", "Blue"};

enum RoundFlags : uint8_t {
    kFlagFF = 1, kFlagHostServer = 2, kFlagTimer = 4, kFlagWaveActive = 8, kFlagHordeWon = 16,
};

#pragma pack(push, 1)
struct RoundMsg {
    uint8_t ver, mode, state, flags;
    uint16_t roundId, killLimit, timeLimitSec;
    uint32_t remainingMs;     // state timer (warmup/countdown/match/results), if kFlagTimer
    uint32_t intermissionMs;  // horde: time to the next wave
    uint8_t wave, hordeWaves, hordeAlive, winnerId;
    uint16_t hordeKills, hordeLeft;
    int16_t teamScore[2];
    uint8_t winnerTeam;       // 0/1, 2 = draw, kNone
    uint8_t pvpHealth10;      // FFA/TDM max health / 10 (0 = players keep their own)
    uint8_t reserved[2];
};
struct TableEntry {
    uint8_t id, team, flags, pad;  // flags: 1 present, 2 dead
    int16_t kills, deaths;
};
constexpr int kMaxTable = 32;
struct TableMsg {
    uint8_t ver, n;
    TableEntry e[kMaxTable];
};
#pragma pack(pop)

// ---- Settings (coop.ini [PvP]) -----------------------------------------------------------------------
struct Settings {
    uint8_t mode = kOff;
    int killLimit = 25;       // FFA: player kills, TDM: team score; 0 = none
    int timeLimitMin = 10;    // 0 = none
    bool friendlyFire = false;
    int warmupSec = 30;       // 0 = wait for !round start
    int countdownSec = 5;
    int resultsSec = 15;
    int minPlayers = 2;       // FFA/TDM warmup auto-start (Horde: 1)
    std::string rotation;     // "map1,map2,..." (empty = restart on the same map)
    int hordeWaves = 10;      // 0 = endless
    int hordeIntermission = 20;
    int hordeBase = 6;
    int pvpHealth = 250;  // FFA/TDM max health for everyone, 0 = off (user 2026-12-22: 100 died to one pistol shot)
    int hordeHealth = 100;  // Horde starting max health for everyone (user 2026-12-22), 0 = players keep their own
    // Big Daddy health by wave (user 2026-12-23: "scale with wave"): BDHealthStart at BDHealthStartWave, rising on a
    // smoothstep to the class's own (story) health at BDHealthFullWave. [Match] HordeBDHealth* keys, 0 start = off.
    int bdHealthStart = 1000, bdHealthStartWave = 8, bdHealthFullWave = 20;
    int shopAutoOpen = 1;   // [Match] HordeShopAutoOpen: the shop window opens by itself between waves (not on bots)
    int shopTonicPrice = 80;  // [Match] HordeShopTonicPrice
    std::string shopTonics =  // [Match] HordeShopTonics: tonic families, best loaded tier (Three > Two > base)
        "MeleeMaster,SuperHeated,VulnerabilityKnowledge,CriticalHitBonus,ArmoredBody,ElectricBody,FastTwitch,"
        "BioAmmoPoolBoost,BloodLust,HealthyConsumer,PlasmidHypoGuru,HypoMetabolizer";
    // Plasmids in the shop (user 2026-12-23: start with fewer, buy more). Families of HordeShopPlasmids, each at its
    // lowest loaded tier first, then the next tiers as upgrades.
    std::string shopPlasmids = "ElectricBolt,Incineration,IcicleAssault,Telekinesis,AirBlast,SpringboardTrap,InsectSwarmPlasmid";
    int shopPlasmidPrice = 100;   // [Match] HordeShopPlasmidPrice: a new plasmid
    int shopUpgradePrice = 120;   // [Match] HordeShopUpgradePrice: tier II; tier III costs 4/3 of it
    int adamShop = 0;       // [Match] HordeAdamShop: 1 = prototype ADAM buys between Horde waves (docs, 2026-12-23)
    int bots = 0;         // [Match] Bots: -1 auto (fill to botFill), 0 off, N bots (FFA/TDM)
    int botFill = 4;      // [Match] BotFill
    PlayerLimits limits;  // [PvP] MaxPlayers (FFA/TDM), [PvP] HordeMaxPlayers, [Coop] MaxPlayers (player_cap.h)
    int botSkill = 1;     // [Match] BotDifficulty 0 easy, 1 normal, 2 hard
    int botRespawnMs = 3000;  // [PvP] RespawnDelay + RespawnFlyTime
    bool botOmni = true;      // [Match] BotOmniscient: bots see and hunt the nearest human anywhere
    bool botTags = true;      // [Match] BotTags: name tags over bots at any range (host)
    float botSight = 10000.f; // [Match] BotSightRadius (uu): bot sight/hearing/lose-target range with BotOmniscient
    int botHuntMs = 6000;     // [Match] BotHuntInterval (s): re-issue hunt orders at most this often
    int botOrders = 0;        // [Match] BotHuntOrders: bit 1 enemy, 2 attack, 4 investigate, 8 lod (default enemy,lod)
    bool botBrawlers = false; // [Match] BotBrawlers: bots may be brawlers (gun slot emptied: crash +0x31c5f7)
    bool hordeBrawlers = false;  // [Horde] Brawlers: melee waves may use brawlers where no melee class exists
    bool rescueEnemy = true;     // [Horde] RescueForcedEnemy: AddForcedEnemy after a stuck-enemy rescue (the director orders it anyway)
    int stuckMs = 40000;      // [Horde] StuckEnemySeconds: no contact for this long -> rescue (0 = off)
    int stuckRescues = 2;     // [Horde] StuckRescues: teleports before an enemy is removed
    float contactDist = 2000.f;  // [Horde] ContactDistance (uu)
    bool markLast = true;     // [Horde] MarkLastEnemies
    int markBase = 1, markMax = 5;  // [Horde] MarkLastBase / MarkLastMax: clamp of the table value
    std::vector<std::pair<int, int>> markTable{{1, 1}, {10, 3}, {25, 5}};  // [Horde] MarkLastTable "wave:n,..."
};
constexpr int kOrderEnemy = 1, kOrderAttack = 2, kOrderInvestigate = 4, kOrderLod = 8;
Settings g_set;

uint8_t ParseMode(const char* s) {
    if (!_stricmp(s, "ffa") || !_stricmp(s, "dm") || !_stricmp(s, "deathmatch")) return kFfa;
    if (!_stricmp(s, "tdm") || !_stricmp(s, "team")) return kTdm;
    if (!_stricmp(s, "horde")) return kHorde;
    if (!_stricmp(s, "off") || !_stricmp(s, "none") || !*s) return kOff;
    return kNone;
}

std::string IniStr(const wchar_t* key, const wchar_t* def) {
    wchar_t buf[1024];
    GetPrivateProfileStringW(L"PvP", key, def, buf, 1024, ConfigPath().c_str());
    std::string s;
    for (const wchar_t* p = buf; *p; ++p) s += static_cast<char>(*p < 128 ? *p : '?');
    return s;
}
int IniInt(const wchar_t* key, int def, int lo, int hi) {
    int v = static_cast<int>(GetPrivateProfileIntW(L"PvP", key, def, ConfigPath().c_str()));
    return v < lo ? lo : v > hi ? hi : v;
}
void IniPut(const wchar_t* key, const std::string& v) {
    std::wstring w(v.begin(), v.end());
    WritePrivateProfileStringW(L"PvP", key, w.c_str(), ConfigPath().c_str());
}

void LoadSettings() {
    const uint8_t m = ParseMode(IniStr(L"Mode", L"off").c_str());
    g_set.mode = m == kNone ? kOff : m;
    g_set.killLimit = IniInt(L"KillLimit", 25, 0, 999);
    g_set.timeLimitMin = IniInt(L"TimeLimit", 10, 0, 180);
    g_set.friendlyFire = IniInt(L"FriendlyFire", 0, 0, 1) != 0;
    g_set.warmupSec = IniInt(L"WarmupSeconds", 30, 0, 3600);
    g_set.countdownSec = IniInt(L"CountdownSeconds", 5, 1, 60);
    g_set.resultsSec = IniInt(L"ResultsSeconds", 15, 3, 300);
    g_set.minPlayers = IniInt(L"MinPlayers", 2, 1, 32);
    g_set.rotation = IniStr(L"MapRotation", L"");
    g_set.hordeWaves = IniInt(L"HordeWaves", 10, 0, 999);
    g_set.hordeIntermission = IniInt(L"HordeIntermission", 20, 3, 600);
    g_set.hordeBase = IniInt(L"HordeBaseEnemies", 6, 1, 40);
    g_set.pvpHealth = IniInt(L"PvpHealth", 250, 0, 2550);
    g_set.hordeHealth = IniInt(L"HordeHealth", 100, 0, 2550);
    g_set.adamShop = IniInt(L"HordeAdamShop", 0, 0, 1);
    g_set.bdHealthStart = IniInt(L"HordeBDHealthStart", 1000, 0, 100000);
    g_set.shopAutoOpen = IniInt(L"HordeShopAutoOpen", 1, 0, 1);
    g_set.shopTonicPrice = IniInt(L"HordeShopTonicPrice", 80, 0, 10000);
    g_set.shopPlasmidPrice = IniInt(L"HordeShopPlasmidPrice", 100, 0, 10000);
    g_set.shopUpgradePrice = IniInt(L"HordeShopUpgradePrice", 120, 0, 10000);
    {
        wchar_t b[1024];
        GetPrivateProfileStringW(L"Match", L"HordeShopPlasmids", L"", b, 1024, ConfigPath().c_str());
        if (b[0]) {
            std::wstring w(b);
            g_set.shopPlasmids = std::string(w.begin(), w.end());
        }
    }
    {
        wchar_t b[1024];
        GetPrivateProfileStringW(L"Match", L"HordeShopTonics", L"", b, 1024, ConfigPath().c_str());
        if (b[0]) {
            std::wstring w(b);
            g_set.shopTonics = std::string(w.begin(), w.end());
        }
    }
    g_set.bdHealthStartWave = IniInt(L"HordeBDHealthStartWave", 8, 1, 999);
    g_set.bdHealthFullWave = IniInt(L"HordeBDHealthFullWave", 20, 2, 999);
    {
        wchar_t b[64];
        const std::wstring ini = ConfigPath();
        GetPrivateProfileStringW(L"Match", L"Bots", L"0", b, 64, ini.c_str());
        g_set.bots = !_wcsicmp(b, L"auto") ? -1 : _wtoi(b) < 0 ? 0 : _wtoi(b) > 8 ? 8 : _wtoi(b);
        g_set.botFill = static_cast<int>(GetPrivateProfileIntW(L"Match", L"BotFill", 4, ini.c_str()));
        if (g_set.botFill < 1 || g_set.botFill > 8) g_set.botFill = 4;
        GetPrivateProfileStringW(L"Match", L"BotDifficulty", L"normal", b, 64, ini.c_str());
        g_set.botSkill = !_wcsicmp(b, L"easy") ? 0 : !_wcsicmp(b, L"hard") ? 2 : 1;
        g_set.botOmni = GetPrivateProfileIntW(L"Match", L"BotOmniscient", 1, ini.c_str()) != 0;
        g_set.botTags = GetPrivateProfileIntW(L"Match", L"BotTags", 1, ini.c_str()) != 0;
        const int sight = static_cast<int>(GetPrivateProfileIntW(L"Match", L"BotSightRadius", 10000, ini.c_str()));
        g_set.botSight = static_cast<float>(sight < 2000 ? 2000 : sight > 30000 ? 30000 : sight);
        const int hunt = static_cast<int>(GetPrivateProfileIntW(L"Match", L"BotHuntInterval", 6, ini.c_str()));
        g_set.botHuntMs = (hunt < 2 ? 2 : hunt > 30 ? 30 : hunt) * 1000;
        GetPrivateProfileStringW(L"Match", L"BotHuntOrders", L"enemy,lod", b, 64, ini.c_str());
        g_set.botOrders = 0;
        for (const wchar_t* t = b; *t;) {  // comma list: enemy, attack, investigate, lod (or none)
            while (*t == L',' || *t == L' ') ++t;
            const wchar_t* e = t;
            while (*e && *e != L',' && *e != L' ') ++e;
            const std::wstring w(t, e);
            if (!_wcsicmp(w.c_str(), L"enemy")) g_set.botOrders |= kOrderEnemy;
            else if (!_wcsicmp(w.c_str(), L"attack")) g_set.botOrders |= kOrderAttack;
            else if (!_wcsicmp(w.c_str(), L"investigate")) g_set.botOrders |= kOrderInvestigate;
            else if (!_wcsicmp(w.c_str(), L"lod")) g_set.botOrders |= kOrderLod;
            t = e;
        }
        g_set.botBrawlers = GetPrivateProfileIntW(L"Match", L"BotBrawlers", 0, ini.c_str()) != 0;
        float delay = 2.f, fly = 1.f;
        GetPrivateProfileStringW(L"PvP", L"RespawnDelay", L"2", b, 64, ini.c_str());
        delay = static_cast<float>(_wtof(b));
        GetPrivateProfileStringW(L"PvP", L"RespawnFlyTime", L"1", b, 64, ini.c_str());
        fly = static_cast<float>(_wtof(b));
        const float ms = (delay + fly) * 1000.f;
        g_set.botRespawnMs = ms >= 500.f && ms <= 60000.f ? static_cast<int>(ms) : 3000;
    }
    {  // Player limits per mode (player_cap.h; the host enforces the one of its current mode at join)
        const std::wstring ini = ConfigPath();
        g_set.limits = MakePlayerLimits(static_cast<int>(GetPrivateProfileIntW(L"Coop", L"MaxPlayers", kDefaultCoopPlayers, ini.c_str())),
                                        static_cast<int>(GetPrivateProfileIntW(L"PvP", L"MaxPlayers", kDefaultPvpPlayers, ini.c_str())),
                                        static_cast<int>(GetPrivateProfileIntW(L"PvP", L"HordeMaxPlayers", kDefaultHordePlayers, ini.c_str())));
        Log("pvpmodes: player limits: co-op %d, FFA/TDM %d, Horde %d", g_set.limits.coop, g_set.limits.pvp, g_set.limits.horde);
    }
    {  // [Horde] stuck-enemy rescue and last-enemy markers
        const std::wstring ini = ConfigPath();
        auto hi = [&](const wchar_t* k, int def, int lo, int hiV) {
            const int v = static_cast<int>(GetPrivateProfileIntW(L"Horde", k, def, ini.c_str()));
            return v < lo ? lo : v > hiV ? hiV : v;
        };
        // User 13:22 ("no more enemies are coming, but I can hear them"): 40 s without coming within 2000 uu (was 120 s /
        // 600 uu) -> the director moves the straggler near the players.
        const int stuck = hi(L"StuckEnemySeconds", 40, 0, 3600);
        g_set.stuckMs = stuck > 0 && stuck < 20 ? 20000 : stuck * 1000;
        g_set.stuckRescues = hi(L"StuckRescues", 2, 0, 10);
        g_set.hordeBrawlers = hi(L"Brawlers", 0, 0, 1) != 0;
        g_set.rescueEnemy = hi(L"RescueForcedEnemy", 1, 0, 1) != 0;
        g_set.contactDist = static_cast<float>(hi(L"ContactDistance", 2000, 200, 5000));
        g_set.markLast = hi(L"MarkLastEnemies", 1, 0, 1) != 0;
        g_set.markBase = hi(L"MarkLastBase", 1, 0, 20);
        g_set.markMax = hi(L"MarkLastMax", 5, 0, 20);
        if (g_set.markMax < g_set.markBase) g_set.markMax = g_set.markBase;
        wchar_t b[256];
        GetPrivateProfileStringW(L"Horde", L"MarkLastTable", L"1:1,10:3,25:5", b, 256, ini.c_str());
        std::vector<std::pair<int, int>> table;
        for (const wchar_t* t = b; *t;) {  // "wave:n,wave:n,..."
            while (*t == L',' || *t == L' ') ++t;
            if (!*t) break;
            wchar_t* e = nullptr;
            const long w = wcstol(t, &e, 10);
            if (e == t || *e != L':') break;
            const wchar_t* t2 = e + 1;
            const long n = wcstol(t2, &e, 10);
            if (e == t2) break;
            table.push_back({static_cast<int>(w), static_cast<int>(n)});
            t = e;
        }
        std::sort(table.begin(), table.end());
        if (!table.empty()) g_set.markTable = table;
    }
}

void SaveSettings() {
    IniPut(L"Mode", kModeName[g_set.mode]);
    IniPut(L"KillLimit", std::to_string(g_set.killLimit));
    IniPut(L"TimeLimit", std::to_string(g_set.timeLimitMin));
    IniPut(L"FriendlyFire", g_set.friendlyFire ? "1" : "0");
    IniPut(L"WarmupSeconds", std::to_string(g_set.warmupSec));
    IniPut(L"CountdownSeconds", std::to_string(g_set.countdownSec));
    IniPut(L"ResultsSeconds", std::to_string(g_set.resultsSec));
    IniPut(L"MinPlayers", std::to_string(g_set.minPlayers));
    IniPut(L"MapRotation", g_set.rotation);
    IniPut(L"HordeWaves", std::to_string(g_set.hordeWaves));
    IniPut(L"HordeIntermission", std::to_string(g_set.hordeIntermission));
    IniPut(L"HordeBaseEnemies", std::to_string(g_set.hordeBase));
    IniPut(L"PvpHealth", std::to_string(g_set.pvpHealth));
    IniPut(L"HordeHealth", std::to_string(g_set.hordeHealth));
}

std::vector<std::string> RotationList() {
    std::vector<std::string> out;
    std::string cur;
    for (char c : g_set.rotation + ",") {
        if (c == ',' || c == ';') {
            while (!cur.empty() && cur.back() == ' ') cur.pop_back();
            size_t b = cur.find_first_not_of(' ');
            if (b != std::string::npos) out.push_back(cur.substr(b));
            cur.clear();
        } else {
            cur += c;
        }
    }
    return out;
}

// ---- Replicated round state (host: authoritative; clients: last message) ------------------------
struct Round {
    uint8_t mode = kOff, state = kIdle;
    uint16_t roundId = 0;
    bool ff = false, hostServer = false;
    uint16_t killLimit = 0, timeLimitSec = 0;
    DWORD endTick = 0;           // state timer end (0 = no timer)
    DWORD intermissionEnd = 0;   // horde: next wave at (0 = none)
    uint8_t wave = 0, hordeWaves = 0, hordeAlive = 0;
    uint16_t hordeKills = 0, hordeLeft = 0;
    uint8_t directorMoves = 0;  // stragglers moved near the players by the horde director this match
    bool waveActive = false, hordeWon = false;
    int teamScore[2] = {};
    uint8_t winnerId = kNone, winnerTeam = kNone;
    uint16_t pvpHealth = 250;  // FFA/TDM max health on every machine (host's setting)
};
Round g_round;

struct PlayerRec {
    uint8_t team = kNone;
    int kills = 0, deaths = 0;
    bool present = false, dead = false;
    DWORD joinTick = 0;
};
std::map<uint8_t, PlayerRec> g_players;  // host: authoritative; clients: from message 91

// Host-only bookkeeping.
DWORD g_stateStart = 0;
std::string g_map;          // map the round belongs to
DWORD g_travelStart = 0;
bool g_dirtyRound = false, g_dirtyTable = false;
DWORD g_allDeadSince = 0;

// Local (every machine): reaction to round changes.
uint16_t g_seenRound = 0xFFFF;
uint8_t g_seenState = kIdle;

// Names (game thread).
std::map<uint8_t, std::string> g_names;

// ---- Memory helpers ----------------------------------------------------------------------------------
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
float FloatProp(void* obj, const char* name, float def) {
    const int off = obj ? FindPropertyOffset(obj, name) : -1;
    float v = def;
    return off >= 0 && Rd(U(obj) + off, v) ? v : def;
}
void SetFloatProp(void* obj, const char* name, float v) {
    const int off = obj ? FindPropertyOffset(obj, name) : -1;
    if (off >= 0) Wr(U(obj) + off, v);
}
float Health(void* pawn) { return FloatProp(pawn, "Health", 0.f); }
FVector ActorLoc(void* a) {
    FVector v{};
    Rd(U(a) + 0x1D8, v);  // Actor.Location
    return v;
}
bool Deleted(void* a) {
    const int off = FindPropertyOffset(a, "bDeleteMe");  // Actor, bit 0x200
    uint32_t v = 0;
    return off >= 0 && Rd(U(a) + off, v) && (v & 0x200);
}
float Dist2(const FVector& a, const FVector& b) {
    const float dx = a.X - b.X, dy = a.Y - b.Y, dz = a.Z - b.Z;
    return dx * dx + dy * dy + dz * dz;
}
bool Finite(const FVector& v) {
    return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z) && fabsf(v.X) < 1e7f && fabsf(v.Y) < 1e7f &&
           fabsf(v.Z) < 1e7f;
}
void DestroyActor(void* a) {
    uint8_t parms[16] = {};
    CallFunction(a, L"Destroy", parms, sizeof(parms));
}

// Removes a pawn the mod spawned (bot or Horde enemy). Every laptop log shows Destroy returning 0 on
// AI pawns without setting bDeleteMe. ULevel::DestroyActor (BioshockHD.exe+0x53fba0, reached from
// execDestroy +0x55abe0 as DestroyActor(this, 0, 0)) returns 0 before doing anything in only three cases:
//   - Actor+0xcc & 0xa0: bStatic (0x20) or bNoDelete (0x80);
//   - Role (Actor+0xe9) != ROLE_Authority, no net force and no bNetTemporary (Actor+0xd0 & 4);
//   - a PlayerController whose viewport is still open (not an AI).
// The object pool branch (IPoolAllocable, Emitters only) returns 1. So for our own spawns: destroy the
// controller, clear bNoDelete, set Role = ROLE_Authority, and call Destroy again. bStatic is never
// touched. Logs the flags that blocked it (first 20), so the next test shows which one it was.
int g_forceDestroyLogged = 0;
bool ForceDestroyPawn(void* a, std::string* how) {
    if (!a) return true;
    if (Deleted(a)) return true;
    void* ctrl = GetObjectProp(a, "Controller");
    uint8_t parms[16] = {};
    CallFunction(a, L"Destroy", parms, sizeof(parms));
    auto killCtrl = [&]() {
        if (ctrl && !Deleted(ctrl)) {
            uint8_t p[16] = {};
            CallFunction(ctrl, L"Destroy", p, sizeof(p));
        }
    };
    if (Deleted(a)) {
        killCtrl();
        if (how) *how = "destroyed";
        return true;
    }
    const int st = GetBoolProp(a, "bStatic"), nd = GetBoolProp(a, "bNoDelete"), nt = GetBoolProp(a, "bNetTemporary");
    const int offRole = FindPropertyOffset(a, "Role");
    uint8_t role = 0xFF;
    if (offRole >= 0) Rd(U(a) + offRole, role);
    // The controller first: the pawn may refuse while possessed by a live AI.
    killCtrl();
    bool clearedNd = false, setRole = false;
    if (st != 1) {
        if (nd == 1) clearedNd = SetBoolProp(a, "bNoDelete", false);
        if (offRole >= 0 && role != 4 && nt != 1) setRole = Wr(U(a) + offRole, static_cast<uint8_t>(4));
        memset(parms, 0, sizeof(parms));
        CallFunction(a, L"Destroy", parms, sizeof(parms));
    }
    const bool gone = Deleted(a);
    char buf[256];
    snprintf(buf, sizeof(buf), "first Destroy refused (bStatic %d, bNoDelete %d, Role %d, bNetTemporary %d, controller %s); "
             "%s%s second Destroy %s",
             st, nd, role == 0xFF ? -1 : role, nt, ctrl ? "destroyed" : "none", clearedNd ? "bNoDelete cleared, " : "",
             setRole ? "Role set to Authority," : "", gone ? "deleted it" : "refused too");
    if (how) *how = buf;
    if (g_forceDestroyLogged++ < 20) Log("pvpmodes: destroy %s: %s", ObjectName(a).c_str(), buf);
    return gone;
}
bool PlayableMap(const std::string& m) { return !m.empty() && _strnicmp(m.c_str(), "Entry", 5) != 0; }

const char* BotNameOf(uint8_t id);
std::string NameOf(uint8_t id) {
    if (const char* b = BotNameOf(id)) return b;
    auto it = g_names.find(id);
    return it != g_names.end() && !it->second.empty() ? it->second : "Player " + std::to_string(id);
}
DWORD Remaining(DWORD end) {
    if (!end) return 0;
    const DWORD now = GetTickCount();
    return static_cast<int32_t>(end - now) > 0 ? end - now : 0;
}

// ---- UI snapshot (render thread reads under g_uiLock) --------------------------------------------
struct UiRow {
    std::string name;
    uint8_t id, team;
    int kills, deaths;
    bool me, dead;
    int place = 0;      // competition ranking within the board (FFA) or the team (TDM): 1, 2, 2, 4
    bool tied = false;  // shares its place
};
struct Ui {
    Round round;
    std::vector<UiRow> rows;
    uint8_t me = 0;
    std::string winnerName;
    std::string drawNames;  // FFA draw: the players tied for first
    std::map<uint8_t, uint8_t> teams;
};
std::mutex g_uiLock;
Ui g_ui;
struct BotMark {
    std::string name;
    FVector loc;
};
std::vector<BotMark> g_botMarks;  // host: living bots for the name tags (g_uiLock)
std::vector<FVector> g_hordeMarksUi;  // every machine: the last enemies of a Horde wave (g_uiLock)
std::vector<std::string> g_menuQueue;  // commands posted by the menu (render thread -> game thread)
Settings g_uiSet;                      // menu copy of the host settings
bool g_uiSetFresh = false;

void RefreshUi() {
    Ui u;
    u.round = g_round;
    u.me = LocalPlayerId();
    for (auto& [id, p] : g_players) {
        if (p.team != kNone) u.teams[id] = p.team;
        if (!p.present && p.kills == 0 && p.deaths == 0) continue;
        // a player who left mid-match keeps his row (his kills count for his team), marked as left
        u.rows.push_back(UiRow{p.present ? NameOf(id) : NameOf(id) + " (left)", id, p.team, p.kills, p.deaths, id == u.me, p.dead});
    }
    std::sort(u.rows.begin(), u.rows.end(), [](const UiRow& a, const UiRow& b) {
        if (a.kills != b.kills) return a.kills > b.kills;
        if (a.deaths != b.deaths) return a.deaths < b.deaths;
        return a.id < b.id;
    });
    // Placements (placements test, 2026-12-22): equal kills and deaths share a place (1, 2, 2, 4); in TDM per team.
    for (size_t i = 0; i < u.rows.size(); ++i) {
        UiRow& a = u.rows[i];
        int better = 0, same = 0;
        for (const UiRow& b : u.rows) {
            if (&b == &a || (g_round.mode == kTdm && b.team != a.team)) continue;
            if (b.kills > a.kills || (b.kills == a.kills && b.deaths < a.deaths)) ++better;
            else if (b.kills == a.kills && b.deaths == a.deaths) ++same;
        }
        a.place = better + 1;
        a.tied = same > 0;
    }
    if (g_round.winnerId != kNone) u.winnerName = NameOf(g_round.winnerId);
    if (g_round.mode == kFfa && g_round.winnerTeam == 2)
        for (const UiRow& r : u.rows)
            if (r.place == 1) u.drawNames += (u.drawNames.empty() ? "" : ", ") + r.name;
    // The final standings, once per round, 1.5 s into the results (the table message has arrived by then on clients).
    {
        static uint16_t s_loggedRound = 0xFFFF;
        static DWORD s_resultsAt = 0;
        if (g_round.state != kResults) s_resultsAt = 0;
        else if (!s_resultsAt) s_resultsAt = GetTickCount();
        if (s_resultsAt && GetTickCount() - s_resultsAt > 1500 && s_loggedRound != g_round.roundId) {
            s_loggedRound = g_round.roundId;
            std::string line;
            for (const UiRow& r : u.rows) {
                char b[96];
                snprintf(b, sizeof(b), "%s%d %s %d/%d%s; ", r.tied ? "=" : "", r.place, r.name.c_str(), r.kills, r.deaths,
                         g_round.mode == kTdm ? (r.team == 0 ? " red" : r.team == 1 ? " blue" : " -") : "");
                line += b;
            }
            Log("pvpmodes: standings round %u (%s): winner %s, team %u, score %d:%d, wave %u, horde won %d | %s", g_round.roundId,
                kModeTitle[g_round.mode], g_round.winnerId != kNone ? NameOf(g_round.winnerId).c_str() : "-", g_round.winnerTeam,
                g_round.teamScore[0], g_round.teamScore[1], g_round.wave, g_round.hordeWon ? 1 : 0, line.c_str());
        }
    }
    std::lock_guard<std::mutex> lk(g_uiLock);
    g_ui = std::move(u);
    if (!g_uiSetFresh) {
        g_uiSet = g_set;
        g_uiSetFresh = true;
    }
}

// ---- Wire --------------------------------------------------------------------------------------------
void SendRound(uint8_t to = kToAll) {
    if (!IsNetActive()) return;
    RoundMsg m{};
    m.ver = kWire;
    m.mode = g_round.mode;
    m.state = g_round.state;
    m.flags = static_cast<uint8_t>((g_round.ff ? kFlagFF : 0) | (g_round.hostServer ? kFlagHostServer : 0) |
                                   (g_round.endTick ? kFlagTimer : 0) | (g_round.waveActive ? kFlagWaveActive : 0) |
                                   (g_round.hordeWon ? kFlagHordeWon : 0));
    m.roundId = g_round.roundId;
    m.killLimit = g_round.killLimit;
    m.timeLimitSec = g_round.timeLimitSec;
    m.remainingMs = Remaining(g_round.endTick);
    m.intermissionMs = Remaining(g_round.intermissionEnd);
    m.wave = g_round.wave;
    m.hordeWaves = g_round.hordeWaves;
    m.hordeAlive = g_round.hordeAlive;
    m.winnerId = g_round.winnerId;
    m.hordeKills = g_round.hordeKills;
    m.reserved[0] = g_round.directorMoves;
    m.hordeLeft = g_round.hordeLeft;
    m.teamScore[0] = static_cast<int16_t>(g_round.teamScore[0]);
    m.teamScore[1] = static_cast<int16_t>(g_round.teamScore[1]);
    m.winnerTeam = g_round.winnerTeam;
    m.pvpHealth10 = static_cast<uint8_t>(g_round.pvpHealth / 10);
    SendMsg(kMsgRound, &m, sizeof(m), to, true);
}

void SendTable(uint8_t to = kToAll) {
    if (!IsNetActive()) return;
    TableMsg t{};
    t.ver = kWire;
    for (auto& [id, p] : g_players) {
        if (t.n >= kMaxTable) break;
        t.e[t.n++] = TableEntry{id, p.team, static_cast<uint8_t>((p.present ? 1 : 0) | (p.dead ? 2 : 0)), 0,
                                static_cast<int16_t>(p.kills), static_cast<int16_t>(p.deaths)};
    }
    SendMsg(kMsgTable, &t, 2 + t.n * sizeof(TableEntry), to, true);
}

// FFA/TDM: every player has the same max health (LAN request: 200). The player's own MaxHealth
// (upgrades) is kept and put back when the arena ends. Checked every frame: upgrades or the game
// may rewrite MaxHealth.
float g_savedMaxHp = 0.f;
void* g_savedMaxPawn = nullptr;
float g_savedMaxEve = 0.f;
void* g_savedMaxEvePawn = nullptr;
// ---- Horde ADAM shop (prototype, [Match] HordeAdamShop=1) ----------------------------------------------------
// Each copy keeps its own ADAM for the match: 40 for every wave the team clears (the intermission timer reaches
// every copy through the round state, so no new message). Between waves (intermission) a player buys with
// "!horde buy health" (60 ADAM: +25 max health, filled) or "!horde buy refill" (25 ADAM: full health and EVE).
// Copies driven by autocombat buy health on their own when they can. Purchases are local stats, like the base
// HordeHealth, and reset with the match. See docs/overnight-2026-12-21.md "ADAM buys".
struct AdamShop {
    uint16_t wave = 0;    // last wave paid for
    int adam = 0;
    int healthBonus = 0;  // added to HordeHealth
    int eveBonus = 0;     // added to the player's own MaxBioAmmo
    float eveBase = 0.f;  // own MaxBioAmmo before the first EVE buy (restored after the match)
    void* evePawn = nullptr;
    int buys = 0;
    std::vector<std::string> tonics;  // bought this match (class names)
    std::vector<std::string> failed;  // bots: tonics that could not be equipped (not tried again this match)
    bool wasBetween = false;
} g_adam;
constexpr int kAdamPerWave = 40, kAdamHealthCost = 60, kAdamHealthStep = 25, kAdamRefillCost = 25, kAdamMaxBonus = 200;
constexpr int kAdamEveCost = 50, kAdamEveStep = 20, kAdamEveMax = 100;
// The shop window (render thread reads, game thread writes; g_uiLock).
struct ShopItem {
    std::string id;     // "health", "eve", "refill", "tonic:<Class>"
    std::string label;  // shown
    std::string note;   // second column (effect / "owned" / why not)
    int price = 0;
    bool canBuy = false;
};
struct ShopUi {
    bool available = false;  // between waves, alive, shop on
    int adam = 0;
    DWORD closesInMs = 0;
    std::vector<ShopItem> items;
    std::string last;        // last purchase result
};
ShopUi g_shopUi;
std::atomic<bool> g_shopOpen{false};
std::atomic<bool> g_shopAvailable{false};
std::string g_shopLast;
std::vector<std::pair<std::string, std::string>> g_shopTonics;  // (class, label) offered on this map
std::string g_shopTonicsMap;

std::string TonicLabel(const std::string& cls) {
    std::string base = cls, tier;
    for (const char* t : {"Three", "Two"}) {
        const size_t n = strlen(t);
        if (base.size() > n && base.compare(base.size() - n, n, t) == 0) {
            tier = !strcmp(t, "Three") ? " III" : " II";
            base.resize(base.size() - n);
            break;
        }
    }
    std::string out;
    for (size_t i = 0; i < base.size(); ++i) {
        if (i && isupper(static_cast<unsigned char>(base[i])) && !isupper(static_cast<unsigned char>(base[i - 1]))) out += ' ';
        out += base[i];
    }
    return out + tier;
}
// Plasmid families of HordeShopPlasmids: the tiers this map has loaded, lowest first.
std::vector<std::vector<std::string>> g_shopPlasmidTiers;
std::string g_shopPlasmidMap;
void BuildShopPlasmids() {
    const std::string map = CurrentMapName();
    if (map == g_shopPlasmidMap && !g_shopPlasmidTiers.empty()) return;
    g_shopPlasmidMap = map;
    g_shopPlasmidTiers.clear();
    std::string list = g_set.shopPlasmids, log;
    for (char& c : list)
        if (c == ';' || c == ' ') c = ',';
    size_t pos = 0;
    while (pos <= list.size()) {
        const size_t e = list.find(',', pos);
        const std::string fam = list.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
        pos = e == std::string::npos ? list.size() + 1 : e + 1;
        if (fam.empty()) continue;
        std::vector<std::string> tiers;
        for (const char* t : {"", "Two", "Three"}) {
            const std::string c = fam + t;
            void* cls = FindLoadedClass(c.c_str());
            if (cls && ClassIsAbstract(cls) != 1 && ClassDerives(cls, "ActivePlasmid")) tiers.push_back(c);
        }
        log += " " + fam + "[";
        for (auto& t : tiers) log += (t == tiers[0] ? "" : " ") + t;
        log += "]";
        if (!tiers.empty()) g_shopPlasmidTiers.push_back(tiers);
    }
    Log("pvpmodes: adam shop on %s: plasmid tiers loaded:%s", map.c_str(), log.c_str());
}
// The next plasmid step of a family for the local player: class, price, "new"/"upgrade"; empty class = nothing left.
struct PlasmidOffer {
    std::string cls, owned;
    int price = 0;
    bool upgrade = false;
};
PlasmidOffer NextPlasmidOffer(const std::vector<std::string>& tiers) {
    PlasmidOffer o;
    o.owned = LoadoutPlasmidOfFamily(tiers[0].c_str());
    int have = -1;
    for (size_t i = 0; i < tiers.size(); ++i)
        if (!_stricmp(tiers[i].c_str(), o.owned.c_str())) have = static_cast<int>(i);
    if (o.owned.empty()) {
        int owned = 0;  // track 1 has 6 slots: no new plasmid once they are full
        for (auto& t : g_shopPlasmidTiers) owned += !LoadoutPlasmidOfFamily(t[0].c_str()).empty();
        if (owned >= 6) {
            o.owned = "slots full";
            return o;
        }
        o.cls = tiers[0];
        o.price = g_set.shopPlasmidPrice;
    } else if (have >= 0 && have + 1 < static_cast<int>(tiers.size())) {
        o.cls = tiers[have + 1];
        o.upgrade = true;
        o.price = have + 1 >= 2 ? g_set.shopUpgradePrice * 4 / 3 : g_set.shopUpgradePrice;
    }
    return o;
}
// The tonic families of HordeShopTonics, each at the best tier this map has loaded (SeekFree: designer tiers come with
// the map, base tiers live in ShockGame and are always there).
void BuildShopTonics() {
    const std::string map = CurrentMapName();
    if (map == g_shopTonicsMap && !g_shopTonics.empty()) return;
    g_shopTonicsMap = map;
    g_shopTonics.clear();
    std::string list = g_set.shopTonics, missing;
    for (char& c : list)
        if (c == ';' || c == ' ') c = ',';
    size_t pos = 0;
    while (pos <= list.size()) {
        const size_t e = list.find(',', pos);
        const std::string fam = list.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
        pos = e == std::string::npos ? list.size() + 1 : e + 1;
        if (fam.empty()) continue;
        bool got = false;
        for (const char* t : {"Three", "Two", ""}) {
            const std::string c = fam + t;
            void* cls = FindLoadedClass(c.c_str());
            if (cls && ClassIsAbstract(cls) != 1 &&
                (ClassDerives(cls, "WeaponPlasmid") || ClassDerives(cls, "PhysicalPlasmid") || ClassDerives(cls, "EngineeringPlasmid"))) {
                g_shopTonics.push_back({c, TonicLabel(c)});
                got = true;
                break;
            }
        }
        if (!got) missing += " " + fam;
    }
    std::string have;
    for (auto& [c, l] : g_shopTonics) have += " " + c;
    Log("pvpmodes: adam shop on %s: %u tonics:%s%s%s", map.c_str(), static_cast<unsigned>(g_shopTonics.size()), have.c_str(),
        missing.empty() ? "" : "; not loaded here:", missing.c_str());
}
void LogStats(const char* when) {
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn) return;
    Log("pvpmodes: stats (%s): health %.0f / max %.0f (upgrade bonus %.0f), EVE %.0f / max %.0f (upgrade bonus %.0f)", when,
        Health(lp.pawn), FloatProp(lp.pawn, "MaxHealth", -1.f), FloatProp(lp.pawn, "UpgradedHealthBonus", -1.f),
        FloatProp(lp.pawn, "BioAmmo", -1.f), FloatProp(lp.pawn, "MaxBioAmmo", -1.f), FloatProp(lp.pawn, "UpgradedBioAmmoBonus", -1.f));
}
void EnforcePvpHealth() {
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn || ServerModeActive()) return;
    // Horde: everyone starts at the same max health (HordeHealth, 100), not what each copy's save has; EVE stays
    // the player's own. Later: ADAM buys between waves raise it.
    const bool horde = g_round.mode == kHorde && g_set.hordeHealth > 0 &&
                       (g_round.state == kWarmup || g_round.state == kCountdown || g_round.state == kMatch);
    const bool on = horde || (PvpModesArenaActive() && g_round.pvpHealth > 0);
    const float target = static_cast<float>(horde ? g_set.hordeHealth + (g_set.adamShop ? g_adam.healthBonus : 0) : g_round.pvpHealth);
    const float maxHp = FloatProp(lp.pawn, "MaxHealth", 0.f);
    if (on) {
        if (maxHp <= 0.f || maxHp >= 100000.f) return;
        if (maxHp != target) {
            // A raise by an ADAM buy is not the player's own max: keep the saved one (test 03:57: "own 100").
            static float lastTarget = 0.f;
            const bool ours = maxHp == lastTarget && g_savedMaxHp > 0.f;
            lastTarget = target;
            if (!ours && (g_savedMaxPawn != lp.pawn || g_savedMaxHp <= 0.f)) {
                g_savedMaxHp = maxHp;
                g_savedMaxPawn = lp.pawn;
            }
            SetFloatProp(lp.pawn, "MaxHealth", target);
            // A raised max adds the difference now (user 2026-12-22: "the bar went up but the actual health pool
            // stayed at 100" after `pvpcfg health 250` mid-match).
            const float hp = Health(lp.pawn);
            if (target > maxHp && hp > 0.f) SetFloatProp(lp.pawn, "Health", (std::min)(target, hp + (target - maxHp)));
            Log("pvpmodes: %s max health %.0f (own %.0f kept for later), health %.0f -> %.0f", horde ? "Horde" : "PvP", target,
                g_savedMaxHp, hp, Health(lp.pawn));
        }
        if (Health(lp.pawn) > target) SetFloatProp(lp.pawn, "Health", target);
        if (horde) return;  // EVE: the player's own in Horde
        // User 2026-12-22 ("one of the bots has more hp / the bar is bigger"): campaign Health/EVE upgrades come
        // from each copy's save (own max health 200 on all 4 here). Same EVE max for everyone too.
        const float eveTarget = 35.f;  // the no-upgrade EVE max (all 4 copies at 35 in the 12:25 dump)
        const float maxEve = FloatProp(lp.pawn, "MaxBioAmmo", 0.f);
        if (maxEve > 0.f && maxEve != eveTarget) {
            if (g_savedMaxEvePawn != lp.pawn || g_savedMaxEve <= 0.f) g_savedMaxEve = maxEve, g_savedMaxEvePawn = lp.pawn;
            SetFloatProp(lp.pawn, "MaxBioAmmo", eveTarget);
            Log("pvpmodes: PvP max EVE %.0f (own %.0f kept for later)", eveTarget, g_savedMaxEve);
        }
        if (FloatProp(lp.pawn, "BioAmmo", 0.f) > eveTarget) SetFloatProp(lp.pawn, "BioAmmo", eveTarget);
    } else if (g_savedMaxEve > 0.f && g_savedMaxEvePawn == lp.pawn && maxHp > 0.f) {
        SetFloatProp(lp.pawn, "MaxBioAmmo", g_savedMaxEve);
        Log("pvpmodes: max EVE back to %.0f", g_savedMaxEve);
        g_savedMaxEve = 0.f;
        g_savedMaxEvePawn = nullptr;
    }
    if (!on && g_savedMaxHp > 0.f) {
        if (g_savedMaxPawn == lp.pawn && maxHp > 0.f) {
            SetFloatProp(lp.pawn, "MaxHealth", g_savedMaxHp);
            Log("pvpmodes: max health back to %.0f", g_savedMaxHp);
        }
        g_savedMaxHp = 0.f;
        g_savedMaxPawn = nullptr;
    }
}

// Countdown: players can look around but not move (LAN request). GroundSpeed/JumpZ zeroed and put
// back when the countdown ends (only if still zero: a stun may have its own saved values).
struct CountdownHold {
    void* pawn = nullptr;
    float ground = 0.f, jump = 0.f;
} g_hold;
void EnforceCountdownHold() {
    LocalPlayer lp = ReadLocalPlayer();
    const bool want = g_round.mode != kOff && g_round.state == kCountdown && lp.pawn && !ServerModeActive();
    if (want && g_hold.pawn != lp.pawn) {
        if (g_hold.pawn) g_hold = CountdownHold{};
        const float ground = FloatProp(lp.pawn, "GroundSpeed", 0.f), jump = FloatProp(lp.pawn, "JumpZ", 0.f);
        if (ground <= 0.f) return;  // already held by something else (stun): try next frame
        g_hold.pawn = lp.pawn;
        g_hold.ground = ground;
        g_hold.jump = jump;
        SetFloatProp(lp.pawn, "GroundSpeed", 0.f);
        SetFloatProp(lp.pawn, "JumpZ", 0.f);
        Log("pvpmodes: countdown: movement held (speed %.0f, jump %.0f)", ground, jump);
    } else if (!want && g_hold.pawn) {
        if (lp.pawn == g_hold.pawn) {
            if (FloatProp(lp.pawn, "GroundSpeed", -1.f) == 0.f) SetFloatProp(lp.pawn, "GroundSpeed", g_hold.ground);
            if (FloatProp(lp.pawn, "JumpZ", -1.f) == 0.f) SetFloatProp(lp.pawn, "JumpZ", g_hold.jump);
            Log("pvpmodes: countdown over: movement released");
        }
        g_hold = CountdownHold{};
    }
}

void HealLocal() {
    EnforcePvpHealth();
    LocalPlayer lp = ReadLocalPlayer();
    if (!lp.pawn || ServerModeActive()) return;
    const float hp = Health(lp.pawn);
    const float maxHp = FloatProp(lp.pawn, "MaxHealth", 0.f);
    if (hp > 0.f && maxHp > 0.f && maxHp < 100000.f && hp < maxHp) {
        SetFloatProp(lp.pawn, "Health", maxHp);
        Log("pvpmodes: health reset %.0f -> %.0f", hp, maxHp);
    }
}

bool AdamBuy(const char* what) {
    LocalPlayer lp = ReadLocalPlayer();
    if (!g_set.adamShop || g_round.mode != kHorde || g_round.state != kMatch) {
        Log("pvpmodes: adam: no shop now (HordeAdamShop=%d, Horde match running: %d)", g_set.adamShop,
            g_round.mode == kHorde && g_round.state == kMatch);
        return false;
    }
    if (!lp.pawn || Health(lp.pawn) <= 0.f) {
        Log("pvpmodes: adam: dead players cannot buy");
        return false;
    }
    if (!g_round.intermissionEnd) {
        Log("pvpmodes: adam: shop opens between waves");
        return false;
    }
    if (!_stricmp(what, "health")) {
        if (g_adam.adam < kAdamHealthCost || g_adam.healthBonus >= kAdamMaxBonus) {
            Log("pvpmodes: adam: health costs %d (have %d), bonus %d of %d", kAdamHealthCost, g_adam.adam, g_adam.healthBonus,
                kAdamMaxBonus);
            return false;
        }
        g_adam.adam -= kAdamHealthCost;
        g_adam.healthBonus += kAdamHealthStep;
        ++g_adam.buys;
        EnforcePvpHealth();  // raises MaxHealth and adds the difference
        HealLocal();
        Log("pvpmodes: adam: bought +%d max health -> max %d, %d ADAM left", kAdamHealthStep,
            g_set.hordeHealth + g_adam.healthBonus, g_adam.adam);
        return true;
    }
    if (!_stricmp(what, "eve")) {
        if (g_adam.adam < kAdamEveCost || g_adam.eveBonus >= kAdamEveMax) {
            Log("pvpmodes: adam: EVE costs %d (have %d), bonus %d of %d", kAdamEveCost, g_adam.adam, g_adam.eveBonus, kAdamEveMax);
            return false;
        }
        const float mx = FloatProp(lp.pawn, "MaxBioAmmo", 0.f);
        if (!(mx > 0.f && mx < 10000.f)) return false;
        if (g_adam.evePawn != lp.pawn || g_adam.eveBase <= 0.f) {
            g_adam.eveBase = mx - static_cast<float>(g_adam.eveBonus);
            g_adam.evePawn = lp.pawn;
        }
        g_adam.adam -= kAdamEveCost;
        g_adam.eveBonus += kAdamEveStep;
        ++g_adam.buys;
        SetFloatProp(lp.pawn, "MaxBioAmmo", g_adam.eveBase + static_cast<float>(g_adam.eveBonus));
        SetFloatProp(lp.pawn, "BioAmmo", g_adam.eveBase + static_cast<float>(g_adam.eveBonus));
        Log("pvpmodes: adam: bought +%d max EVE -> max %.0f, %d ADAM left", kAdamEveStep, FloatProp(lp.pawn, "MaxBioAmmo", -1.f),
            g_adam.adam);
        return true;
    }
    if (!_strnicmp(what, "plasmid:", 8)) {
        const std::string cls = what + 8;
        BuildShopPlasmids();
        PlasmidOffer offer;
        for (auto& tiers : g_shopPlasmidTiers) {
            PlasmidOffer o = NextPlasmidOffer(tiers);
            if (!_stricmp(o.cls.c_str(), cls.c_str())) offer = o;
        }
        if (offer.cls.empty()) {
            Log("pvpmodes: adam: plasmid %s is not on offer now (owned, not loaded here, or not the next tier)", cls.c_str());
            return false;
        }
        if (g_adam.adam < offer.price) {
            Log("pvpmodes: adam: %s %s costs %d (have %d)", offer.upgrade ? "upgrade" : "plasmid", cls.c_str(), offer.price,
                g_adam.adam);
            return false;
        }
        std::string msg;
        if (!LoadoutHordeSetPlasmid(offer.cls.c_str(), msg)) {
            Log("pvpmodes: adam: plasmid %s not bought: %s", cls.c_str(), msg.c_str());
            g_shopLast = TonicLabel(cls) + ": " + msg;
            return false;
        }
        g_adam.adam -= offer.price;
        ++g_adam.buys;
        Log("pvpmodes: adam: bought %s %s (%s%s), %d ADAM left", offer.upgrade ? "upgrade" : "plasmid", offer.cls.c_str(),
            msg.c_str(), offer.owned.empty() ? "" : (", was " + offer.owned).c_str(), g_adam.adam);
        return true;
    }
    if (!_strnicmp(what, "tonic:", 6) || !_strnicmp(what, "tonic ", 6)) {
        const std::string cls = what + 6;
        BuildShopTonics();
        bool offered = false;
        for (auto& [c, l] : g_shopTonics) offered |= !_stricmp(c.c_str(), cls.c_str());
        if (!offered) {
            Log("pvpmodes: adam: tonic %s is not offered on this map", cls.c_str());
            return false;
        }
        if (g_adam.adam < g_set.shopTonicPrice) {
            Log("pvpmodes: adam: tonic %s costs %d (have %d)", cls.c_str(), g_set.shopTonicPrice, g_adam.adam);
            return false;
        }
        std::string msg;
        if (!LoadoutBuyTonic(cls.c_str(), msg)) {
            Log("pvpmodes: adam: tonic %s not bought: %s", cls.c_str(), msg.c_str());
            g_shopLast = TonicLabel(cls) + ": " + msg;
            return false;
        }
        g_adam.adam -= g_set.shopTonicPrice;
        g_adam.tonics.push_back(cls);
        ++g_adam.buys;
        Log("pvpmodes: adam: bought tonic %s (%s), %d ADAM left", cls.c_str(), msg.c_str(), g_adam.adam);
        return true;
    }
    if (!_stricmp(what, "refill")) {
        if (g_adam.adam < kAdamRefillCost) {
            Log("pvpmodes: adam: refill costs %d (have %d)", kAdamRefillCost, g_adam.adam);
            return false;
        }
        g_adam.adam -= kAdamRefillCost;
        ++g_adam.buys;
        HealLocal();
        const float maxEve = FloatProp(lp.pawn, "MaxBioAmmo", 0.f);
        if (maxEve > 0.f && maxEve < 10000.f) SetFloatProp(lp.pawn, "BioAmmo", maxEve);
        Log("pvpmodes: adam: bought a refill (health %.0f, EVE %.0f), %d ADAM left", Health(lp.pawn),
            FloatProp(lp.pawn, "BioAmmo", -1.f), g_adam.adam);
        return true;
    }
    Log("pvpmodes: adam: %d ADAM, +%d max health, +%d max EVE, %u tonics bought; buy health (%d) | eve (%d) | refill (%d) | "
        "tonic:<Class> (%d)",
        g_adam.adam, g_adam.healthBonus, g_adam.eveBonus, static_cast<unsigned>(g_adam.tonics.size()), kAdamHealthCost,
        kAdamEveCost, kAdamRefillCost, g_set.shopTonicPrice);
    return false;
}
// Every copy, each frame: earn ADAM at each cleared wave; the shop window; autocombat copies buy on their own.
void RestoreAdamEve() {
    if (g_adam.eveBonus <= 0 || g_adam.eveBase <= 0.f) return;
    LocalPlayer lp = ReadLocalPlayer();
    if (lp.pawn && lp.pawn == g_adam.evePawn) {
        SetFloatProp(lp.pawn, "MaxBioAmmo", g_adam.eveBase);
        if (FloatProp(lp.pawn, "BioAmmo", 0.f) > g_adam.eveBase) SetFloatProp(lp.pawn, "BioAmmo", g_adam.eveBase);
        Log("pvpmodes: adam: max EVE back to %.0f (match over)", g_adam.eveBase);
    }
}
void AdamShopFrame() {
    if (!g_set.adamShop || g_round.mode != kHorde || g_round.state != kMatch) {
        if (g_adam.wave || g_adam.adam || g_adam.healthBonus || g_adam.eveBonus || !g_adam.tonics.empty()) {
            RestoreAdamEve();  // tonics: loadout's restore removes what was not in the snapshot
            g_adam = AdamShop{};
        }
        if (g_shopAvailable.exchange(false)) {
            g_shopOpen = false;
            RefreshUiCapture();
        }
        return;
    }
    // Paid when a wave is cleared (the intermission opens), so it can be spent in that same intermission.
    const bool between = g_round.intermissionEnd != 0;
    if (between && g_round.wave >= 1 && g_round.wave != g_adam.wave) {
        g_adam.wave = g_round.wave;
        g_adam.adam += kAdamPerWave;
        Log("pvpmodes: adam: wave %u cleared: +%d ADAM -> %d", g_round.wave, kAdamPerWave, g_adam.adam);
    }
    LocalPlayer lp = ReadLocalPlayer();
    const bool alive = lp.pawn && Health(lp.pawn) > 0.f;
    const bool avail = between && alive;
    const bool opened = avail && !g_adam.wasBetween;
    g_adam.wasBetween = avail;
    g_shopAvailable = avail;
    if (!avail) g_shopOpen = false;
    const bool bot = AutoCombatEnabled();
    if (opened) {
        BuildShopTonics();
        BuildShopPlasmids();
        if (g_set.shopAutoOpen && !bot) g_shopOpen = true;
    }
    static bool capShown = false;  // the window takes game input like the MP menu (menu.cpp UpdateCapture)
    if (PvpModesShopVisible() != capShown) {
        capShown = !capShown;
        RefreshUiCapture();
        Log("pvpmodes: adam shop window %s", capShown ? "shown (game input captured)" : "hidden");
    }
    static DWORD nextAuto = 0, nextUi = 0;
    const DWORD now = GetTickCount();
    if (bot && avail && static_cast<int32_t>(now - nextAuto) >= 0) {
        // Bots: health first, then the tonic list in order, then EVE.
        nextAuto = now + 2000;
        // Bots: two health buys first, then one tonic per family in list order, then health and EVE.
        bool done = false;
        if (g_adam.healthBonus < 2 * kAdamHealthStep && g_adam.adam >= kAdamHealthCost) done = AdamBuy("health");
        // Then plasmids: new ones first, then upgrades.
        for (int pass = 0; pass < 2 && !done && g_adam.healthBonus >= 2 * kAdamHealthStep; ++pass)
            for (auto& tiers : g_shopPlasmidTiers) {
                const PlasmidOffer o = NextPlasmidOffer(tiers);
                if (o.cls.empty() || o.upgrade != (pass == 1) || g_adam.adam < o.price ||
                    std::find(g_adam.failed.begin(), g_adam.failed.end(), o.cls) != g_adam.failed.end())
                    continue;
                done = AdamBuy(("plasmid:" + o.cls).c_str());
                if (!done) g_adam.failed.push_back(o.cls);
                break;
            }
        if (!done && g_adam.healthBonus >= 2 * kAdamHealthStep)
            for (auto& [c, l] : g_shopTonics) {
                if (g_adam.adam < g_set.shopTonicPrice) break;
                if (std::find(g_adam.tonics.begin(), g_adam.tonics.end(), c) != g_adam.tonics.end() ||
                    std::find(g_adam.failed.begin(), g_adam.failed.end(), c) != g_adam.failed.end() || LoadoutTonicEquipped(c.c_str()))
                    continue;
                done = AdamBuy(("tonic:" + c).c_str());
                if (!done) g_adam.failed.push_back(c);  // could not be equipped: do not try it again this match
                break;
            }
        if (!done && g_adam.adam >= kAdamHealthCost && g_adam.healthBonus < kAdamMaxBonus) done = AdamBuy("health");
        if (!done && g_adam.adam >= kAdamEveCost && g_adam.eveBonus < kAdamEveMax) AdamBuy("eve");
    }
    // Window contents, 5 times a second while it can be open.
    if (avail && static_cast<int32_t>(now - nextUi) >= 0) {
        nextUi = now + 200;
        ShopUi u;
        u.available = true;
        u.adam = g_adam.adam;
        u.closesInMs = Remaining(g_round.intermissionEnd);
        u.last = g_shopLast;
        auto add = [&](const std::string& id, const std::string& label, const std::string& note, int price, bool ok) {
            u.items.push_back(ShopItem{id, label, note, price, ok && g_adam.adam >= price});
        };
        add("health", "Health upgrade", "+" + std::to_string(kAdamHealthStep) + " max health (" +
                                            std::to_string(g_set.hordeHealth + g_adam.healthBonus) + " now)",
            kAdamHealthCost, g_adam.healthBonus < kAdamMaxBonus);
        add("eve", "EVE upgrade", "+" + std::to_string(kAdamEveStep) + " max EVE (bought +" + std::to_string(g_adam.eveBonus) + ")",
            kAdamEveCost, g_adam.eveBonus < kAdamEveMax);
        add("refill", "Refill", "full health and EVE now", kAdamRefillCost, true);
        for (auto& tiers : g_shopPlasmidTiers) {
            const PlasmidOffer o = NextPlasmidOffer(tiers);
            if (o.cls.empty() && o.owned == "slots full")
                add("plasmid:" + tiers[0], "Plasmid: " + TonicLabel(tiers[0]), "all 6 plasmid slots used", 0, false);
            else if (o.cls.empty())
                add("plasmid:" + tiers.back(), "Plasmid: " + TonicLabel(tiers.back()), "equipped (top tier here)", 0, false);
            else
                add("plasmid:" + o.cls, (o.upgrade ? "Upgrade: " : "Plasmid: ") + TonicLabel(o.cls),
                    o.upgrade ? "replaces " + TonicLabel(o.owned) : "new plasmid for this match", o.price, true);
        }
        for (auto& [c, l] : g_shopTonics) {
            const bool owned = std::find(g_adam.tonics.begin(), g_adam.tonics.end(), c) != g_adam.tonics.end() ||
                               LoadoutTonicEquipped(c.c_str());
            add("tonic:" + c, "Tonic: " + l, owned ? "equipped" : "gene tonic for this match", g_set.shopTonicPrice, !owned);
        }
        std::lock_guard<std::mutex> lk(g_uiLock);
        g_shopUi = std::move(u);
    }
}

// Every machine: react to the round entering a new state.
DWORD g_matchStartTick = 0, g_matchLasted = 0;
void OnLocalRoundChange() {
    if (g_round.roundId == g_seenRound && g_round.state == g_seenState) return;
    if (g_round.state == kMatch && (g_seenState != kMatch || g_round.roundId != g_seenRound)) g_matchStartTick = GetTickCount();
    if (g_round.state == kResults && g_seenState == kMatch && g_matchStartTick) g_matchLasted = GetTickCount() - g_matchStartTick;
    const uint8_t prev = g_seenState;
    const bool newRound = g_round.roundId != g_seenRound;
    g_seenRound = g_round.roundId;
    g_seenState = g_round.state;
    Log("pvpmodes: round %u %s -> %s (%s)", g_round.roundId, kStateName[prev < kStates ? prev : 0],
        kStateName[g_round.state < kStates ? g_round.state : 0], kModeName[g_round.mode < kModes ? g_round.mode : 0]);
    // Host (also a server copy without a player): pick everyone's match spawn (arena.cpp).
    if (g_round.state == kCountdown && (prev != kCountdown || newRound) && IsHost() &&
        (g_round.mode == kFfa || g_round.mode == kTdm))
        ArenaAssignMatchSpawns();
    if (g_round.mode == kOff || ServerModeActive()) return;
    if (g_round.state == kCountdown && (prev != kCountdown || newRound)) {
        HealLocal();
    } else if (g_round.state == kMatch && prev != kMatch) {
        HealLocal();
        LogStats("match start");
    }
}

// ---- Host: players, teams --------------------------------------------------------------------------
std::vector<uint8_t> PresentIds() {
    std::vector<uint8_t> out;
    if (!ServerModeActive()) out.push_back(LocalPlayerId());
    const std::string map = CurrentMapName();
    for (auto& r : RemotePlayers())
        if (r.map == map) out.push_back(r.id);
    return out;
}

int TeamSize(uint8_t team) {
    int n = 0;
    for (auto& [id, p] : g_players)
        if (p.present && p.team == team) ++n;
    return n;
}

bool HostBotsInPlay();
bool IsBotIdFwd(uint8_t id);
void AssignTeams() {
    if (g_round.mode != kTdm) return;
    if (HostBotsInPlay()) {  // humans (Red) vs bots (Blue)
        for (auto& [id, p] : g_players) {
            if (!p.present) continue;
            const uint8_t t = IsBotIdFwd(id) ? 1 : 0;
            if (p.team == t) continue;
            p.team = t;
            Log("pvpmodes: %s joins team %s (humans vs bots)", NameOf(id).c_str(), kTeamName[t]);
            g_dirtyTable = true;
        }
        return;
    }
    for (auto& [id, p] : g_players) {
        if (!p.present || p.team <= 1) continue;
        const int a = TeamSize(0), b = TeamSize(1);
        p.team = a < b ? 0 : b < a ? 1 : (g_round.teamScore[0] <= g_round.teamScore[1] ? 0 : 1);
        Log("pvpmodes: %s joins team %s", NameOf(id).c_str(), kTeamName[p.team]);
        g_dirtyTable = true;
    }
}

void Rebalance() {
    if (g_round.mode != kTdm || HostBotsInPlay()) return;
    for (int guard = 0; guard < 16; ++guard) {
        const int a = TeamSize(0), b = TeamSize(1);
        if (abs(a - b) <= 1) return;
        const uint8_t big = a > b ? 0 : 1;
        // Move the latest joiner of the bigger team.
        uint8_t pick = kNone;
        DWORD latest = 0;
        for (auto& [id, p] : g_players)
            if (p.present && p.team == big && (pick == kNone || p.joinTick >= latest)) {
                pick = id;
                latest = p.joinTick;
            }
        if (pick == kNone) return;
        g_players[pick].team = static_cast<uint8_t>(1 - big);
        Log("pvpmodes: rebalance: %s -> team %s", NameOf(pick).c_str(), kTeamName[1 - big]);
        g_dirtyTable = true;
    }
}

// ---- Host: Horde -------------------------------------------------------------------------------------
// Enemy classes (research, see the header of this section's LAN notes):
//  - Splicer classes are cooked into each map ("ShockAIClasses.Spawned*", designer subclasses of the
//    ShockAI script classes). The ShockAI bases (MeleeThug, RangedAggressorPistol, ...) are abstract
//    (class flag 1 in ShockAI.u): SpawnActor returns null for them. Only Spawned* classes spawn.
//  - 2-SubBay cooks SpawnedRangedAggressorPistol and SpawnedGrenadier, no melee class, and none of the
//    melee thug clips (ME_*) or AI melee weapon models (WP_AI_Wrench / WP_AI_Pipe). There are no
//    loose packages to load them from (ContentBaked holds only maps), and the map-internal packages
//    (ShockAIClasses, AggressorBabyJane) already exist in memory under the same names, so another
//    map's copy cannot be loaded beside them.
//  - So where no real melee class is spawnable, a "brawler" is used: a spawnable ranged Splicer whose
//    gun is taken away right after it spawns (RangedWeapon/RangedWeaponClass cleared, bHasRangedAttack
//    and bPrefersRangedAttack off). It keeps its own AI melee weapon (RangedAggressorPistolMeleeWeapon:
//    PI_AttackMelee_A..D, cooked with the pistol clips), so it charges and strikes in melee. It shows
//    the player wrench model (WP_Wrench.WP_WrenchMesh, loaded on every map) in its gun hand.
//  - The Fontaine-skin variant is the HumanAtlas AI archetype (Spawning.ini in ConfigINI.IBF: AIType
//    SpawnedRangedAggressorPISTOL, Agg_Waders_Mesh, fontaine_shader, DamageResistanceSetName=
//    InvulnerableResistanceSet, no Health so the class default 150 stays). 2-SubBay loads it
//    (SpawningManager.LoadedAIArchetypes) and the engine picks a random loaded archetype of the
//    spawned class: about 1 spawn in 3 got it. Removed as before, also detected by its resistance set.
enum HordeKind { kKindMelee, kKindPistol, kKindHeavy };
const char* const kKindName[] = {"melee", "pistol", "heavy"};
struct HordeClass {
    void* cls;
    std::string name;  // class name; "<class>+brawler" for the melee variant
    int tier;
    int kind;
    bool brawler;
};
bool HordeClassesStale();  // cached class pointers no longer name their classes (defined with SpawnBot)
struct HordeEnemy {
    void* actor = nullptr;
    DWORD spawnTick = 0;
    DWORD contactTick = 0;  // spawn, last time within ContactDistance of a living player, or hit one
    // Shift 45: an enemy within 600 uu of an idle player but unable to reach him (behind a wall, under the floor, stuck
    // in geometry, AI idle) kept "contact" forever, so it was never rescued and wave 1 never ended (matrix and Shift 44
    // 1-Medical: 6 minutes, ended only by the logged clearwave). Contact also needs the enemy to move or hit a player.
    FVector anchor{};       // where it stood when it last moved 200 uu or more
    DWORD anchorTick = 0;   // when it got there
    DWORD hitTick = 0;      // last hit on a player
    int rescues = 0;        // stuck-enemy teleports so far (failed tries count too)
    DWORD nextTry = 0;      // no rescue before this tick
    DWORD forcedAt = 0;     // last AddForcedEnemy (horde director)
    FVector lastRescue{};   // where the last rescue put it (the next one avoids this spot)
    bool rescuedOnce = false;
    bool bigDaddy = false;  // hostile on sight: forced enemy from the first director pass
    bool bdForcedLogged = false;
    std::string path;       // RepWirePath (last-enemy markers on clients)
    std::string name;
};
struct HordeCandidate {
    std::string name;
    int kind;
    int abstract;  // ClassIsAbstract: 1/0/-1
    std::string note;  // empty = used
};
std::vector<HordeClass> g_hordeClasses;
std::vector<HordeCandidate> g_hordeCandidates;  // for !horde classes
std::set<std::string> g_hordeBad;               // class / entry names not used again on this map
std::map<std::string, int> g_hordeSpawnFails;
std::vector<HordeEnemy> g_hordeEnemies;
std::vector<FVector> g_navPoints;
FVector g_navLo{}, g_navHi{};  // bounds of g_navPoints (fell-out-of-the-world check)
bool g_navCapped = false;      // the nav scan hit its cap: the XY bounds may be partial (Z check only)
int g_hordeToSpawn = 0;
DWORD g_hordeNextSpawn = 0, g_hordeLastKill = 0, g_hordeLastScan = 0;
bool g_brawlerKeepGun = false;  // !horde brawler keep|destroy (keep: the gun actor stays as the wrench model)
constexpr uint8_t kMsgHordeVariant = 92;  // host -> all: a Horde enemy's variant (brawler) + resistance set
constexpr uint8_t kMsgHordeMarks = 93;    // host -> all: the last enemies of a wave (positions + host paths)
// Every actor the Horde spawner created on this map, and the ones Destroy did not delete at once.
struct HordeActorRef {
    void* actor;
    std::string name;
};
std::vector<HordeActorRef> g_hordeSpawned;
std::vector<HordeActorRef> g_hordeDeadPool;  // never touched again (no orders, rescue, markers, retire)
std::string g_hordeSpawnedMap;
bool InHordeDeadPool(const void* a) {
    for (auto& d : g_hordeDeadPool)
        if (d.actor == a) return true;  // address only: cheap; a reused address is just left alone too
    return false;
}
void NoteHordeSpawned(void* a, const std::string& name) {
    const std::string map = CurrentMapName();
    static uintptr_t s_lvlSwap4 = 0;  // same-map reloads too (see LevelSwapped)
    if (LevelSwapped(s_lvlSwap4) | (map != g_hordeSpawnedMap)) {
        g_hordeSpawned.clear();
        g_hordeDeadPool.clear();
        g_hordeSpawnedMap = map;
    }
    if (g_hordeSpawned.size() > 400) {  // prune the gone and the dead
        for (auto it = g_hordeSpawned.begin(); it != g_hordeSpawned.end();)
            if (ObjectName(it->actor) != it->name || Deleted(it->actor) || Health(it->actor) <= 0.f)
                it = g_hordeSpawned.erase(it);
            else
                ++it;
    }
    g_hordeSpawned.push_back(HordeActorRef{a, name});
}

bool HasI(const std::string& s, const char* sub) {
    std::string a = s, b = sub;
    for (auto& c : a) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    for (auto& c : b) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return a.find(b) != std::string::npos;
}

int KindOfName(const std::string& n) {
    if (HasI(n, "Melee") || HasI(n, "Thug")) return kKindMelee;
    if (HasI(n, "Pistol")) return kKindPistol;
    return kKindHeavy;
}

bool EntryBad(const HordeClass& c) { return g_hordeBad.count(c.name) || g_hordeBad.count(ObjectName(c.cls)); }

void LoadHordeClasses() {
    g_hordeClasses.clear();
    g_hordeCandidates.clear();
    std::set<void*> seen;
    for (const char* q : {"Spawned", "Aggressor", "Thug"}) {
        for (auto& full : FindLoadedClasses(q, 200)) {
            const std::string name = full.substr(full.find('.') + 1);
            // Curve test 2026-12-23: the tier-3/4 Splicers have their own class names (SpawnedGrenadier,
            // SpawnedMolotovGrenadier, SpawnedCeilingCrawler, SpawnedLifeDrainCeilingCrawler, SpawnedAssassin,
            // SpawnedMagicAssassin) and were never listed, so waves 8+ fell back to pistols and SMGs.
            static const char* const kNeed[] = {"Aggressor", "Thug",     "Splicer", "Houdini", "Spider",
                                                "Nitro",     "Leadhead", "Grenadier", "Crawler", "Assassin"};
            static const char* const kSkip[] = {"Protector", "Atlas", "Security", "Turret", "Camera", "Bot",
                                                "Gatherer", "Sister", "Controller", "Info", "Zone", "Manager", "Default"};
            bool need = false, skip = false;
            for (auto* k : kNeed) need |= HasI(name, k);
            for (auto* k : kSkip) skip |= HasI(name, k);
            if (!need || skip) continue;
            void* cls = FindLoadedClass(name.c_str());
            if (!cls || seen.count(cls)) continue;
            // LAN test: the name match also caught weapons, ammo, actions and effects. Only pawns.
            if (!ClassDerives(cls, "Aggressor") || ClassDerives(cls, "Protector")) continue;
            seen.insert(cls);
            const int abs = ClassIsAbstract(cls);
            const int kind = KindOfName(name);
            int tier = 2;
            if (HasI(name, "Melee") || HasI(name, "Thug") || HasI(name, "Pistol")) tier = 1;
            if (HasI(name, "Nitro") || HasI(name, "Grenad") || HasI(name, "Spider") || HasI(name, "Crawler")) tier = 3;
            if (HasI(name, "Houdini") || HasI(name, "Teleport") || HasI(name, "Assassin")) tier = 4;
            std::string note;
            if (abs == 1) note = "abstract base class (SpawnActor refuses it)";
            else if (name == "Aggressor" || name == "RangedAggressor") note = "base class";
            else if (g_hordeBad.count(name)) note = "failed earlier on this map";
            g_hordeCandidates.push_back(HordeCandidate{name, kind, abs, note});
            if (note.empty()) g_hordeClasses.push_back(HordeClass{cls, name, tier, kind, false});
        }
    }
    // Brawlers: every spawnable ranged Splicer class can fight in melee with its own AI melee weapon.
    bool realMelee = false;
    for (auto& c : g_hordeClasses) realMelee |= c.kind == kKindMelee;
    const size_t n = g_hordeClasses.size();
    for (size_t i = 0; i < n; ++i) {
        const HordeClass c = g_hordeClasses[i];
        if (!ClassDerives(c.cls, "RangedAggressor")) continue;
        HordeClass b{c.cls, c.name + "+brawler", 1, kKindMelee, true};
        std::string note = g_hordeBad.count(b.name) ? "failed earlier on this map" : "";
        g_hordeCandidates.push_back(HordeCandidate{
            b.name, kKindMelee, ClassIsAbstract(c.cls),
            note.empty() && realMelee ? "standby (used when the real melee classes fail)" : note});
        if (note.empty()) g_hordeClasses.push_back(b);
    }
    std::string list;
    for (auto& c : g_hordeClasses) list += c.name + "(" + kKindName[c.kind] + ",t" + std::to_string(c.tier) + ") ";
    std::string skipped;
    for (auto& c : g_hordeCandidates)
        if (!c.note.empty() && c.note.compare(0, 7, "standby") != 0) skipped += c.name + " [" + c.note + "] ";
    Log("pvpmodes: horde: %u enemy entries usable here (real melee class: %s): %s", static_cast<unsigned>(g_hordeClasses.size()),
        realMelee ? "yes" : g_set.hordeBrawlers ? "no, melee waves use brawlers" : "no; brawlers off ([Horde] Brawlers=0), melee waves use other classes", list.empty() ? "none (this map has no Splicer classes loaded)" : list.c_str());
    if (!skipped.empty()) Log("pvpmodes: horde: not used: %s", skipped.c_str());
}

void LogHordeClasses() {
    if (g_hordeCandidates.empty()) LoadHordeClasses();
    Log("pvpmodes: horde classes on %s (%u candidates):", CurrentMapName().c_str(),
        static_cast<unsigned>(g_hordeCandidates.size()));
    for (auto& c : g_hordeCandidates) {
        const char* sp = c.abstract == 1 ? "NOT spawnable" : c.abstract == 0 ? "spawnable" : "spawnable?";
        bool bad = g_hordeBad.count(c.name) != 0;
        Log("  %-40s %-6s %-13s %s%s", c.name.c_str(), kKindName[c.kind], sp, c.note.empty() ? "used" : c.note.c_str(),
            bad ? " (marked bad)" : "");
    }
    Log("  brawler gun mode: %s", g_brawlerKeepGun ? "keep (gun actor re-modelled as a wrench)" : "destroy (wrench on the melee weapon)");
}

void LoadNavPoints() {
    g_navPoints.clear();
    LocalPlayer lp = ReadLocalPlayer();
    for (const char* cls : {"PathNode", "PlayerStart"})
        for (auto& [d, a] : FindNearestActors(cls, lp.location, 3000)) {
            FVector l = ActorLoc(a);
            if (Finite(l) && !(l.X == 0.f && l.Y == 0.f && l.Z == 0.f)) g_navPoints.push_back(l);
        }
    g_navCapped = g_navPoints.size() >= 2900;
    g_navLo = g_navHi = g_navPoints.empty() ? FVector{} : g_navPoints[0];
    for (auto& n : g_navPoints) {
        g_navLo.X = (std::min)(g_navLo.X, n.X);
        g_navLo.Y = (std::min)(g_navLo.Y, n.Y);
        g_navLo.Z = (std::min)(g_navLo.Z, n.Z);
        g_navHi.X = (std::max)(g_navHi.X, n.X);
        g_navHi.Y = (std::max)(g_navHi.Y, n.Y);
        g_navHi.Z = (std::max)(g_navHi.Z, n.Z);
    }
    Log("pvpmodes: horde: %u navigation points, bounds (%.0f, %.0f, %.0f) - (%.0f, %.0f, %.0f)%s",
        static_cast<unsigned>(g_navPoints.size()), g_navLo.X, g_navLo.Y, g_navLo.Z, g_navHi.X, g_navHi.Y, g_navHi.Z,
        g_navCapped ? " (scan capped: only the Z bound is used)" : "");
}

std::vector<FVector> AlivePlayerLocations() {
    std::vector<FVector> out;
    LocalPlayer lp = ReadLocalPlayer();
    if (lp.pawn && !ServerModeActive() && Health(lp.pawn) > 0.f) out.push_back(lp.location);
    const std::string map = CurrentMapName();
    for (auto& r : RemotePlayers())
        if (r.map == map && !(r.flags & kPlayerDead)) out.push_back(r.location);
    return out;
}

// Wave plan (LAN request): melee waves growing in number, a few pistols from wave 4, machine guns
// and tougher types slowly from wave 10; mostly melee up to wave 50.
// ---- Horde enemy curve (user-approved 2026-12-22) ----
// Categories: melee, pistol, heavy (SMG/shotgun), tier 3 (Nitro/grenadier, Spider), Houdini. Percent per wave:
//   1-5 all melee | 6-7 80/20 | 8-9 60/25/-/15 + 1 Bouncer | 10-11 45/13/12/20/10 + 1-2 Big Daddies
//   12-14 30/15/15/25/15 + 2 | 15+ 15/20/20/30/15 + 2+(N-15)/3 Big Daddies (max 4).
// A category the map lacks falls back to the next easier one (Houdini -> tier 3 -> heavy <-> pistol -> melee).
enum HordeCat { kCatMelee, kCatPistol, kCatHeavy, kCatT3, kCatHoudini, kCatBigDaddy, kCatCount };
const char* const kCatName[kCatCount] = {"melee", "pistol", "heavy", "tier3", "houdini", "bigdaddy"};
int HordeCatOf(const HordeClass& c) {
    if (c.brawler || c.kind == kKindMelee) return c.tier >= 4 ? kCatHoudini : c.tier == 3 ? kCatT3 : kCatMelee;
    if (c.tier >= 4) return kCatHoudini;
    if (c.tier == 3) return kCatT3;
    return c.kind == kKindPistol ? kCatPistol : kCatHeavy;
}
void HordeCurve(int w, int pct[5]) {
    static const int k[6][5] = {{100, 0, 0, 0, 0}, {80, 20, 0, 0, 0},  {60, 25, 0, 15, 0},
                                {45, 13, 12, 20, 10}, {30, 15, 15, 25, 15}, {15, 20, 20, 30, 15}};
    const int r = w <= 5 ? 0 : w <= 7 ? 1 : w <= 9 ? 2 : w <= 11 ? 3 : w <= 14 ? 4 : 5;
    for (int i = 0; i < 5; ++i) pct[i] = k[r][i];
}
int HordeBigDaddiesForWave(int w) {
    if (w < 8) return 0;
    if (w <= 10) return 1;
    if (w <= 14) return 2;
    const int n = 2 + (w - 15) / 3;
    return n > 4 ? 4 : n;
}
int g_hordeMix[kCatCount] = {};  // spawned this wave, by category

const HordeClass* PickHordeClass() {
    const int w = g_round.wave < 1 ? 1 : g_round.wave;
    int pct[5];
    HordeCurve(w, pct);
    int roll = rand() % 100, want = kCatMelee;
    for (int i = 0; i < 5; ++i) {
        if (roll < pct[i]) {
            want = i;
            break;
        }
        roll -= pct[i];
    }
    std::vector<const HordeClass*> byCat[5], brawl;
    for (auto& c : g_hordeClasses) {
        if (EntryBad(c)) continue;
        if (c.brawler) {
            if (g_set.hordeBrawlers) brawl.push_back(&c);  // off by default: see RangedSlotEmpty
            continue;
        }
        byCat[HordeCatOf(c)].push_back(&c);
    }
    static const int kFallback[5][5] = {{kCatMelee, kCatPistol, kCatHeavy, kCatT3, kCatHoudini},
                                        {kCatPistol, kCatHeavy, kCatMelee, kCatT3, kCatHoudini},
                                        {kCatHeavy, kCatPistol, kCatMelee, kCatT3, kCatHoudini},
                                        {kCatT3, kCatHeavy, kCatPistol, kCatMelee, kCatHoudini},
                                        {kCatHoudini, kCatT3, kCatHeavy, kCatPistol, kCatMelee}};
    for (int f = 0; f < 5; ++f) {
        const int c = kFallback[want][f];
        if (c == kCatMelee && byCat[c].empty() && !brawl.empty())
            return brawl[static_cast<size_t>(rand()) % brawl.size()];  // no real melee class here: brawlers
        if (!byCat[c].empty()) return byCat[c][static_cast<size_t>(rand()) % byCat[c].size()];
    }
    return brawl.empty() ? nullptr : brawl[static_cast<size_t>(rand()) % brawl.size()];
}

// Big Daddy health for wave w: start value at the start wave, smoothstep up to the story value at the full wave.
float HordeBigDaddyHealth(float storyHp, int w) {
    if (g_set.bdHealthStart <= 0 || storyHp <= 0.f) return storyHp;
    const float lo = (std::min)(static_cast<float>(g_set.bdHealthStart), storyHp);
    const int w0 = g_set.bdHealthStartWave, w1 = (std::max)(g_set.bdHealthFullWave, w0 + 1);
    float t = static_cast<float>(w - w0) / static_cast<float>(w1 - w0);
    t = t < 0.f ? 0.f : t > 1.f ? 1.f : t;
    const float s = t * t * (3.f - 2.f * t);
    return floorf(lo + (storyHp - lo) * s + 0.5f);
}
// Big Daddy classes loaded on this map (Spawned*Bouncer* / Spawned*Rosie*, not the underwater ones).
std::vector<void*> HordeBigDaddyClasses(bool rosie) {
    std::vector<void*> out;
    for (auto& full : FindLoadedClasses("Spawned", 300)) {
        const std::string name = full.substr(full.find('.') + 1);
        if (HasI(name, "Underwater") || !(HasI(name, "Bouncer") || HasI(name, "Rosie"))) continue;
        if (rosie != HasI(name, "Rosie")) continue;
        if (g_hordeBad.count(name)) continue;
        void* cls = FindLoadedClass(name.c_str());
        if (!cls || !ClassDerives(cls, "Protector") || ClassIsAbstract(cls) == 1) continue;
        if (std::find(out.begin(), out.end(), cls) == out.end()) out.push_back(cls);
    }
    return out;
}
int g_hordeBDLeft = 0;  // Big Daddies still to spawn this wave (counted in g_hordeToSpawn too)

// Player wrench model (cooked with the player's weapons on every map); the AI one where it exists.
void* WrenchMesh(void* anyObj) {
    static std::string s_map;
    static void* s_mesh = nullptr;
    const std::string map = CurrentMapName();
    if (map == s_map) return s_mesh;
    s_map = map;
    s_mesh = nullptr;
    const char* from = "-";
    for (const wchar_t* path : {L"WP_AI_Wrench.WP_AI_Wrench", L"WP_Wrench.WP_WrenchMesh"}) {
        s_mesh = DynamicLoadByPath(anyObj, path, "StaticMesh");
        if (s_mesh) {
            from = path == std::wstring(L"WP_AI_Wrench.WP_AI_Wrench") ? "WP_AI_Wrench" : "WP_Wrench";
            break;
        }
    }
    Log("pvpmodes: horde: wrench model on %s: %s %p", map.c_str(), from, s_mesh);
    return s_mesh;
}

bool SetByteParm(void* obj, const wchar_t* fn, uint8_t b) {
    uint8_t parms[16] = {b};
    return CallFunction(obj, fn, parms, sizeof(parms));
}

// Shows the wrench on `weapon` (an AI weapon actor of pawn). attach: also attach it to the gun-hand
// bone (the melee weapon is not attached to anything by default).
std::string WrenchVisual(void* pawn, void* weapon, bool attach) {
    if (!weapon) return "no weapon actor";
    void* mesh = WrenchMesh(pawn);
    if (!mesh) {
        uint32_t hide = 1;
        CallFunction(weapon, L"SetHidden", &hide, sizeof(hide));
        return "no wrench model loadable here (bare hands)";
    }
    uint32_t show = 0;
    const bool h = CallFunction(weapon, L"SetHidden", &show, sizeof(show));
    const bool dt = SetByteParm(weapon, L"SetDrawType", 8 /*DT_StaticMesh*/);
    void* m = mesh;
    const bool sm = CallFunction(weapon, L"SetStaticMesh", &m, sizeof(m));
    std::string r = std::string("wrench model ") + (h && dt && sm ? "set" : "FAILED") + " on " + ClassName(weapon);
    if (attach) {
        const int size = FunctionParmsSize(pawn, L"AttachToBone");
        const int oA = FunctionParamOffset(pawn, L"AttachToBone", "Attachment");
        const int oB = FunctionParamOffset(pawn, L"AttachToBone", "BoneName");
        FNameValue bone;
        bool ok = false;
        if (size > 0 && size <= 32 && oA >= 0 && oB >= 0 && LookupName(L"Pistol", bone)) {
            uint8_t parms[32] = {};
            memcpy(parms + oA, &weapon, 4);
            memcpy(parms + oB, &bone, 8);
            ok = CallFunction(pawn, L"AttachToBone", parms, sizeof(parms));
        }
        r += std::string(", AttachToBone(Pistol) ") + (ok ? "ok" : "FAILED");
    }
    return r;
}

// Host: turns a freshly spawned ranged Splicer into a melee fighter (see the section header).
bool MakeBrawler(void* a, std::string& how) {
    void* ranged = GetObjectProp(a, "RangedWeapon");
    void* melee = GetObjectProp(a, "MeleeWeapon");
    if (!melee) {
        how = "no AI melee weapon (MeleeWeapon is None)";
        return false;
    }
    const int had = GetBoolProp(a, "bHasRangedAttack"), pref = GetBoolProp(a, "bPrefersRangedAttack");
    const bool b1 = SetBoolProp(a, "bHasRangedAttack", false), b2 = SetBoolProp(a, "bPrefersRangedAttack", false);
    SetObjectProp(a, "RangedWeaponClass", nullptr);
    SetObjectProp(a, "RangedWeapon", nullptr);
    SetObjectProp(a, "DesiredWeaponToAttackWith", melee);
    std::string vis;
    const char* gun = "none";
    if (ranged && g_brawlerKeepGun) {
        gun = "kept as the wrench model";
        vis = WrenchVisual(a, ranged, false);
    } else {
        if (ranged) {
            if (GetObjectProp(a, "ActiveHoldable") == ranged) SetObjectProp(a, "ActiveHoldable", melee);
            uint8_t parms[16] = {};
            gun = CallFunction(ranged, L"Destroy", parms, sizeof(parms)) ? "destroyed" : "Destroy FAILED";
        }
        vis = WrenchVisual(a, melee, true);
    }
    char buf[512];
    snprintf(buf, sizeof(buf), "gun %s %s; melee %s; bHasRangedAttack %d->%d (%s) bPrefersRangedAttack %d->%d (%s); %s",
             ranged ? ClassName(ranged).c_str() : "-", gun, ClassName(melee).c_str(), had,
             GetBoolProp(a, "bHasRangedAttack"), b1 ? "set" : "NOT set", pref, GetBoolProp(a, "bPrefersRangedAttack"),
             b2 ? "set" : "NOT set", vis.c_str());
    how = buf;
    // Melee only if the gun is gone from the AI's weapon slot; the bools are belt and braces.
    return GetObjectProp(a, "RangedWeapon") == nullptr;
}

void SendHordeVariant(void* a, bool brawler, const std::string& resist) {
    std::vector<uint8_t> b;
    b.push_back(kWire);
    b.push_back(brawler ? 1 : 0);
    auto putStr = [&](const std::string& s) {
        const size_t n = s.size() > 250 ? 250 : s.size();
        b.push_back(static_cast<uint8_t>(n));
        b.insert(b.end(), s.begin(), s.begin() + static_cast<long>(n));
    };
    putStr(RepWirePath(a));
    putStr(resist);
    SendMsg(kMsgHordeVariant, b.data(), b.size(), kToAll, true);
}

// Client: variants wait here until rep has a replica for the host path (announce can come later).
struct PendingVariant {
    bool brawler;
    std::string resist;
    DWORD tick;
};
std::map<std::string, PendingVariant> g_pendingVariants;

void OnHordeVariantMsg(uint8_t from, const uint8_t* p, size_t n) {
    if (from != 0 || IsHost() || n < 4 || p[0] != kWire) return;
    size_t i = 2;
    auto getStr = [&](std::string& out) {
        if (i >= n) return false;
        const size_t len = p[i++];
        if (i + len > n) return false;
        out.assign(reinterpret_cast<const char*>(p + i), len);
        i += len;
        return true;
    };
    std::string path, resist;
    if (!getStr(path) || !getStr(resist)) return;
    g_pendingVariants[path] = PendingVariant{p[1] != 0, resist, GetTickCount()};
}

void ApplyPendingVariants() {
    if (g_pendingVariants.empty()) return;
    const DWORD now = GetTickCount();
    for (auto it = g_pendingVariants.begin(); it != g_pendingVariants.end();) {
        void* r = RepFindByHostPath(it->first);
        if (!r) {
            if (now - it->second.tick > 15000) {
                Log("pvpmodes: horde: variant for %s dropped: no replica after 15 s", it->first.c_str());
                it = g_pendingVariants.erase(it);
            } else {
                ++it;
            }
            continue;
        }
        std::string what;
        if (it->second.brawler) {
            // The replica never fires (the host's brawler has no gun); show the wrench in its gun hand.
            void* gun = GetObjectProp(r, "RangedWeapon");
            what = gun ? WrenchVisual(r, gun, false) : WrenchVisual(r, GetObjectProp(r, "MeleeWeapon"), true);
        }
        // The client's replica rolled its own archetype; hits are computed here and forwarded, so it
        // takes the host's resistance set (a local HumanAtlas roll made the replica invulnerable).
        const std::string mine = GetNameProp(r, "DamageResistanceSetName");
        std::string res = "resist " + (mine.empty() ? std::string("-") : mine);
        if (!it->second.resist.empty() && mine != it->second.resist) {
            std::wstring w(it->second.resist.begin(), it->second.resist.end());
            FNameValue nv;
            const int off = FindPropertyOffset(r, "DamageResistanceSetName");
            if (off >= 0 && LookupName(w.c_str(), nv) && Wr(U(r) + off, nv)) res += " -> " + it->second.resist;
            else res += " (host " + it->second.resist + ": NOT set)";
        }
        Log("pvpmodes: horde: replica %s of %s: %s%s%s%s", ObjectName(r).c_str(), it->first.c_str(),
            it->second.brawler ? "brawler, " : "", what.c_str(), what.empty() ? "" : "; ", res.c_str());
        it = g_pendingVariants.erase(it);
    }
}

bool SpawnHordeEnemy() {
    auto players = AlivePlayerLocations();
    if (players.empty() || g_navPoints.empty()) return false;
    std::vector<const FVector*> pool;
    // 2026-12-25 (Horde start spread, players 1500+ uu apart): the height check used player 0 only, so a player on
    // another floor got no enemies near him, and the pool favoured whoever had the most nav points around. Each spawn
    // now goes to the next player in turn (nav points whose nearest player is that one, height checked against him);
    // a player with none in his band falls back to the whole group.
    static size_t s_turn = 0;
    const size_t want = s_turn++ % players.size();
    for (int pass = 0; pass < 2 && pool.empty(); ++pass)
        for (auto& n : g_navPoints) {
            float nearest = 1e30f;
            size_t who = 0;
            for (size_t i = 0; i < players.size(); ++i) {
                const float d = Dist2(n, players[i]);
                if (d < nearest) nearest = d, who = i;
            }
            if (pass == 0 && who != want) continue;
            if (nearest > 600.f * 600.f && nearest < 2200.f * 2200.f && fabsf(n.Z - players[who].Z) < 1200.f) pool.push_back(&n);
        }
    if (players.size() > 1) {
        float spread = 0.f;
        for (auto& p : players) spread = (std::max)(spread, sqrtf(Dist2(p, players[0])));
        Log("pvpmodes: horde: spawn turn of player slot %zu of %zu (players up to %.0f uu apart): %zu nav points in the band (his, else the group's)%s",
            want, players.size(), spread, pool.size(), pool.empty() ? " (none: anywhere 400+ uu from everyone)" : "");
    }
    if (pool.empty())  // fall back to anything not right on top of a player
        for (auto& n : g_navPoints) {
            float nearest = 1e30f;
            for (auto& p : players) nearest = (std::min)(nearest, Dist2(n, p));
            if (nearest > 400.f * 400.f) pool.push_back(&n);
        }
    if (pool.empty()) return false;
    // Big Daddies: mostly in the second half of the wave.
    if (g_hordeBDLeft > 0 && (g_hordeToSpawn <= g_hordeBDLeft * 3 || rand() % 10 == 0)) {
        const int w = static_cast<int>(g_round.wave);
        // Bouncer first; from wave 11 every second one a Rosie. The map's own kind when it has only one.
        const bool wantRosie = w >= 11 && (g_hordeBDLeft % 2 == 0);
        std::vector<void*> cl = HordeBigDaddyClasses(wantRosie);
        if (cl.empty()) cl = HordeBigDaddyClasses(!wantRosie);
        if (cl.empty()) {
            g_hordeToSpawn -= g_hordeBDLeft;
            g_hordeBDLeft = 0;
            return false;
        }
        void* cls = cl[static_cast<size_t>(rand()) % cl.size()];
        for (int attempt = 0; attempt < 6; ++attempt) {
            FVector at = *pool[static_cast<size_t>(rand()) % pool.size()];
            at.Z += 60.f;
            const FVector* t = &players[0];
            for (auto& p : players)
                if (Dist2(p, at) < Dist2(*t, at)) t = &p;
            const int32_t yaw = static_cast<int32_t>(atan2f(t->Y - at.Y, t->X - at.X) * (32768.f / 3.14159265f)) & 0xFFFF;
            void* a = SpawnActorOfClass(cls, at, FRotator{0, yaw, 0});
            if (!a) continue;
            if (!IsA(a, "Protector")) {
                Log("pvpmodes: horde: %s is not a Big Daddy (%s); not used again", ObjectName(cls).c_str(), ClassName(a).c_str());
                g_hordeBad.insert(ObjectName(cls));
                DestroyActor(a);
                return false;
            }
            SendHordeVariant(a, false, GetNameProp(a, "DamageResistanceSetName"));
            const float storyHp = Health(a);
            const float bdHp = HordeBigDaddyHealth(storyHp, w);
            if (bdHp > 0.f && bdHp != storyHp) {
                SetFloatProp(a, "MaxHealth", bdHp);
                SetFloatProp(a, "Health", bdHp);
            }
            HordeEnemy he;
            he.actor = a;
            he.spawnTick = he.contactTick = he.anchorTick = he.hitTick = GetTickCount();
        he.anchor = ActorLoc(a);
            he.path = RepWirePath(a);
            he.name = ObjectName(a);
            g_hordeEnemies.push_back(he);
            NoteHordeSpawned(a, he.name);
            // Hostile on sight: the director makes it a forced enemy of the nearest player at once and every 5 s
            // (EcologyFighter ForcedEnemies, read by Protector::IsEnemy; re/m5_ai_damage.md).
            g_hordeEnemies.back().bigDaddy = true;
            --g_hordeBDLeft;
            ++g_hordeMix[kCatBigDaddy];
            Log("pvpmodes: horde: Big Daddy %s (%s) spawned at (%.0f, %.0f, %.0f), hp %.0f (story %.0f, wave %d curve); %d "
                "more this wave",
                he.name.c_str(), ClassName(a).c_str(), at.X, at.Y, at.Z, Health(a), storyHp, w, g_hordeBDLeft);
            return true;
        }
        return false;  // no spot now; retry later
    }
    const HordeClass* entry = PickHordeClass();
    if (!entry) return false;
    const HordeClass e = *entry;  // copy: the vector may be rebuilt below
    void* cls = e.cls;
    const std::string clsName = ObjectName(cls);
    for (int attempt = 0; attempt < 4; ++attempt) {
        FVector at = *pool[static_cast<size_t>(rand()) % pool.size()];
        at.Z += 40.f;
        // Face the nearest player.
        const FVector* t = &players[0];
        for (auto& p : players)
            if (Dist2(p, at) < Dist2(*t, at)) t = &p;
        const int32_t yaw = static_cast<int32_t>(atan2f(t->Y - at.Y, t->X - at.X) * (32768.f / 3.14159265f)) & 0xFFFF;
        void* a = SpawnActorOfClass(cls, at, FRotator{0, yaw, 0});
        if (!a) {
            if (attempt == 3) {
                // LAN test: MeleeThug never spawned on 2-SubBay (abstract base class): stop picking it.
                const int n = ++g_hordeSpawnFails[clsName];
                Log("pvpmodes: horde: %s did not spawn (%d tries, abstract flag %d)%s", clsName.c_str(), n * 4,
                    ClassIsAbstract(cls), n >= 2 ? "; not used again" : "");
                if (n >= 2) g_hordeBad.insert(clsName);
            }
            continue;
        }
        if (!IsA(a, "Aggressor") || IsA(a, "Protector")) {
            Log("pvpmodes: horde: %s is not a Splicer (%s); not used again", clsName.c_str(), ClassName(a).c_str());
            g_hordeBad.insert(clsName);
            DestroyActor(a);
            return false;
        }
        std::string resist = GetNameProp(a, "DamageResistanceSetName");
        {  // LAN test: one skin kept turning up invincible; log what each spawn looks like
            void* mesh = GetObjectProp(a, "Mesh");
            std::string skins;
            const int offSkins = FindPropertyOffset(a, "Skins");
            uintptr_t data = 0;
            int32_t num = 0;
            if (offSkins >= 0 && Rd(U(a) + offSkins, data) && Rd(U(a) + offSkins + 4, num) && num > 0 && num <= 8)
                for (int i = 0; i < num; ++i) {
                    uintptr_t sk = 0;
                    if (Rd(data + i * 4, sk) && sk) skins += ObjectName(reinterpret_cast<void*>(sk)) + " ";
                }
            uint32_t flagBits = 0;
            const int offFlag = FindPropertyOffset(a, "bDoNotTakeAnyDamage");
            const bool hadNoDmg = offFlag == 0x74C && Rd(U(a) + 0x74C, flagBits) && (flagBits & 0x2);
            if (hadNoDmg) Wr(U(a) + 0x74C, flagBits & ~0x2u);
            Log("pvpmodes: horde: spawned %s (%s as %s) hp %.0f, mesh %s, skins %s, resist %s%s", ObjectName(a).c_str(),
                ClassName(a).c_str(), e.brawler ? "brawler" : kKindName[e.kind], Health(a),
                mesh ? ObjectName(mesh).c_str() : "-", skins.empty() ? "-" : skins.c_str(),
                resist.empty() ? "-" : resist.c_str(), hadNoDmg ? ", NO-DAMAGE flag was set: cleared" : "");
            // The HumanAtlas archetype (Fontaine skin, InvulnerableResistanceSet): never a Horde enemy.
            if (HasI(skins, "fontaine") || HasI(resist, "Invulnerable")) {
                const bool gone = ArenaRemoveEnemy(a);
                Log("pvpmodes: horde: %s is the HumanAtlas archetype (Fontaine skin, %s): %s, spawning another",
                    ObjectName(a).c_str(), resist.empty() ? "-" : resist.c_str(), gone ? "removed" : "parked");
                continue;
            }
        }
        if (e.brawler) {
            std::string how;
            const bool ok = MakeBrawler(a, how);
            Log("pvpmodes: horde: brawler %s: %s -> %s", ObjectName(a).c_str(), how.c_str(), ok ? "melee" : "FAILED");
            if (!ok) {
                g_hordeBad.insert(e.name);
                ArenaRemoveEnemy(a);
                Log("pvpmodes: horde: %s not used again on this map", e.name.c_str());
                return false;
            }
        }
        SendHordeVariant(a, e.brawler, resist);
        HordeEnemy he;
        he.actor = a;
        he.spawnTick = he.contactTick = he.anchorTick = he.hitTick = GetTickCount();
        he.anchor = ActorLoc(a);
        he.path = RepWirePath(a);
        he.name = ObjectName(a);
        g_hordeEnemies.push_back(he);
        NoteHordeSpawned(a, he.name);
        ++g_hordeMix[HordeCatOf(e)];
        return true;
    }
    return false;
}

// Destroy only (never the arena's retire on enemies that may have AI orders). If the actor does not
// report bDeleteMe at once it goes to the Horde dead pool: never touched again (no orders, no rescue,
// no markers; PvpModesIsBot covers it, so the FFA/TDM level clear leaves it alone too).
bool DiscardHordeActor(void* a, const std::string& name) {
    if (!a || Deleted(a)) return true;
    if (InHordeDeadPool(a)) return false;
    if (ForceDestroyPawn(a, nullptr)) return true;
    // Still there: frozen (AI LOD 0, vision off), hidden, no collision, PHYS_None, no damage, parked
    // 60000 uu below (the arena's retire), and never touched again.
    ArenaRemoveEnemy(a);
    g_hordeDeadPool.push_back(HordeActorRef{a, name});
    Log("pvpmodes: horde: %s: Destroy did not delete it; parked (frozen, hidden, no collision) in the dead pool (%u)",
        name.c_str(), static_cast<unsigned>(g_hordeDeadPool.size()));
    return false;
}

void ClearHordeEnemies(bool destroy) {
    if (destroy)
        for (auto& e : g_hordeEnemies)
            if (!Deleted(e.actor) && Health(e.actor) > 0.f) DiscardHordeActor(e.actor, e.name);
    g_hordeEnemies.clear();
    g_hordeToSpawn = 0;
}

void ClearHordeMarks();
// Round boundary (every state change while the mode is Horde, a round restart, leaving Horde): every
// living enemy of the previous round goes before the next wave spawns. Tracked wave enemies and any
// untracked living Splicer the spawner created on this map (address + name, so a reused address is
// not mistaken for one); corpses stay. Destroy only, else the dead pool.
void HordeRoundRestart(const char* why) {
    const std::string map = CurrentMapName();
    static uintptr_t s_lvlSwap5 = 0;  // same-map reloads too (see LevelSwapped)
    if (LevelSwapped(s_lvlSwap5) | (map != g_hordeSpawnedMap)) {  // the level that owned them is gone: forget, touch nothing
        g_hordeSpawned.clear();
        g_hordeDeadPool.clear();
        g_hordeEnemies.clear();
        g_hordeSpawnedMap = map;
    }
    int removed = 0, pooled = 0;
    std::set<void*> done;
    auto discard = [&](void* a, const std::string& name) {
        if (!done.insert(a).second || Deleted(a) || Health(a) <= 0.f || InHordeDeadPool(a)) return;
        ++removed;
        if (!DiscardHordeActor(a, name)) ++pooled;
    };
    for (auto& e : g_hordeEnemies) discard(e.actor, e.name);
    if (!g_hordeSpawned.empty()) {
        LocalPlayer lp = ReadLocalPlayer();
        for (auto& [d, a] : FindNearestActors("Aggressor", lp.location, 512))
            for (auto& h : g_hordeSpawned)
                if (h.actor == a && !done.count(a) && ObjectName(a) == h.name) {
                    discard(a, h.name);
                    break;
                }
    }
    // Keep only spawned actors that are still around and alive (pooled ones live in the dead pool).
    for (auto it = g_hordeSpawned.begin(); it != g_hordeSpawned.end();)
        if (ObjectName(it->actor) != it->name || InHordeDeadPool(it->actor) || Deleted(it->actor) ||
            Health(it->actor) <= 0.f)
            it = g_hordeSpawned.erase(it);
        else
            ++it;
    g_hordeEnemies.clear();
    g_hordeToSpawn = 0;
    ClearHordeMarks();
    if (g_round.hordeLeft || g_round.hordeAlive) g_dirtyRound = true;
    g_round.hordeLeft = 0;
    g_round.hordeAlive = 0;
    if (removed || pooled || !strcmp(why, "match"))
        Log("pvpmodes: horde: round restart: removed %d leftover enemies (%d in the dead pool) [%s; pool holds %u]",
            removed, pooled, why, static_cast<unsigned>(g_hordeDeadPool.size()));
}

int HordePlayers() { return static_cast<int>(PresentIds().size()); }

void StartWave() {
    ++g_round.wave;
    const int n = HordePlayers() > 0 ? HordePlayers() : 1;
    const float scale = 1.f + 0.5f * (n - 1);
    g_hordeToSpawn = static_cast<int>((g_set.hordeBase + 4 * (g_round.wave - 1)) * scale);
    if (g_hordeToSpawn > 60) g_hordeToSpawn = 60;
    g_hordeBDLeft = HordeBigDaddiesForWave(static_cast<int>(g_round.wave));
    if (g_hordeBDLeft && HordeBigDaddyClasses(false).empty() && HordeBigDaddyClasses(true).empty()) {
        Log("pvpmodes: horde: wave %u wants %d Big Daddies, but this map has no spawnable Big Daddy class",
            g_round.wave, g_hordeBDLeft);
        g_hordeBDLeft = 0;
    }
    g_hordeToSpawn += g_hordeBDLeft;
    memset(g_hordeMix, 0, sizeof(g_hordeMix));
    {
        int pct[5];
        HordeCurve(static_cast<int>(g_round.wave), pct);
        Log("pvpmodes: horde: wave %u plan: melee %d%% pistol %d%% heavy %d%% tier3 %d%% houdini %d%% + %d Big Daddies",
            g_round.wave, pct[0], pct[1], pct[2], pct[3], pct[4], g_hordeBDLeft);
        if (g_hordeBDLeft > 0)
            Log("pvpmodes: horde: wave %u Big Daddy health: %.0f of a 2750 hp Bouncer, %.0f of a 4900 hp Rosie (start %d at "
                "wave %d, full at wave %d)",
                g_round.wave, HordeBigDaddyHealth(2750.f, g_round.wave), HordeBigDaddyHealth(4900.f, g_round.wave),
                g_set.bdHealthStart, g_set.bdHealthStartWave, g_set.bdHealthFullWave);
    }
    g_round.waveActive = true;
    g_round.intermissionEnd = 0;
    g_hordeNextSpawn = GetTickCount();
    g_hordeLastKill = GetTickCount();
    if (g_hordeClasses.empty() || HordeClassesStale()) LoadHordeClasses();
    if (g_navPoints.empty()) LoadNavPoints();
    Log("pvpmodes: horde: wave %u starts (%d enemies, %d players)", g_round.wave, g_hordeToSpawn, n);
    g_dirtyRound = true;
}

void EnterState(uint8_t st, DWORD lenMs);
void EndMatch(const char* why);
void HordeDirectorPass(DWORD now);  // out-of-contact enemies told to attack
int HordeRescuePass(DWORD now);   // stuck-enemy rescue (defined after the bot helpers it shares)
void HordePickMarks(DWORD now);   // last-enemy markers (host)
PerfStat g_hordePerf, g_rescuePerf, g_markPerf;

void HordeFrame(DWORD now) {
    PerfScope perf(g_hordePerf, "horde");
    // Enemy bookkeeping (every 500 ms): count the dead and the gone.
    if (now - g_hordeLastScan > 500) {
        g_hordeLastScan = now;
        // Horde host 34-54 fps (coordinator 12:58): a FindNearestActors("Aggressor", 512) (every actor's distance,
        // sorted) cost up to ~30 ms every 500 ms. The object list walk is enough to know which are still alive.
        std::set<void*> live;
        for (void* a : FindObjectsOfClass("Aggressor", "", 1024)) live.insert(a);
        for (void* a : FindObjectsOfClass("Protector", "", 64)) live.insert(a);  // Horde Big Daddies (wave 8+)
        int killed = 0;
        for (size_t i = 0; i < g_hordeEnemies.size();) {
            void* a = g_hordeEnemies[i].actor;
            if (!live.count(a) || Deleted(a) || Health(a) <= 0.f) {
                ++killed;
                g_hordeEnemies.erase(g_hordeEnemies.begin() + static_cast<long>(i));
            } else {
                ++i;
            }
        }
        // Contact: within ContactDistance of a living player (hits on players: OnHordeDamage).
        {
            const auto players = AlivePlayerLocations();
            const float cd2 = g_set.contactDist * g_set.contactDist;
            for (auto& e : g_hordeEnemies) {
                const FVector l = ActorLoc(e.actor);
                if (Dist2(l, e.anchor) > 200.f * 200.f) e.anchor = l, e.anchorTick = now;
                // Matrix 1-Medical Horde (18:57-19:03): 5 enemies of wave 2 stayed within 2000 uu of a player but on
                // another floor for 6 minutes, so they never counted as out of contact and were never rescued. Contact
                // over 600 uu needs the same floor (within 250 uu up/down).
                for (auto& p : players)
                    if (Dist2(l, p) < 600.f * 600.f || (Dist2(l, p) < cd2 && fabsf(l.Z - p.Z) < 250.f)) {
                        e.contactTick = now;
                        break;
                    }
            }
        }
        // Director (user 13:22): out-of-contact enemies told to attack (HordeDirectorPass, after HumanPawns).
        if (g_round.waveActive && g_set.rescueEnemy) HordeDirectorPass(now);
        // Stuck or fallen enemies: teleported near a player, removed after StuckRescues teleports.
        if (g_round.waveActive && g_set.stuckMs > 0) killed += HordeRescuePass(now);
        if (killed) {
            g_round.hordeKills = static_cast<uint16_t>(g_round.hordeKills + killed);
            g_hordeLastKill = now;
            g_dirtyRound = true;
        }
        // Without the rescue (StuckEnemySeconds=0), the old fallback: nothing died for 75 s and only a
        // few remain -> respawn them elsewhere.
        if (g_set.stuckMs == 0 && g_round.waveActive && !g_hordeEnemies.empty() && g_hordeEnemies.size() <= 3 &&
            g_hordeToSpawn == 0 && now - g_hordeLastKill > 75000) {
            Log("pvpmodes: horde: %u stragglers respawned", static_cast<unsigned>(g_hordeEnemies.size()));
            const int respawn = g_hordeToSpawn + static_cast<int>(g_hordeEnemies.size());
            ClearHordeEnemies(true);
            g_hordeToSpawn = respawn;
            g_hordeLastKill = now;
        }
        const uint8_t alive = static_cast<uint8_t>(g_hordeEnemies.size() > 255 ? 255 : g_hordeEnemies.size());
        const uint16_t left = static_cast<uint16_t>(g_hordeEnemies.size() + g_hordeToSpawn);
        if (alive != g_round.hordeAlive || left != g_round.hordeLeft) {
            g_round.hordeAlive = alive;
            g_round.hordeLeft = left;
            g_dirtyRound = true;
        }
        HordePickMarks(now);
        static DWORD lastPerf = 0;
        if (now - lastPerf > 10000) {
            lastPerf = now;
            Log("pvpmodes: perf: horde %.1f ms in %u passes over 10 s (max %.1f) | rescue %.1f ms in %u (max %.1f) | "
                "marks %.1f ms in %u (max %.1f) | %u enemies alive, %d to spawn",
                g_hordePerf.totalMs, g_hordePerf.calls, g_hordePerf.maxMs, g_rescuePerf.totalMs, g_rescuePerf.calls,
                g_rescuePerf.maxMs, g_markPerf.totalMs, g_markPerf.calls, g_markPerf.maxMs,
                static_cast<unsigned>(g_hordeEnemies.size()), g_hordeToSpawn);
            g_hordePerf.Reset();
            g_rescuePerf.Reset();
            g_markPerf.Reset();
        }
    }
    if (g_round.waveActive) {
        const int n = HordePlayers() > 0 ? HordePlayers() : 1;
        const size_t maxAlive = static_cast<size_t>((std::min)(10 + 3 * n, 24));
        if (g_hordeToSpawn > 0 && g_hordeEnemies.size() < maxAlive && static_cast<int32_t>(now - g_hordeNextSpawn) >= 0) {
            g_hordeNextSpawn = now + 700;
            if (SpawnHordeEnemy()) {
                --g_hordeToSpawn;
            } else if (g_navPoints.empty() ||
                       std::none_of(g_hordeClasses.begin(), g_hordeClasses.end(), [](const HordeClass& c) { return !EntryBad(c); })) {
                // Matrix 5-Ryan Horde (23:56): the map cooks only the abstract ShockAI bases, which all failed
                // and were marked "not used again". The list was not empty, so the match waited 12 minutes.
                Log("pvpmodes: horde: cannot spawn here (classes %u, nav points %u); ending the match",
                    static_cast<unsigned>(g_hordeClasses.size()), static_cast<unsigned>(g_navPoints.size()));
                EndMatch("no enemies can be spawned on this map");
                return;
            } else {
                g_hordeNextSpawn = now + 2000;  // no spot right now; retry
            }
        }
        if (g_hordeToSpawn == 0 && g_hordeEnemies.empty()) {
            g_round.waveActive = false;
            Log("pvpmodes: horde: wave %u cleared (%u kills so far); spawned mix: melee %d, pistol %d, heavy %d, tier3 %d, "
                "houdini %d, Big Daddies %d",
                g_round.wave, g_round.hordeKills, g_hordeMix[0], g_hordeMix[1], g_hordeMix[2], g_hordeMix[3], g_hordeMix[4],
                g_hordeMix[5]);
            if (g_round.hordeWaves && g_round.wave >= g_round.hordeWaves) {
                g_round.hordeWon = true;
                EndMatch("all waves cleared");
                return;
            }
            g_round.intermissionEnd = now + static_cast<DWORD>(g_set.hordeIntermission) * 1000u;
            g_dirtyRound = true;
        }
    } else if (g_round.intermissionEnd && static_cast<int32_t>(now - g_round.intermissionEnd) >= 0) {
        StartWave();
    }
    // Wipe: every present player dead at once for 1.5 s.
    bool anyAlive = false, anyone = false;
    for (auto& [id, p] : g_players)
        if (p.present) {
            anyone = true;
            anyAlive |= !p.dead;
        }
    if (anyone && !anyAlive) {
        if (!g_allDeadSince) g_allDeadSince = now;
        if (now - g_allDeadSince > 1500) EndMatch("every player is down");
    } else {
        g_allDeadSince = 0;
    }
}

// ---- Host: state machine -----------------------------------------------------------------------------
// ---- Host: bots (FFA/TDM fill) -----------------------------------------------------------------------
// [Match] Bots=auto|0|N (auto: fill up to BotFill participants while fewer humans are present),
// BotDifficulty=easy|normal|hard. Bots are Splicers from the map's own classes (the Horde class list,
// brawlers included) running the native AI, so they fight every player (FFA) / the human team
// (TDM: humans Red, bots Blue). Ids 230-236 with fixed names ("Bot Rosie"), so every copy names them
// without a message; they appear in the scoreboard (message 91) and the kill feed (pvp.cpp relays bot
// kills). Spawn and respawn points come from arena.cpp (same candidates as players, far from
// enemies). Health = the match's player health x 0.7 / 1.0 / 1.4; no health scaling; never
// invulnerable (no-damage flag cleared, Fontaine/InvulnerableResistanceSet archetype replaced).
// Kills: a player killed with no PvP killer is credited to the nearest living bot (3000 uu), a bot's
// death to the nearest living human. Joins/leaves: auto fill drops a bot when a human arrives (at its
// next death, or at once when no human is within 2500 uu) and adds one when a human leaves. Bots exist
// in warmup, countdown (re-placed at its start) and match; results/idle remove them.
constexpr uint8_t kBotFirst = 230;
constexpr int kBotMax = 8;  // 8 with 4 humans = 6v6 TDM (user 2026-12-22)
const char* const kBotNames[kBotMax] = {"Bot Rosie", "Bot Slugger", "Bot Lady Smith", "Bot Nitro",
                                        "Bot Pigskin", "Bot Waders", "Bot Baby Jane", "Bot Toasty"};
const char* const kSkillName[3] = {"easy", "normal", "hard"};
bool IsBotId(uint8_t id) { return id >= kBotFirst && id < kBotFirst + kBotMax; }
struct Bot {
    uint8_t id = 0;
    void* actor = nullptr;
    bool alive = false;
    bool leaving = false;  // auto fill: remove at its next death
    DWORD deadTick = 0;
    DWORD retryTick = 0;
    void* target = nullptr;  // hunting this human pawn (compared only, never dereferenced)
    DWORD spawnTick = 0;     // when `actor` spawned (no orders for the first 1.5 s)
    DWORD huntTick = 0, orderTick = 0;
    FVector orderLoc{};      // the target's location at the last order
    float targetDist = -1.f;
    bool attacking = false;
    int spawnFails = 0;      // back-off for blocked spawn points
};
// Bot actors we tried to destroy that did not report bDeleteMe at once (the engine may finish the
// destroy later and reuse the memory). Never touched again: no orders, no retire, no level clear
// (PvpModesIsBot covers them). Address + name, so a reused address is not mistaken for one.
struct DeadBot {
    void* actor;
    std::string name;
};
std::vector<DeadBot> g_botDeadPool;
std::set<void*> g_botBadCls;  // classes that spawned as the invulnerable archetype on this map
PerfStat g_botPerf, g_huntPerf, g_spawnPerf;
bool InDeadPool(void* a) {
    for (auto& d : g_botDeadPool)
        if (d.actor == a && ObjectName(a) == d.name) return true;
    return false;
}
std::vector<Bot> g_bots;
std::string g_botsMap;
uint8_t g_botsSeenState = kIdle;
bool g_botsRepAsked = false;
bool g_botsNoClassLogged = false;

bool BotAlive(const Bot& b) { return b.actor && !Deleted(b.actor) && Health(b.actor) > 0.f; }

int HumansPresent() {
    int n = 0;
    for (uint8_t id : PresentIds()) n += IsBotId(id) ? 0 : 1;
    return n;
}

int HostJoinLimitFwd();
int DesiredBots() {
    if (g_round.mode != kFfa && g_round.mode != kTdm) return 0;
    const int humans = HumansPresent();
    int n = g_set.bots < 0 ? g_set.botFill - humans : g_set.bots;
    n = n < 0 ? 0 : n > kBotMax ? kBotMax : n;
    return BotsAllowed(n, humans, HostJoinLimitFwd());  // players + bots stay within the mode's player limit
}

// ForceDestroyPawn (controller first, bNoDelete / Role fixed, Destroy again). If it is still there it
// is parked by the arena's retire (frozen, hidden, no collision, PHYS_None, 60000 uu down) and goes to
// the dead pool: never touched again. (The retire was blamed for the earlier crashes; those were the
// brawler crash at +0x31c5f7, see BotOrderable.)
void DiscardBotActor(void* a, const char* why) {
    if (!a || Deleted(a)) return;
    const std::string name = ObjectName(a);
    std::string how;
    if (ForceDestroyPawn(a, &how)) return;
    ArenaRemoveEnemy(a);
    g_botDeadPool.push_back(DeadBot{a, name});
    Log("pvpmodes: bots: %s (%s): not deleted (%s): parked in the dead pool (%u)", name.c_str(), why, how.c_str(),
        static_cast<unsigned>(g_botDeadPool.size()));
}
void DestroyBotActor(Bot& b) {
    void* a = b.actor;
    b.actor = nullptr;  // off every bot list first
    b.alive = false;
    b.target = nullptr;
    if (a && Health(a) > 0.f) DiscardBotActor(a, "removed");
}

void RemoveAllBots(const char* why) {
    if (g_bots.empty()) return;
    Log("pvpmodes: bots: removing %u (%s)", static_cast<unsigned>(g_bots.size()), why);
    for (auto& b : g_bots) {
        DestroyBotActor(b);
        if (g_players.count(b.id)) g_players[b.id].present = false;
    }
    g_bots.clear();
    g_dirtyTable = true;
}

// Nearest living human to `at` within 3000 uu (a bot's killer), or kNone.
uint8_t NearestHuman(const FVector& at) {
    uint8_t best = kNone;
    float bestD = 3000.f * 3000.f;
    LocalPlayer lp = ReadLocalPlayer();
    if (lp.pawn && !ServerModeActive() && Health(lp.pawn) > 0.f && Dist2(lp.location, at) < bestD) {
        bestD = Dist2(lp.location, at);
        best = LocalPlayerId();
    }
    const std::string map = CurrentMapName();
    for (auto& r : RemotePlayers())
        if (r.map == map && !(r.flags & kPlayerDead) && Dist2(r.location, at) < bestD) {
            bestD = Dist2(r.location, at);
            best = r.id;
        }
    return best;
}

bool HumanWithin(const FVector& at, float d) {
    LocalPlayer lp = ReadLocalPlayer();
    if (lp.pawn && !ServerModeActive() && Dist2(lp.location, at) < d * d) return true;
    const std::string map = CurrentMapName();
    for (auto& r : RemotePlayers())
        if (r.map == map && Dist2(r.location, at) < d * d) return true;
    return false;
}

const HordeClass* PickBotClass() {
    // Weapon variety by difficulty: melee / pistol / heavy chances (percent).
    static const int kMix[3][2] = {{60, 40}, {30, 45}, {15, 40}};  // melee, pistol; the rest heavy
    const int s = g_set.botSkill < 0 ? 0 : g_set.botSkill > 2 ? 2 : g_set.botSkill;
    const int roll = rand() % 100;
    const int want = roll < kMix[s][0] ? kKindMelee : roll < kMix[s][0] + kMix[s][1] ? kKindPistol : kKindHeavy;
    std::vector<const HordeClass*> pool, brawl, any;
    // Matrix 2-SubBay FFA 8 (23:17): every bot spawn failed. The list also holds the abstract ShockAI bases
    // (RangedAggressorPistol, ElectrifiedMeleeThug, ...), for which SpawnActor returns null, and the one real
    // class (SpawnedRangedAggressorPistol) was rarely picked. Only Spawned* classes are used when the map has one.
    bool haveSpawned = false;
    for (auto& c : g_hordeClasses)
        if (!EntryBad(c) && !g_botBadCls.count(c.cls) && ObjectName(c.cls).rfind("Spawned", 0) == 0) haveSpawned = true;
    for (auto& c : g_hordeClasses) {
        if (EntryBad(c) || g_botBadCls.count(c.cls)) continue;
        if (haveSpawned && ObjectName(c.cls).rfind("Spawned", 0) != 0) continue;
        if (c.tier >= 3) continue;  // PvP bots: no Nitro/Spider/Houdini (ceiling crawling, teleports)
        if (c.brawler) {
            if (g_set.botBrawlers) brawl.push_back(&c);  // off by default: see RangedSlotEmpty
            continue;
        }
        any.push_back(&c);
        if (c.kind == want) pool.push_back(&c);
    }
    if (pool.empty() && want == kKindMelee) pool = brawl;
    if (pool.empty()) pool = any;
    if (pool.empty()) pool = brawl;
    return pool.empty() ? nullptr : pool[static_cast<size_t>(rand()) % pool.size()];
}

void MakeOmniscient(void* a);

// Matrix 7-Science FFA 8 (22:26): every bot spawn failed. The cached class list was read just before a same-map
// reload, and the new level object landed at the old address, so LevelSwapped never fired. The cached class
// pointers then named other objects ("GiantMetalPipe", "AmmoFormulas"). An entry whose object name no longer
// matches its class name means the list is stale.
bool HordeClassesStale() {
    for (auto& c : g_hordeClasses) {
        std::string n = c.name;
        const size_t plus = n.find('+');
        if (plus != std::string::npos) n.resize(plus);
        if (!c.cls || Deleted(c.cls) || ObjectName(c.cls) != n) {
            Log("pvpmodes: horde/bots: cached enemy class list is stale (%s now names '%s'); reading it again", n.c_str(),
                c.cls ? ObjectName(c.cls).c_str() : "null");
            g_hordeClasses.clear();
            g_botBadCls.clear();
            return true;
        }
    }
    return false;
}

void SpawnBot(Bot& b, DWORD now) {
    PerfScope perf(g_spawnPerf, "bots: spawn");
    if (g_hordeClasses.empty() || HordeClassesStale()) LoadHordeClasses();
    const HordeClass* pick = PickBotClass();
    if (!pick) {
        if (!g_botsNoClassLogged) Log("pvpmodes: bots: this map has no spawnable Splicer class; no bots here");
        g_botsNoClassLogged = true;
        b.retryTick = now + 10000;
        return;
    }
    FVector at{};
    int32_t yaw = 0;
    if (!ArenaBotSpawnPoint(b.id, at, yaw)) {
        b.retryTick = now + 2000;
        return;
    }
    // SpawnActor fails when the pawn's cylinder would encroach on geometry: try a little higher and
    // nudged around the point, then a second class, before giving up on this point.
    static const float kNudge[][3] = {{0, 0, 40},   {0, 0, 80},   {80, 0, 60},   {-80, 0, 60},
                                      {0, 80, 60},  {0, -80, 60}, {60, 60, 100}, {-60, -60, 100}};
    void* a = nullptr;
    HordeClass e = *pick;
    int nulls = 0, wrong = 0;
    std::string wrongCls, tried;
    for (int round = 0; round < 2 && !a; ++round) {
        if (round == 1) {  // another usable class (never a brawler unless BotBrawlers: the +0x31c5f7 crash, user 2026-12-22)
            const HordeClass* other = nullptr;
            for (auto& c : g_hordeClasses)
                if (!EntryBad(c) && !g_botBadCls.count(c.cls) && c.cls != e.cls && (!c.brawler || g_set.botBrawlers) &&
                    c.tier < 3 && ObjectName(c.cls).rfind("Spawned", 0) == 0 && (!other || rand() % 2))
                    other = &c;
            if (!other) break;
            e = *other;
        }
        tried += (tried.empty() ? "" : ", ") + ObjectName(e.cls);
        for (auto& n : kNudge) {
            const FVector p{at.X + n[0], at.Y + n[1], at.Z + n[2]};
            void* x = SpawnActorOfClass(e.cls, p, FRotator{0, yaw, 0});
            if (!x) {
                ++nulls;
                continue;
            }
            if (!IsA(x, "Aggressor") || IsA(x, "Protector")) {
                ++wrong;
                wrongCls = ClassName(x);
                DiscardBotActor(x, "wrong kind");
                continue;
            }
            a = x;
            at = p;
            break;
        }
    }
    if (!a) {
        // Back-off: 1, 2, 4, then 8 s between attempts while the spawn points stay blocked.
        const int fails = b.spawnFails < 3 ? b.spawnFails : 3;
        ++b.spawnFails;
        Log("pvpmodes: bots: %s did not spawn near (%.0f, %.0f, %.0f) as %s: %d tries got no actor (blocked or "
            "encroaching), %d the wrong kind (%s); another point in %d s",
            kBotNames[b.id - kBotFirst], at.X, at.Y, at.Z, tried.c_str(), nulls, wrong,
            wrongCls.empty() ? "-" : wrongCls.c_str(), 1 << fails);
        b.retryTick = now + (1000u << fails);
        return;
    }
    // Never invulnerable (same checks as Horde: no-damage flag, the Fontaine/HumanAtlas archetype).
    const std::string resist = GetNameProp(a, "DamageResistanceSetName");
    std::string skins;
    {
        const int offSkins = FindPropertyOffset(a, "Skins");
        uintptr_t data = 0;
        int32_t num = 0;
        if (offSkins >= 0 && Rd(U(a) + offSkins, data) && Rd(U(a) + offSkins + 4, num) && num > 0 && num <= 8)
            for (int i = 0; i < num; ++i) {
                uintptr_t sk = 0;
                if (Rd(data + i * 4, sk) && sk) skins += ObjectName(reinterpret_cast<void*>(sk)) + " ";
            }
    }
    if (HasI(skins, "fontaine") || HasI(resist, "Invulnerable")) {
        // The engine picks a random loaded archetype of the class (7-Science: the HumanAtlas one 3 times
        // in a row for SpawnedRangedAggressorPistol). That class is not used for bots again on this map.
        // Matrix 2-SubBay FFA 8 (01:40): SpawnedRangedAggressorPistol is that map's only spawnable class, and
        // the archetype is about 1 spawn in 3; banning it at the first one left no bot all match. The class is
        // banned only after 3 such spawns, and never when no other Spawned* class is usable.
        static std::map<void*, int> s_invuln;
        static std::string s_invulnMap;
        if (s_invulnMap != g_map) s_invuln.clear(), s_invulnMap = g_map;
        bool otherSpawned = false;
        for (auto& c : g_hordeClasses)
            if (c.cls != e.cls && !c.brawler && !EntryBad(c) && !g_botBadCls.count(c.cls) &&
                ObjectName(c.cls).rfind("Spawned", 0) == 0)
                otherSpawned = true;
        const bool ban = ++s_invuln[e.cls] >= 3 && otherSpawned;
        if (ban) g_botBadCls.insert(e.cls);
        Log("pvpmodes: bots: %s spawned %s as the invulnerable archetype (%s); class %s %s",
            kBotNames[b.id - kBotFirst], ObjectName(a).c_str(), resist.empty() ? skins.c_str() : resist.c_str(),
            ObjectName(e.cls).c_str(), ban ? "not used for bots on this map" : "kept (retrying)");
        DiscardBotActor(a, "invulnerable archetype");
        b.retryTick = now + 1000;
        return;
    }
    const bool noDmg = GetBoolProp(a, "bDoNotTakeAnyDamage") == 1;
    if (noDmg) SetBoolProp(a, "bDoNotTakeAnyDamage", false);
    if (e.brawler) {
        std::string how;
        if (!MakeBrawler(a, how)) {
            g_hordeBad.insert(e.name);
            DiscardBotActor(a, "brawler failed");
            b.retryTick = now + 1000;
            return;
        }
    }
    // User 2026-12-22: bots have the players' health pool (PvpHealth), no skill multiplier; the damage table
    // (PvpModesTableDamage) gives them the players' damage too. Skill is aim and behavior only.
    const float hp = g_round.pvpHealth > 0 ? static_cast<float>(g_round.pvpHealth) : 100.f;
    SetFloatProp(a, "MaxHealth", hp);
    SetFloatProp(a, "Health", hp);
    SendHordeVariant(a, e.brawler, resist);
    if (g_set.botOmni) MakeOmniscient(a);
    b.actor = a;
    b.alive = true;
    b.target = nullptr;
    b.spawnFails = 0;
    b.spawnTick = now;
    b.huntTick = now + 1500;  // let PostBeginPlay / the controller settle before any order
    b.orderTick = 0;
    PlayerRec& p = g_players[b.id];
    p.present = true;
    p.dead = false;
    if (!p.joinTick) p.joinTick = now;
    g_dirtyTable = true;
    Log("pvpmodes: bots: %s spawned: %s (%s) hp %.0f at (%.0f, %.0f, %.0f)%s", kBotNames[b.id - kBotFirst],
        ObjectName(a).c_str(), e.brawler ? "brawler" : kKindName[e.kind], Health(a), at.X, at.Y, at.Z,
        noDmg ? "; no-damage flag cleared" : "");
}

// ---- Bot awareness and hunting ([Match] BotOmniscient, default on) ----------------------------------
// Native Splicer AI only reacts to what it sees/hears nearby and drops to low LOD out of view, so on a
// big map bots never met the player. With BotOmniscient each bot (bots only, not Horde or campaign
// enemies) gets its sight/hearing/lose-track ranges raised to [Match] BotSightRadius (default 10000 uu;
// the first version used 100000 plus bAlwaysSeePlayer, i.e. whole-map vision checks every tick) and
// stays at normal AI LOD. Hunting is by orders instead: AddForcedEnemy + ScriptedAttackTarget (what
// script ActionAttackTarget uses) and Investigate(their location) while it has no attack target, so it
// walks over. Orders go out 1.5 s after a spawn at the earliest, only to a bot that is alive, not
// pending delete and possessed by its controller, and again only when the target changed, moved more
// than 500 uu, or [Match] BotHuntInterval (default 6 s) passed.
struct OmniFloat {
    const char* name;
    float value;  // < 0: BotSightRadius
};
const OmniFloat kOmniFloats[] = {
    {"SightRadius", -1.f},
    {"HearingThreshold", -1.f},
    {"ViewDistance", -1.f},
    {"MinDistanceFromLastKnownLocationToLoseTarget", -1.f},
    {"PeripheralVision", -2.f},  // -2: the cosine -1 (all around)
    {"NormalVisionDecayTime", 60.f},
    {"SearchingVisionDecayTime", 60.f},
    {"AttackingVisionDecayTime", 60.f},
    {"PatrolVisionDecayTime", 60.f},
    {"LastRenderedForNormalLODDeltaTime", 100000.f},
    {"UnreachableTargetAttackTimeout", 60.f},
};
std::set<std::string> g_omniLogged;

void MakeOmniscient(void* a) {
    std::string what;
    for (auto& p : kOmniFloats) {
        const int off = FindPropertyOffset(a, p.name);
        float old = 0.f;
        if (off < 0 || !Rd(U(a) + off, old)) continue;
        const float v = p.value == -1.f ? g_set.botSight : p.value == -2.f ? -1.f : p.value;
        if (Wr(U(a) + off, v)) {
            char buf[96];
            snprintf(buf, sizeof(buf), "%s %g->%g, ", p.name, old, v);
            what += buf;
        }
    }
    const std::string cls = ClassName(a);
    if (g_omniLogged.insert(cls).second)
        Log("pvpmodes: bots: aware %s: %s", cls.c_str(), what.empty() ? "no perception properties found" : what.c_str());
}

struct HumanPawn {
    uint8_t id;
    void* pawn;
    FVector loc;
};
std::vector<HumanPawn> HumanPawns() {
    std::vector<HumanPawn> out;
    LocalPlayer lp = ReadLocalPlayer();
    if (lp.pawn && !ServerModeActive() && !Deleted(lp.pawn) && Health(lp.pawn) > 0.f)
        out.push_back(HumanPawn{LocalPlayerId(), lp.pawn, lp.location});
    // Curve test 5-Hephaestus (02:11): down Horde players keep a hidden body with health left, so rescues and the
    // director sent enemies to them ("507 uu from Guest3", Guest3 down) and the enemies never met the living one.
    // Players reported dead are skipped.
    std::set<uint8_t> dead;
    for (auto& r : RemotePlayers())
        if (r.flags & kPlayerDead) dead.insert(r.id);
    for (auto& [id, p] : PuppetBodies())
        if (p && !Deleted(p) && Health(p) > 0.f && !dead.count(id) && GetBoolProp(p, "bHidden") != 1) out.push_back(HumanPawn{id, p, ActorLoc(p)});
    return out;
}

void* CallPtr(void* obj, const wchar_t* fn) {
    void* r = nullptr;
    if (FunctionParmsSize(obj, fn) != 4 || !CallFunction(obj, fn, &r, sizeof(r))) return nullptr;
    return r;
}
bool CallWithPtr(void* obj, const wchar_t* fn, void* arg) {
    return FunctionParmsSize(obj, fn) == 4 && CallFunction(obj, fn, &arg, sizeof(arg));
}

// The crash at BioshockHD.exe+0x31c5f7 (reading 00000000), 4 laptop logs out of 4 with a crash-watch
// line plus 3 older logs that just end: every one 20-200 ms after the first hunt order to a "brawler"
// bot (7-Gauntlet SMG4, 2-SubBay Pistol1, 7-BossFight Pistol3, 1-Medical SMG3, ...); non-brawler bots
// took dozens of the same orders without a crash.
//   +0x31c5c0 is UAttackAction's "can this weapon hit the target" helper: (Weapon, bArg, bArg2) ->
//   if !bArg it calls Weapon->vfunc[0x30c](Target, ...) with no None check. Its caller here is
//   URangedAggressorAttackAction::execCanHitWithRangedWeapon (+0x32eb00, script native "CanHitWithRanged-
//   Weapon", from the native table at +0x1689064), which passes m_Pawn(+0x54)->RangedWeapon (pawn+0x108c:
//   CanAttackWithRangedWeapon +0x32eb60 checks the same slot, but with an IsValid test) and the script's
//   bool. RangedAggressorAttackAction.NotifyFinishedDodging calls CanHitWithRangedWeapon(false).
//   MakeBrawler sets RangedWeapon = None, so the first time a brawler's attack action asks, the engine
//   calls a virtual through a null pointer. The order only starts the attack behaviour sooner; a brawler
//   that finds a player on its own would crash the same way.
// So: brawlers are off by default for bots ([Match] BotBrawlers=0) and Horde ([Horde] Brawlers=0), and a
// RangedAggressor whose RangedWeapon slot is empty never gets an order.
bool RangedSlotEmpty(void* a) {
    if (!a || !IsA(a, "RangedAggressor")) return false;
    return GetObjectProp(a, "RangedWeapon") == nullptr;
}

// The bot's actor may take orders: alive, not pending delete, not parked by the arena, not in the dead
// pool, and possessed (Controller set, not deleted, and its Pawn is this actor). `why` names a failure.
bool BotOrderable(const Bot& b, const char** why) {
    void* a = b.actor;
    *why = "";
    if (!b.alive || !a) return *why = "no actor", false;
    if (Deleted(a)) return *why = "pending delete", false;
    if (Health(a) <= 0.f) return *why = "dead", false;
    if (ArenaRetired(a) || InDeadPool(a)) return *why = "retired/dead pool", false;
    if (RangedSlotEmpty(a)) return *why = "gun slot empty (brawler): never ordered", false;
    void* ctrl = GetObjectProp(a, "Controller");
    if (!ctrl) return *why = "no controller yet", false;
    if (Deleted(ctrl)) return *why = "controller deleted", false;
    if (GetObjectProp(ctrl, "Pawn") != a) return *why = "controller not possessing it", false;
    return true;
}

// ---- Horde: stuck-enemy rescue ([Horde] StuckEnemySeconds, default 120) ------------------------------
// Host. A wave enemy that has not been within ContactDistance (600 uu) of a living player, and has not
// hit one (OnHordeDamage), for StuckEnemySeconds is teleported to a floor-backed spawn candidate
// 600-1200 uu from the nearest living player (out of that player's sight first; FarMoveActor with the
// collision check, up to 8 points; velocity zeroed), woken up (AI LOD override, a memory write) and
// given that player as a forced enemy (AddForcedEnemy, the bots' safe order; never ScriptedAttackTarget
// or Investigate), only when it is alive and possessed by its controller. Its timer restarts. After
// StuckRescues teleports (default 2) the next one removes it instead (Destroy, else the dead pool): it
// counts as cleared, so a wave can never hang. Enemies below the navigation graph (2000 uu under its
// lowest point) or outside its bounds (3000 uu, when the scan was not capped) are handled at once.
// At most one rescue per 500 ms pass. Clients see the result through replication.
std::vector<void*> g_hordeDmgPawns;  // host, Horde wave: living player pawns (local + puppets)

void OnHordeDamage(void* victim, void* damager) {
    if (g_hordeDmgPawns.empty() || !damager || g_hordeEnemies.empty()) return;
    bool player = false;
    for (void* p : g_hordeDmgPawns) player |= p == victim;
    if (!player) return;
    void* who[3] = {damager, GetObjectProp(damager, "Instigator"), GetObjectProp(damager, "Owner")};
    const DWORD now = GetTickCount();
    for (auto& e : g_hordeEnemies)
        for (void* w : who)
            if (w && w == e.actor) {
                e.contactTick = e.hitTick = now;
                return;
            }
}

// Alive, not pending delete, not parked, not in a dead pool, possessed by its controller.
bool HordeEnemyOrderable(void* a, const char** why) {
    *why = "";
    if (!a) return *why = "no actor", false;
    if (Deleted(a)) return *why = "pending delete", false;
    if (Health(a) <= 0.f) return *why = "dead", false;
    if (ArenaRetired(a) || InHordeDeadPool(a)) return *why = "retired/dead pool", false;
    if (RangedSlotEmpty(a)) return *why = "gun slot empty (brawler)", false;
    void* ctrl = GetObjectProp(a, "Controller");
    if (!ctrl) return *why = "no controller", false;
    if (Deleted(ctrl)) return *why = "controller deleted", false;
    if (GetObjectProp(ctrl, "Pawn") != a) return *why = "controller not possessing it", false;
    return true;
}

bool OutOfWorld(const FVector& l) {
    if (!Finite(l)) return true;
    if (g_navPoints.empty()) return false;
    if (l.Z < g_navLo.Z - 2000.f) return true;
    if (g_navCapped) return false;
    return l.X < g_navLo.X - 3000.f || l.Y < g_navLo.Y - 3000.f || l.X > g_navHi.X + 3000.f ||
           l.Y > g_navHi.Y + 3000.f || l.Z > g_navHi.Z + 3000.f;
}

bool RescueHordeEnemy(HordeEnemy& e, const std::vector<HumanPawn>& humans, const char* why) {
    void* a = e.actor;
    if (Deleted(a) || Health(a) <= 0.f || ArenaRetired(a) || InHordeDeadPool(a)) return false;
    const FVector from = ActorLoc(a);
    const HumanPawn* t = nullptr;
    float best = 1e30f;
    for (auto& h : humans) {
        const float d = Finite(from) ? Dist2(h.loc, from) : 0.f;
        if (!t || d < best) {
            best = d;
            t = &h;
        }
    }
    if (!t) return false;
    // Straggler fix (user: rescued enemies landed 800-940 uu away on the same spot every time and never reached
    // the players). ArenaPointsAround sorts by the band's middle, so the first point was always the same one.
    // Now: the band tightens with each rescue (350-800, then 250-600, then 200-450), points on the player's
    // floor (|dZ| < 200) come first, the last rescue spot (+-300 uu) is skipped, and the pick is random among
    // the best few (out of sight first).
    static const float kBand[3][2] = {{350.f, 800.f}, {250.f, 600.f}, {200.f, 450.f}};
    const int bi = e.rescues < 2 ? e.rescues : 2;
    FVector raw[16];
    size_t hidden = 0;
    size_t rn = ArenaPointsAround(t->loc, kBand[bi][0], kBand[bi][1], raw, 16, &hidden);
    const char* src = "spawn point";
    if (!rn) rn = ArenaPointsAround(t->loc, 200.f, 1200.f, raw, 16, &hidden);
    if (!rn) {  // no arena candidates: Horde's own path nodes in the band, near the player's height
        src = "path node";
        hidden = 0;
        for (auto& p : g_navPoints) {
            const float d2 = Dist2(p, t->loc);
            if (d2 >= kBand[bi][0] * kBand[bi][0] && d2 <= 1200.f * 1200.f && fabsf(p.Z - t->loc.Z) < 300.f) {
                raw[rn++] = p;
                if (rn == 16) break;
            }
        }
    }
    // Order: same floor and hidden, same floor, other floor; never the last rescue spot.
    FVector pts[16];
    bool ph[16] = {};
    size_t n = 0, sameFloor = 0;
    for (int pass = 0; pass < 3; ++pass)
        for (size_t k = 0; k < rn; ++k) {
            const bool floor = fabsf(raw[k].Z - t->loc.Z) < 200.f, hid = k < hidden;
            if ((pass == 0 && !(floor && hid)) || (pass == 1 && !(floor && !hid)) || (pass == 2 && floor)) continue;
            if (e.rescuedOnce && Dist2(raw[k], e.lastRescue) < 300.f * 300.f) continue;
            ph[n] = hid;
            pts[n++] = raw[k];
            if (floor) ++sameFloor;
        }
    if (!n)
        for (size_t k = 0; k < rn; ++k) ph[n] = k < hidden, pts[n++] = raw[k];  // only the old spot is left
    // Random among the best few of the first group.
    const size_t top = sameFloor >= 2 ? (sameFloor < 4 ? sameFloor : 4) : (n < 3 ? n : 3);
    if (top > 1) {
        const size_t r = static_cast<size_t>(rand()) % top;
        std::swap(pts[0], pts[r]);
        std::swap(ph[0], ph[r]);
    }
    size_t used = SIZE_MAX;
    for (size_t k = 0; k < n; ++k)
        if (MoveActorTo(a, FVector{pts[k].X, pts[k].Y, pts[k].Z + 60.f}, false)) {
            used = k;
            break;
        }
    if (used == SIZE_MAX) {
        Log("pvpmodes: horde: rescue of %s (%s): FarMoveActor refused all %u points near %s", e.name.c_str(), why,
            static_cast<unsigned>(n), NameOf(t->id).c_str());
        return false;
    }
    const FVector to = ActorLoc(a);
    e.lastRescue = to;
    e.rescuedOnce = true;
    for (const char* prop : {"Velocity", "Acceleration"}) {
        const int off = FindPropertyOffset(a, prop);
        if (off >= 0) Wr(U(a) + off, FVector{0.f, 0.f, 0.f});
    }
    const int offLod = FindPropertyOffset(a, "NormalAILODOverrideTime");
    if (offLod >= 0) Wr(U(a) + offLod, 30.f);  // awake at normal AI LOD for 30 s (memory write, as ai.cpp)
    const int32_t yaw = static_cast<int32_t>(atan2f(t->loc.Y - to.Y, t->loc.X - to.X) * (32768.f / 3.14159265f)) & 0xFFFF;
    SetActorRotation(a, FRotator{0, yaw, 0});
    const char* whyNot = "";
    int forced = -1;
    if (!g_set.rescueEnemy)
        whyNot = "off ([Horde] RescueForcedEnemy=0)";
    else if (HordeEnemyOrderable(a, &whyNot) && t->pawn && !Deleted(t->pawn) && Health(t->pawn) > 0.f)
        forced = CallWithPtr(a, L"AddForcedEnemy", t->pawn) ? 1 : 0;
    ++e.rescues;
    ++g_round.directorMoves;
    g_dirtyRound = true;
    Log("pvpmodes: horde: rescued stuck enemy %s (%s) -> (%.0f, %.0f, %.0f), %.0f uu from %s (%s%s, try %u of %u; "
        "forced enemy %s; rescue %d; %s floor)",
        e.name.c_str(), why, to.X, to.Y, to.Z, sqrtf(Dist2(to, t->loc)), NameOf(t->id).c_str(), src,
        ph[used] ? ", out of sight" : "", static_cast<unsigned>(used + 1), static_cast<unsigned>(n),
        forced < 0 ? whyNot : forced ? "yes" : "refused", e.rescues, fabsf(to.Z - t->loc.Z) < 200.f ? "same" : "other");
    return true;
}

const char* Ordinal(int n) {
    static char b[16];
    snprintf(b, sizeof(b), "%d%s", n, n % 10 == 1 && n % 100 != 11 ? "st" : n % 10 == 2 && n % 100 != 12 ? "nd"
                                      : n % 10 == 3 && n % 100 != 13 ? "rd" : "th");
    return b;
}

// Returns the number of enemies removed (they count as cleared).
void HordeDirectorPass(DWORD now) {
    // Director (user 13:22): an enemy out of contact for 10 s is told to attack the nearest living player
    // (AddForcedEnemy, every 5 s), instead of waiting for sight or sound.
        const auto humans = HumanPawns();
        int told = 0;
        for (auto& e : g_hordeEnemies) {
            if (humans.empty() || (!e.bigDaddy && now - e.contactTick < 10000) || now - e.forcedAt < 5000) continue;
            e.forcedAt = now;
            const FVector l = ActorLoc(e.actor);
            const HumanPawn* best = nullptr;
            float bd = 1e18f;
            for (auto& h : humans)
                if (Dist2(h.loc, l) < bd) bd = Dist2(h.loc, l), best = &h;
            const char* whyNot = "";
            const bool ok = best && HordeEnemyOrderable(e.actor, &whyNot) && CallWithPtr(e.actor, L"AddForcedEnemy", best->pawn);
            if (ok) ++told;
            if (e.bigDaddy && !e.bdForcedLogged) {
                e.bdForcedLogged = true;
                Log("pvpmodes: horde: Big Daddy %s hostile to %s: %s", e.name.c_str(), best ? NameOf(best->id).c_str() : "-",
                    ok ? "yes (forced enemy)" : *whyNot ? whyNot : "AddForcedEnemy refused");
            }
        }
        static DWORD saidAt = 0;
        if (told && now - saidAt > 15000) {
            saidAt = now;
            Log("pvpmodes: horde director: %d enemies out of contact told to attack the nearest player", told);
        }
    
}
// Shift 45: where a Horde enemy is and what it is doing (stuck-enemy and last-enemy logs, so a wave that will not end
// can be read from the log): position, health, physics, controller, nearest living player, time since it moved / hit.
std::string HordeEnemyState(const HordeEnemy& e, DWORD now) {
    const FVector l = ActorLoc(e.actor);
    uint8_t phys = 0;
    if (e.actor && !Deleted(e.actor)) phys = *(reinterpret_cast<const uint8_t*>(e.actor) + 0x90);  // Actor.Physics (live actor)
    void* ctl = GetObjectProp(e.actor, "Controller");
    float bd = 1e18f, dz = 0.f;
    for (auto& pl : AlivePlayerLocations())
        if (Dist2(pl, l) < bd) bd = Dist2(pl, l), dz = l.Z - pl.Z;
    char b[256];
    snprintf(b, sizeof(b), "at (%.0f, %.0f, %.0f), hp %.0f, physics %u, controller %s, nearest player %.0f uu (dz %.0f), moved %lu s ago, hit %lu s ago, rescues %d",
             l.X, l.Y, l.Z, Health(e.actor), phys, ctl ? ObjectName(ctl).c_str() : "none", bd < 1e17f ? sqrtf(bd) : -1.f, dz,
             static_cast<unsigned long>((now - e.anchorTick) / 1000), static_cast<unsigned long>((now - e.hitTick) / 1000), e.rescues);
    return b;
}
int HordeRescuePass(DWORD now) {
    PerfScope perf(g_rescuePerf, "horde: rescue");
    const auto humans = HumanPawns();
    g_hordeDmgPawns.clear();
    for (auto& h : humans) g_hordeDmgPawns.push_back(h.pawn);
    if (humans.empty()) return 0;
    const DWORD stuckMs = static_cast<DWORD>(g_set.stuckMs);
    int removed = 0;
    bool didOne = false;
    for (size_t i = 0; i < g_hordeEnemies.size();) {
        HordeEnemy& e = g_hordeEnemies[i];
        const FVector l = ActorLoc(e.actor);
        const bool fell = OutOfWorld(l);
        // near a player but neither moving nor hitting anyone for StuckEnemySeconds + 20 s: as stuck as out of contact
        const bool idle = now - e.anchorTick >= stuckMs + 20000 && now - e.hitTick >= stuckMs + 20000;
        const bool stuck = now - e.contactTick >= stuckMs || idle;
        if (didOne || (!fell && !stuck) || static_cast<int32_t>(now - e.nextTry) < 0) {
            ++i;
            continue;
        }
        didOne = true;
        Log("pvpmodes: horde: stuck check %s: %s", e.name.c_str(), HordeEnemyState(e, now).c_str());
        char why[96];
        if (fell)
            snprintf(why, sizeof(why), "out of the world at (%.0f, %.0f, %.0f)", l.X, l.Y, l.Z);
        else if (now - e.contactTick < stuckMs)
            snprintf(why, sizeof(why), "near a player but still at (%.0f, %.0f, %.0f) with no hit for %lu s", l.X, l.Y, l.Z,
                     static_cast<unsigned long>((now - (e.anchorTick > e.hitTick ? e.anchorTick : e.hitTick)) / 1000));
        else
            snprintf(why, sizeof(why), "no contact for %lu s", static_cast<unsigned long>((now - e.contactTick) / 1000));
        if (e.rescues >= g_set.stuckRescues) {
            const bool gone = DiscardHordeActor(e.actor, e.name);
            Log("pvpmodes: horde: removed unreachable enemy %s (%s rescue; %s)%s", e.name.c_str(), Ordinal(e.rescues + 1),
                why, gone ? "" : " - not deleted at once: dead pool");
            g_hordeEnemies.erase(g_hordeEnemies.begin() + static_cast<long>(i));
            ++removed;
            continue;
        }
        if (RescueHordeEnemy(e, humans, why)) {
            e.contactTick = now;
            e.nextTry = now + 3000;
        } else {
            ++e.rescues;  // a failed try counts too, so an enemy nobody can reach is removed in the end
            e.nextTry = now + 10000;
        }
        ++i;
    }
    return removed;
}

// ---- Horde: last-enemy markers ([Horde] MarkLastEnemies, default on) ---------------------------------
// When a wave's remaining enemies (alive + still to spawn) drop to N or fewer, every living one gets a
// red marker (diamond + distance, through walls, edge-of-screen arrow when off-screen). N from
// [Horde] MarkLastTable (default waves 1-9: 1, 10-24: 3, 25+: 5), clamped to MarkLastBase..MarkLastMax.
// The host picks them every 500 ms and sends message 93 (positions + host object paths) to everyone;
// clients follow the matching replica every frame (RepFindByHostPath), else the sent position.
struct HordeMark {
    void* actor;       // host: the enemy; client: its replica (or null)
    std::string path;  // host object path
    FVector loc;
};
std::vector<HordeMark> g_hordeMarks;  // game thread
DWORD g_hordeMarksRecv = 0;           // client: last message
bool g_hordeMarksSent = false;        // host: the last message had marks

int MarkCountForWave(int wave) {
    int n = g_set.markBase;
    for (auto& [w, c] : g_set.markTable)
        if (wave >= w) n = c;
    if (n < g_set.markBase) n = g_set.markBase;
    if (n > g_set.markMax) n = g_set.markMax;
    return n;
}

void SendHordeMarks(bool reliable) {
    if (!IsNetActive()) return;
    std::vector<uint8_t> b{kWire, static_cast<uint8_t>(g_round.roundId & 0xFF), static_cast<uint8_t>(g_round.roundId >> 8),
                           g_round.wave, static_cast<uint8_t>(g_hordeMarks.size())};
    for (auto& m : g_hordeMarks) {
        const uint8_t* f = reinterpret_cast<const uint8_t*>(&m.loc);
        b.insert(b.end(), f, f + sizeof(FVector));
        const size_t n = m.path.size() > 150 ? 150 : m.path.size();
        b.push_back(static_cast<uint8_t>(n));
        b.insert(b.end(), m.path.begin(), m.path.begin() + static_cast<long>(n));
    }
    SendMsg(kMsgHordeMarks, b.data(), b.size(), kToAll, reliable);
}

void ClearHordeMarks() {
    const bool had = !g_hordeMarks.empty();
    g_hordeMarks.clear();
    if (IsHost() && (had || g_hordeMarksSent)) {
        SendHordeMarks(true);
        g_hordeMarksSent = false;
    }
    std::lock_guard<std::mutex> lk(g_uiLock);
    g_hordeMarksUi.clear();
}

// Host, every 500 ms during a Horde match.
void HordePickMarks(DWORD /*now*/) {
    PerfScope perf(g_markPerf, "horde: marks");
    const int n = g_set.markLast && g_round.waveActive ? MarkCountForWave(g_round.wave) : 0;
    std::vector<HordeMark> marks;
    if (n > 0 && static_cast<int>(g_round.hordeLeft) <= n)
        for (auto& e : g_hordeEnemies)
            if (!Deleted(e.actor) && Health(e.actor) > 0.f && !InHordeDeadPool(e.actor))
                marks.push_back(HordeMark{e.actor, e.path, ActorLoc(e.actor)});
    const bool changed = marks.size() != g_hordeMarks.size();
    if (changed && !marks.empty())
    {
        Log("pvpmodes: horde: marking the last %u enemies of wave %u (threshold %d)", static_cast<unsigned>(marks.size()),
            g_round.wave, n);
        for (auto& e : g_hordeEnemies)
            if (!Deleted(e.actor) && Health(e.actor) > 0.f && !InHordeDeadPool(e.actor))
                Log("pvpmodes: horde:   last enemy %s %s", e.name.c_str(), HordeEnemyState(e, GetTickCount()).c_str());
    }
    g_hordeMarks.swap(marks);
    if (!g_hordeMarks.empty()) {
        SendHordeMarks(false);
        g_hordeMarksSent = true;
    } else if (g_hordeMarksSent) {
        SendHordeMarks(true);
        g_hordeMarksSent = false;
    }
}

void OnHordeMarksMsg(uint8_t from, const uint8_t* p, size_t n) {
    if (from != 0 || IsHost() || n < 5 || p[0] != kWire) return;
    const size_t count = p[4];
    size_t i = 5;
    std::vector<HordeMark> marks;
    for (size_t k = 0; k < count; ++k) {
        if (i + sizeof(FVector) + 1 > n) return;
        HordeMark m{};
        memcpy(&m.loc, p + i, sizeof(FVector));
        i += sizeof(FVector);
        const size_t len = p[i++];
        if (i + len > n) return;
        m.path.assign(reinterpret_cast<const char*>(p + i), len);
        i += len;
        if (!Finite(m.loc)) continue;
        m.actor = m.path.empty() ? nullptr : RepFindByHostPath(m.path);
        marks.push_back(m);
    }
    g_hordeMarks.swap(marks);
    g_hordeMarksRecv = GetTickCount();
}

// Every machine, every frame: follow the marked actors, publish for the overlay.
void HordeMarksFrame(DWORD now) {
    const bool on = g_set.markLast && g_round.mode == kHorde && g_round.state == kMatch &&
                    (IsHost() || now - g_hordeMarksRecv < 2000);
    if (!on) {
        if (!g_hordeMarks.empty() || !g_hordeMarksUi.empty()) {
            g_hordeMarks.clear();
            std::lock_guard<std::mutex> lk(g_uiLock);
            g_hordeMarksUi.clear();
        }
        return;
    }
    if (g_hordeMarks.empty() && g_hordeMarksUi.empty()) return;
    PerfScope perf(g_markPerf, "horde: marks");
    std::vector<FVector> ui;
    for (auto& m : g_hordeMarks) {
        if (m.actor && !Deleted(m.actor) && Health(m.actor) > 0.f) {
            const FVector l = ActorLoc(m.actor);
            if (Finite(l)) m.loc = l;
        } else if (IsHost()) {
            continue;  // died since the last pick
        }
        ui.push_back(m.loc);
    }
    std::lock_guard<std::mutex> lk(g_uiLock);
    g_hordeMarksUi.swap(ui);
}

void HuntFrame(Bot& b, const std::vector<HumanPawn>& humans, DWORD now) {
    if (!g_set.botOmni || !b.alive || !b.actor || static_cast<int32_t>(now - b.huntTick) < 0) return;
    if (g_round.state == kCountdown) return;  // no orders while players are held (3-Market crash)
    b.huntTick = now + 1000;  // cheap check every second; orders only when needed (below)
    PerfScope perf(g_huntPerf, "bots: hunt");
    const char* why = "";
    if (!BotOrderable(b, &why)) {
        static int skipLogged = 0;
        if (skipLogged++ < 20) Log("pvpmodes: bots: %s: no orders (%s)", kBotNames[b.id - kBotFirst], why);
        return;
    }
    const FVector at = ActorLoc(b.actor);
    const HumanPawn* t = nullptr;
    float best = 1e30f;
    for (auto& h : humans)
        if (Dist2(h.loc, at) < best) {
            best = Dist2(h.loc, at);
            t = &h;
        }
    if (!t) return;
    const float dist = sqrtf(best);
    b.targetDist = dist;
    const bool newTarget = t->pawn != b.target;
    const bool moved = Dist2(t->loc, b.orderLoc) > 500.f * 500.f;
    const bool due = !b.orderTick || static_cast<int32_t>(now - b.orderTick) >= g_set.botHuntMs;
    if (!newTarget && !moved && !due) return;
    b.orderTick = now;
    b.orderLoc = t->loc;
    // Each order type behind [Match] BotHuntOrders (default "none": sight only). The +0x31c5f7 crashes
    // after an order were brawler bots with an empty RangedWeapon slot (see RangedSlotEmpty); those are
    // never ordered now and are off by default. "enemy" was sent dozens of times to non-brawlers without
    // a crash, but stays opt-in until a test run proves it.
    const int orders = g_set.botOrders;
    if (orders & kOrderLod) {
        float lod = static_cast<float>(g_set.botHuntMs) / 1000.f + 2.f;
        if (FunctionParmsSize(b.actor, L"SetNormalAILODOverrideTime") == 4)
            CallFunction(b.actor, L"SetNormalAILODOverrideTime", &lod, sizeof(lod));
    }
    if (newTarget) {
        const bool forced = (orders & kOrderEnemy) && CallWithPtr(b.actor, L"AddForcedEnemy", t->pawn);
        Log("pvpmodes: bots: %s hunts %s (%.0f uu away; forced enemy %d; orders%s%s%s%s%s)", kBotNames[b.id - kBotFirst],
            NameOf(t->id).c_str(), dist, forced, orders ? "" : " none (sight only)", orders & kOrderEnemy ? " enemy" : "", orders & kOrderAttack ? " attack" : "",
            orders & kOrderInvestigate ? " investigate" : "", orders & kOrderLod ? " lod" : "");
        b.target = t->pawn;
    }
    void* att = CallPtr(b.actor, L"GetAttackTarget");
    if ((orders & kOrderAttack) && att != t->pawn) CallWithPtr(b.actor, L"ScriptedAttackTarget", t->pawn);
    if ((orders & kOrderInvestigate) && !att && dist > 1200.f && FunctionParmsSize(b.actor, L"Investigate") == 24) {
        FVector p[2] = {t->loc, FVector{(t->loc.X - at.X) / dist, (t->loc.Y - at.Y) / dist, 0.f}};
        CallFunction(b.actor, L"Investigate", p, sizeof(p));
    }
    b.attacking = att == t->pawn;
}

void LogBotStatus(const Bot& b) {
    const char* why = "";
    if (!b.alive || !b.actor || Deleted(b.actor)) {
        Log("pvpmodes: bots:  %s: dead/waiting (respawn in %.1f s)", kBotNames[b.id - kBotFirst],
            static_cast<int32_t>(b.retryTick - GetTickCount()) / 1000.f);
        return;
    }
    const bool ok = BotOrderable(b, &why);
    const FVector l = ActorLoc(b.actor);
    uint32_t flags = 0, coll = 0;
    Rd(U(b.actor) + 0xCC, flags);
    Rd(U(b.actor) + 0x2F8, coll);
    uint8_t lod = 0;
    const int offLod = FindPropertyOffset(b.actor, "AI_LOD_Level");
    if (offLod >= 0) Rd(U(b.actor) + offLod, lod);
    Log("pvpmodes: bots:  %s: %s at (%.0f, %.0f, %.0f) hp %.0f, target %.0f uu%s, hidden %d, collision %d, AI LOD %u, "
        "orders %s%s",
        kBotNames[b.id - kBotFirst], ObjectName(b.actor).c_str(), l.X, l.Y, l.Z, Health(b.actor), b.targetDist,
        b.attacking ? " (attacking)" : "", (flags & 0x40) ? 1 : 0, (coll & 0x1) ? 1 : 0, lod, ok ? "ok" : why,
        ArenaRetired(b.actor) ? ", RETIRED by the arena" : "");
}

// Every 10 s: live bot actors in the level vs. the ones we track, so leaks show up in the log.
void LogBotActorCount() {
    LocalPlayer lp = ReadLocalPlayer();
    int tracked = 0, livingAi = 0, strays = 0, retired = 0, poolPresent = 0;
    for (auto& b : g_bots) tracked += b.alive && b.actor && !Deleted(b.actor) ? 1 : 0;
    std::string strayNames;
    for (auto& [d, a] : FindNearestActors("Aggressor", lp.location, 400)) {
        if (Deleted(a) || Health(a) <= 0.f) continue;
        ++livingAi;
        bool mine = false;
        for (auto& b : g_bots) mine |= b.actor == a;
        if (mine) continue;
        if (InDeadPool(a)) {
            ++poolPresent;
        } else if (ArenaRetired(a)) {
            ++retired;
        } else {
            ++strays;
            if (strayNames.size() < 200) strayNames += ObjectName(a) + " ";
        }
    }
    // Forget dead-pool entries whose actor is gone (deleted, or its memory reused by another object).
    size_t gone = 0;
    for (auto it = g_botDeadPool.begin(); it != g_botDeadPool.end();)
        if (Deleted(it->actor) || ObjectName(it->actor) != it->name) {
            it = g_botDeadPool.erase(it);
            ++gone;
        } else {
            ++it;
        }
    Log("pvpmodes: bots: actors: %d tracked bot(s) alive, %d living Splicers in the level (%d dead-pool still there, "
        "%d retired by the arena, %d others%s%s); dead pool %u (%u gone since last time)",
        tracked, livingAi, poolPresent, retired, strays, strays ? ": " : "", strayNames.c_str(),
        static_cast<unsigned>(g_botDeadPool.size()), static_cast<unsigned>(gone));
}

// Countdown: move a living bot to a fresh spot (never destroy or retire it). FarMoveActor with the
// collision test first, then SetLocation; velocity reset. If both fail it stays where it is.
bool MoveBot(Bot& b) {
    const char* why = "";
    if (!BotOrderable(b, &why)) {
        Log("pvpmodes: bots: %s not moved for the match (%s)", kBotNames[b.id - kBotFirst], why);
        return false;
    }
    FVector at{};
    int32_t yaw = 0;
    if (!ArenaBotSpawnPoint(b.id, at, yaw)) {
        Log("pvpmodes: bots: %s not moved for the match (no spawn point); stays where it is", kBotNames[b.id - kBotFirst]);
        return false;
    }
    const FVector to{at.X, at.Y, at.Z + 60.f};
    bool ok = MoveActorTo(b.actor, to, false);
    const char* how = "FarMoveActor";
    if (!ok && FunctionParmsSize(b.actor, L"SetLocation") == 16) {
        struct {
            FVector loc;
            int32_t ret;
        } p{to, 0};
        ok = CallFunction(b.actor, L"SetLocation", &p, sizeof(p)) && p.ret;
        how = "SetLocation";
    }
    if (!ok) {
        Log("pvpmodes: bots: %s not moved for the match (FarMoveActor and SetLocation refused (%.0f, %.0f, %.0f)); "
            "stays where it is", kBotNames[b.id - kBotFirst], to.X, to.Y, to.Z);
        return false;
    }
    const int offVel = FindPropertyOffset(b.actor, "Velocity");
    if (offVel >= 0) Wr(U(b.actor) + offVel, FVector{0.f, 0.f, 0.f});
    b.target = nullptr;
    b.orderTick = 0;
    b.huntTick = GetTickCount() + 500;
    Log("pvpmodes: bots: %s moved to (%.0f, %.0f, %.0f) for the match (%s)", kBotNames[b.id - kBotFirst], to.X, to.Y,
        to.Z, how);
    return true;
}

void UpdateBotMarks() {
    std::vector<BotMark> marks;
    if (g_set.botTags && IsHost())
        for (auto& b : g_bots)
            if (b.alive && b.actor && !Deleted(b.actor) && Health(b.actor) > 0.f)
                marks.push_back(BotMark{kBotNames[b.id - kBotFirst], ActorLoc(b.actor)});
    std::lock_guard<std::mutex> lk(g_uiLock);
    g_botMarks.swap(marks);
}

void BotsFrameInner(DWORD now);
void BotsFrame(DWORD now) {
    static DWORD last = 0;
    if (now - last < 250) return;
    last = now;
    PerfScope perf(g_botPerf, "bots");
    BotsFrameInner(now);
}

void BotsFrameInner(DWORD now) {
    const std::string map = CurrentMapName();
    static uintptr_t s_lvlSwap6 = 0;  // same-map reloads too (see LevelSwapped)
    if (LevelSwapped(s_lvlSwap6) | (map != g_botsMap)) {  // the level that owned them is gone
        g_bots.clear();
        g_botDeadPool.clear();
        g_botBadCls.clear();
        g_botsMap = map;
        g_botsNoClassLogged = false;
    }
    const bool running = (g_round.mode == kFfa || g_round.mode == kTdm) &&
                         (g_round.state == kWarmup || g_round.state == kCountdown || g_round.state == kMatch) &&
                         PlayableMap(map) && !ServerModeActive() && ReadLocalPlayer().pawn;
    if (!running || (g_set.bots == 0 && g_bots.empty())) {
        RemoveAllBots(running ? "bots off" : "round not running");
        UpdateBotMarks();
        g_botsSeenState = g_round.state;
        return;
    }
    if (g_round.state == kCountdown && g_botsSeenState != kCountdown) {  // fresh places for the match
        Log("pvpmodes: bots: countdown: re-placing %u bot(s)", static_cast<unsigned>(g_bots.size()));
        for (auto& b : g_bots) {
            if (b.alive && b.actor) {
                MoveBot(b);  // a living bot is moved, or stays; never destroyed or retired here
                continue;
            }
            if (!b.leaving) b.retryTick = now;  // waiting to respawn: spawn for the match right away
        }
    }
    g_botsSeenState = g_round.state;
    if (IsNetActive() && !g_botsRepAsked) {  // clients see host-run enemies only through replication
        g_botsRepAsked = true;
        RepCommand("rep on");
    }
    // Deaths.
    for (auto it = g_bots.begin(); it != g_bots.end();) {
        Bot& b = *it;
        if (b.alive && !BotAlive(b)) {
            b.alive = false;
            b.deadTick = now;
            b.retryTick = now + static_cast<DWORD>(g_set.botRespawnMs);
            const uint8_t killer = b.actor ? NearestHuman(ActorLoc(b.actor)) : kNone;
            Log("pvpmodes: bots: %s died (killer %s)", kBotNames[b.id - kBotFirst],
                killer == kNone ? "none" : NameOf(killer).c_str());
            b.actor = nullptr;  // the corpse stays; nothing of the old life is touched again
            b.target = nullptr;
            b.attacking = false;
            b.targetDist = -1.f;
            PvpBotKill(b.id, killer, killer == kNone ? "" : "kill");
            if (b.leaving) {
                Log("pvpmodes: bots: %s removed (a human joined)", kBotNames[b.id - kBotFirst]);
                g_players[b.id].present = false;
                g_dirtyTable = true;
                it = g_bots.erase(it);
                continue;
            }
        }
        ++it;
    }
    // Fill / trim.
    const int want = DesiredBots();
    int have = 0;
    for (auto& b : g_bots) have += b.leaving ? 0 : 1;
    for (auto& b : g_bots)  // a human left again: a leaving bot stays after all
        if (b.leaving && have < want) {
            b.leaving = false;
            ++have;
        }
    while (have < want) {
        uint8_t id = kNone;
        for (int i = 0; i < kBotMax && id == kNone; ++i) {
            bool used = false;
            for (auto& b : g_bots) used |= b.id == kBotFirst + i;
            if (!used) id = static_cast<uint8_t>(kBotFirst + i);
        }
        if (id == kNone) break;
        Bot b;
        b.id = id;
        b.retryTick = now;
        g_bots.push_back(b);
        ++have;
        Log("pvpmodes: bots: %s joins (%d human(s), %d bot(s) wanted, %s)", kBotNames[id - kBotFirst], HumansPresent(), want,
            kSkillName[g_set.botSkill < 0 || g_set.botSkill > 2 ? 1 : g_set.botSkill]);
    }
    while (have > want) {
        auto pick = g_bots.end();
        for (auto it = g_bots.begin(); it != g_bots.end(); ++it)
            if (!it->leaving && (pick == g_bots.end() || !it->alive)) pick = it;
        if (pick == g_bots.end()) break;
        --have;
        if (!pick->alive || !HumanWithin(ActorLoc(pick->actor), 2500.f)) {
            Log("pvpmodes: bots: %s removed (%s)", kBotNames[pick->id - kBotFirst], pick->alive ? "out of sight" : "dead");
            DestroyBotActor(*pick);
            g_players[pick->id].present = false;
            g_dirtyTable = true;
            g_bots.erase(pick);
        } else {
            pick->leaving = true;
            Log("pvpmodes: bots: %s leaves at its next death", kBotNames[pick->id - kBotFirst]);
        }
    }
    // Spawns: at most one attempt per pass (4 per second), the bots taking turns.
    static size_t s_spawnTurn = 0;
    for (size_t i = 0; i < g_bots.size(); ++i) {
        Bot& b = g_bots[(s_spawnTurn + i) % g_bots.size()];
        if (b.alive || b.leaving || static_cast<int32_t>(now - b.retryTick) < 0) continue;
        SpawnBot(b, now);
        s_spawnTurn = (s_spawnTurn + i + 1) % g_bots.size();
        break;
    }
    // Hunting, name tags, a status line per bot every 10 s.
    const auto humans = HumanPawns();
    for (auto& b : g_bots) HuntFrame(b, humans, now);
    UpdateBotMarks();
    static DWORD lastStatus = 0;
    if (!g_bots.empty() && now - lastStatus > 10000) {
        lastStatus = now;
        Log("pvpmodes: bots: status (%u bot(s), %u human pawn(s))", static_cast<unsigned>(g_bots.size()),
            static_cast<unsigned>(humans.size()));
        for (auto& b : g_bots) LogBotStatus(b);
        LogBotActorCount();
        Log("pvpmodes: perf: bots %.1f ms in %u passes over 10 s (max %.1f) | spawn %.1f ms in %u (max %.1f) | hunt "
            "%.1f ms in %u (max %.1f)",
            g_botPerf.totalMs, g_botPerf.calls, g_botPerf.maxMs, g_spawnPerf.totalMs, g_spawnPerf.calls,
            g_spawnPerf.maxMs, g_huntPerf.totalMs, g_huntPerf.calls, g_huntPerf.maxMs);
        g_botPerf.Reset();
        g_spawnPerf.Reset();
        g_huntPerf.Reset();
    }
}

bool HostBotsInPlay() { return IsHost() && !g_bots.empty(); }
bool IsBotIdFwd(uint8_t id) { return IsBotId(id); }
const char* BotNameOf(uint8_t id) { return IsBotId(id) ? kBotNames[id - kBotFirst] : nullptr; }

void ResetScores() {
    // Shift 45: a player who left (Guest3, stopped after a Horde match) stayed in g_players with his old deaths and
    // showed in the next TDM standings as "Player 3 0/1". A new match or round starts with only the players still
    // here; the host's table (sent to every client, which replaces its own) then has no row for him.
    if (IsHost())
        for (auto it = g_players.begin(); it != g_players.end();) {
            if (!it->second.present && !IsBotId(it->first)) {
                Log("pvpmodes: %s (%u) left before this round: off the standings and team rosters", NameOf(it->first).c_str(),
                    it->first);
                it = g_players.erase(it);
                g_dirtyTable = true;
            } else {
                ++it;
            }
        }
    for (auto& [id, p] : g_players) {
        p.kills = p.deaths = 0;
    }
    g_round.teamScore[0] = g_round.teamScore[1] = 0;
    g_round.winnerId = g_round.winnerTeam = kNone;
    g_round.wave = 0;
    g_round.hordeKills = g_round.hordeLeft = 0;
    g_round.directorMoves = 0;
    g_round.hordeAlive = 0;
    g_round.waveActive = g_round.hordeWon = false;
    g_round.intermissionEnd = 0;
    g_dirtyTable = g_dirtyRound = true;
}

void EnterState(uint8_t st, DWORD lenMs) {
    const uint8_t prev = g_round.state;
    if (st == kWarmup || (st == kCountdown && prev != kWarmup && prev != kCountdown)) ++g_round.roundId;
    g_round.state = st;
    g_stateStart = GetTickCount();
    g_round.endTick = lenMs ? g_stateStart + lenMs : 0;
    g_dirtyRound = true;
    // Horde: every state change is a round boundary (results, warmup, countdown, a new match, restart):
    // nothing of the previous round may survive into the next wave.
    if (g_round.mode == kHorde) HordeRoundRestart(kStateName[st < kStates ? st : 0]);
    if (st == kWarmup || st == kIdle) ResetScores();
    if (st == kCountdown) {
        ResetScores();
        Rebalance();
    }
    if (st == kMatch && g_round.mode == kHorde) {
        LoadHordeClasses();
        LoadNavPoints();
        StartWave();
    }
    Log("pvpmodes: host: %s -> %s%s", kStateName[prev < kStates ? prev : 0], kStateName[st],
        lenMs ? (" (" + std::to_string(lenMs / 1000) + " s)").c_str() : "");
    OnLocalRoundChange();
}

void ComputeWinner() {
    g_round.winnerId = kNone;
    g_round.winnerTeam = kNone;
    if (g_round.mode == kFfa) {
        int best = -1, bestDeaths = 0, tied = 0;
        for (auto& [id, p] : g_players) {
            if (g_round.hostServer && id == 0) continue;
            if (!p.present && p.kills == 0 && p.deaths == 0) continue;  // left without playing: not on the board
            if (p.kills > best || (p.kills == best && p.deaths < bestDeaths)) {
                best = p.kills;
                bestDeaths = p.deaths;
                g_round.winnerId = id;
                tied = 0;
            } else if (p.kills == best && p.deaths == bestDeaths) {
                ++tied;
            }
        }
        // Placements test: a tie for first (same kills and deaths) used to name the lowest id as the winner.
        if (tied) {
            g_round.winnerId = kNone;
            g_round.winnerTeam = 2;  // FFA: draw
        }
    } else if (g_round.mode == kTdm) {
        g_round.winnerTeam = g_round.teamScore[0] > g_round.teamScore[1]   ? 0
                             : g_round.teamScore[1] > g_round.teamScore[0] ? 1
                                                                           : 2;
    } else if (g_round.mode == kHorde) {
        g_round.winnerTeam = g_round.hordeWon ? 0 : 1;
    }
}

void EndMatch(const char* why) {
    if (g_round.state != kMatch && g_round.state != kCountdown && g_round.state != kWarmup) return;
    ComputeWinner();
    Log("pvpmodes: match over: %s", why);
    EnterState(kResults, static_cast<DWORD>(g_set.resultsSec) * 1000u);
}

void ApplyModeSettings() {
    g_round.mode = g_set.mode;
    g_round.ff = g_set.friendlyFire;
    g_round.killLimit = static_cast<uint16_t>(g_set.killLimit);
    g_round.timeLimitSec = static_cast<uint16_t>(g_set.timeLimitMin * 60);
    g_round.hordeWaves = static_cast<uint8_t>(g_set.hordeWaves > 255 ? 255 : g_set.hordeWaves);
    g_round.pvpHealth = static_cast<uint16_t>(g_set.pvpHealth);
    g_round.hostServer = ServerModeActive();
    g_dirtyRound = true;
}

void SetMode(uint8_t mode) {
    const uint8_t prev = g_round.mode;
    if (prev == kHorde) HordeRoundRestart("mode change");
    g_set.mode = mode;
    ApplyModeSettings();
    for (auto& [id, p] : g_players) p.team = kNone;
    // Damage between players: on for FFA/TDM, off for Horde (players are on one side).
    if (mode == kFfa || mode == kTdm) {
        if (!PvpEnabled()) PvpCommand("pvp on");
    } else if (mode == kHorde) {
        if (PvpEnabled()) PvpCommand("pvp off");
        RepCommand("rep on");  // clients only see host-spawned enemies through host-run replication
    }
    Log("pvpmodes: mode %s -> %s", kModeName[prev], kModeName[mode]);
    g_map = CurrentMapName();
    EnterState(mode == kOff || !PlayableMap(g_map) ? kIdle : kWarmup,
               mode != kOff && g_set.warmupSec ? static_cast<DWORD>(g_set.warmupSec) * 1000u : 0);
    AssignTeams();
    std::lock_guard<std::mutex> lk(g_uiLock);
    g_uiSet = g_set;
}

void NextMap() {
    auto rot = RotationList();
    if (rot.empty()) {
        EnterState(kWarmup, g_set.warmupSec ? static_cast<DWORD>(g_set.warmupSec) * 1000u : 0);
        return;
    }
    size_t idx = 0;
    const std::string cur = CurrentMapName();
    for (size_t i = 0; i < rot.size(); ++i)
        if (_stricmp(rot[i].substr(0, rot[i].find_first_of("#?")).c_str(), cur.c_str()) == 0) idx = (i + 1) % rot.size();
    Log("pvpmodes: rotation: next map %s", rot[idx].c_str());
    g_travelStart = GetTickCount();
    EnterState(kTravel, 0);
    std::string cmd = "travel " + rot[idx];
    HandleGameSyncCommand(cmd.c_str());
}

void HostFrame(DWORD now) {
    BotsFrame(now);
    // Map change (travel, load): a new warmup on the new map.
    const std::string map = CurrentMapName();
    static uintptr_t s_lvlSwap7 = 0;  // same-map reloads too (see LevelSwapped)
    const bool newMap = map != g_map;
    if (LevelSwapped(s_lvlSwap7) | newMap) {
        g_map = map;
        g_hordeEnemies.clear();  // the level that owned them is gone
        g_hordeClasses.clear();
        g_hordeCandidates.clear();
        g_hordeBad.clear();
        g_hordeSpawnFails.clear();
        g_navPoints.clear();
        if (g_round.mode != kOff && newMap) {  // a same-map reload: pvpmatch's arrival handling runs the round
            Log("pvpmodes: map is now '%s'", map.c_str());
            EnterState(PlayableMap(map) ? kWarmup : kIdle,
                       PlayableMap(map) && g_set.warmupSec ? static_cast<DWORD>(g_set.warmupSec) * 1000u : 0);
        }
    }
    if (g_round.mode == kOff) return;
    if (g_round.state == kIdle && PlayableMap(map)) EnterState(kWarmup, g_set.warmupSec ? g_set.warmupSec * 1000u : 0);

    // Presence and dead flags.
    static DWORD lastScan = 0;
    if (now - lastScan > 250) {
        lastScan = now;
        auto ids = PresentIds();
        std::set<uint8_t> present(ids.begin(), ids.end());
        std::map<uint8_t, bool> deadNow;
        LocalPlayer lp = ReadLocalPlayer();
        deadNow[LocalPlayerId()] = lp.pawn && Health(lp.pawn) <= 0.f;
        for (auto& r : RemotePlayers()) deadNow[r.id] = (r.flags & kPlayerDead) != 0;
        for (auto& b : g_bots) {  // bots count as players (scoreboard, warmup MinPlayers, teams)
            ids.push_back(b.id);
            present.insert(b.id);
            deadNow[b.id] = !b.alive;
        }
        for (uint8_t id : ids)
            if (!g_players.count(id)) {
                g_players[id].joinTick = now;
                g_dirtyTable = true;
                Log("pvpmodes: %s (%u) is in the game", NameOf(id).c_str(), id);
            }
        for (auto& [id, p] : g_players) {
            const bool pr = present.count(id) != 0;
            if (pr != p.present) {
                p.present = pr;
                g_dirtyTable = true;
            }
            const bool dead = pr && deadNow[id];
            if (dead != p.dead) {
                p.dead = dead;
                g_dirtyTable = true;
                // Horde has no kill feed (PvP off): count deaths here.
                if (dead && g_round.mode == kHorde && g_round.state == kMatch) p.deaths++;
            }
        }
        AssignTeams();
    }

    const DWORD rem = Remaining(g_round.endTick);
    switch (g_round.state) {
        case kWarmup: {
            int n = 0;
            for (auto& [id, p] : g_players) n += p.present ? 1 : 0;
            const int need = g_round.mode == kHorde ? 1 : g_set.minPlayers;
            if (!g_set.warmupSec) break;
            if (n < need) {  // hold the timer until enough players are here
                if (rem + 1000 < static_cast<DWORD>(g_set.warmupSec) * 1000u) {
                    g_round.endTick = now + static_cast<DWORD>(g_set.warmupSec) * 1000u;
                    g_dirtyRound = true;
                }
                break;
            }
            // Coordinator review 2026-12-22 (Medical FFA warmup: guests 6000-7700 uu from the host, at the level's
            // load points): once everyone is here, warmup gets the match-start placement too (near radius / team
            // bases); the countdown places everyone again from where they wandered.
            static uint16_t warmPlaced = 0xFFFF;
            if ((g_round.mode == kFfa || g_round.mode == kTdm) && warmPlaced != g_round.roundId &&
                n == static_cast<int>(g_players.size()) && rem > 4000) {
                warmPlaced = g_round.roundId;
                Log("pvpmodes: warmup: all %d players here, placing them (near spawns / team bases)", n);
                ArenaAssignMatchSpawns();
            }
            if (g_round.endTick && rem == 0) EnterState(kCountdown, static_cast<DWORD>(g_set.countdownSec) * 1000u);
            break;
        }
        case kCountdown:
            if (rem == 0) EnterState(kMatch, g_round.timeLimitSec ? g_round.timeLimitSec * 1000u : 0);
            break;
        case kMatch:
            if (g_round.timeLimitSec && g_round.endTick && rem == 0) {
                EndMatch("time limit");
                break;
            }
            if (g_round.mode == kHorde) HordeFrame(now);
            break;
        case kResults:
            if (rem == 0) NextMap();
            break;
        case kTravel:
            if (now - g_travelStart > 90000) {
                Log("pvpmodes: travel did not happen; restarting on this map");
                EnterState(kWarmup, g_set.warmupSec ? static_cast<DWORD>(g_set.warmupSec) * 1000u : 0);
            }
            break;
        default: break;
    }
}

// ---- Message handlers (clients) ----------------------------------------------------------------------
void OnRoundMsg(uint8_t from, const uint8_t* data, size_t len) {
    if (from != 0 || IsHost() || len < sizeof(RoundMsg)) return;
    RoundMsg m;
    memcpy(&m, data, sizeof(m));
    if (m.ver != kWire || m.mode >= kModes || m.state >= kStates) return;
    const DWORD now = GetTickCount();
    g_round.mode = m.mode;
    g_round.state = m.state;
    g_round.roundId = m.roundId;
    g_round.ff = (m.flags & kFlagFF) != 0;
    g_round.hostServer = (m.flags & kFlagHostServer) != 0;
    g_round.waveActive = (m.flags & kFlagWaveActive) != 0;
    g_round.hordeWon = (m.flags & kFlagHordeWon) != 0;
    g_round.killLimit = m.killLimit;
    g_round.timeLimitSec = m.timeLimitSec;
    g_round.endTick = (m.flags & kFlagTimer) ? now + m.remainingMs + (m.remainingMs ? 0 : 1) : 0;
    g_round.intermissionEnd = m.intermissionMs ? now + m.intermissionMs : 0;
    g_round.wave = m.wave;
    g_round.hordeWaves = m.hordeWaves;
    g_round.hordeAlive = m.hordeAlive;
    g_round.hordeKills = m.hordeKills;
    g_round.directorMoves = m.reserved[0];
    g_round.hordeLeft = m.hordeLeft;
    g_round.teamScore[0] = m.teamScore[0];
    g_round.teamScore[1] = m.teamScore[1];
    g_round.winnerId = m.winnerId;
    g_round.winnerTeam = m.winnerTeam;
    g_round.pvpHealth = static_cast<uint16_t>(m.pvpHealth10 * 10);
    OnLocalRoundChange();
    RefreshUi();
}

void OnTableMsg(uint8_t from, const uint8_t* data, size_t len) {
    if (from != 0 || IsHost() || len < 2) return;
    TableMsg t{};
    memcpy(&t, data, len < sizeof(t) ? len : sizeof(t));
    if (t.ver != kWire || t.n > kMaxTable || len < 2 + t.n * sizeof(TableEntry)) return;
    g_players.clear();
    for (int i = 0; i < t.n; ++i) {
        PlayerRec p;
        p.team = t.e[i].team;
        p.kills = t.e[i].kills;
        p.deaths = t.e[i].deaths;
        p.present = (t.e[i].flags & 1) != 0;
        p.dead = (t.e[i].flags & 2) != 0;
        g_players[t.e[i].id] = p;
    }
    RefreshUi();
}

// ---- Per frame -----------------------------------------------------------------------------------------
std::vector<std::string> TakeMenuQueue() {
    std::lock_guard<std::mutex> lk(g_uiLock);
    std::vector<std::string> q;
    q.swap(g_menuQueue);
    return q;
}

// Popups during a round (first PvP test, 2026-12-22): the loadout grant queues one-time help popups ("You got
// SPECIAL AMMO ... Press Any Key To Close", the Warning movie) and training tips. Each one pauses this copy
// (LevelInfo.Pauser) mid-round while the other players run on. While a round is in warmup, countdown or match:
// ShockPlayerController.SuppressTrainingMessages is held on (restored when the round ends), and a pause that
// lasts 0.75 s is ended with `stopmovie warning` + ForceUnpause (what the popup's own close does).
void PvpPopupGuard(DWORD now) {
    static bool s_suppressed = false, s_oldSuppress = false;
    static void* s_pc = nullptr;
    static DWORD s_pausedSince = 0, s_lastClose = 0;
    static int s_closed = 0;
    const bool active = g_round.mode != kOff && (g_round.state == kWarmup || g_round.state == kCountdown || g_round.state == kMatch);
    LocalPlayer lp = ReadLocalPlayer();
    void* pc = lp.controller;
    const int offSup = pc ? FindPropertyOffset(pc, "SuppressTrainingMessages") : -1;
    if (active && pc && offSup >= 0 && (!s_suppressed || pc != s_pc)) {
        uint32_t& w = *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(pc) + offSup);
        if (!s_suppressed) s_oldSuppress = (w & 1) != 0;
        w |= 1;
        s_suppressed = true;
        s_pc = pc;
        Log("pvpmodes: popups: training messages suppressed for the round (was %d)", s_oldSuppress);
    } else if (!active && s_suppressed) {
        if (pc && pc == s_pc && offSup >= 0 && !s_oldSuppress)
            *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(pc) + offSup) &= ~1u;
        s_suppressed = false;
        s_pc = nullptr;
        if (s_closed) Log("pvpmodes: popups: round over; %d pausing popup(s) closed during it", s_closed);
        s_closed = 0;
    }
    if (!active || !lp.pawn) {
        s_pausedSince = 0;
        return;
    }
    void* level = GetObjectProp(lp.pawn, "Level");
    const bool paused = level && GetObjectProp(level, "Pauser") != nullptr;
    if (!paused) {
        s_pausedSince = 0;
        return;
    }
    if (!s_pausedSince) s_pausedSince = now;
    // A shop screen the player opened (vending machine, Gatherer's Garden, gene bank, U-Invent, Power to the
    // People) pauses too. Closing it after 0.75 s left the garden open with no items and no input (user,
    // 2026-12-22, Horde 6-Slums). Within reach of one of those, the pause is the player's: leave it for up to
    // 2 minutes.
    static void* s_stationLevel = nullptr;
    static DWORD s_stationsAt = 0;
    static std::vector<void*> s_stations;
    if (level != s_stationLevel || now - s_stationsAt > 10000) {
        s_stationLevel = level;
        s_stationsAt = now;
        s_stations.clear();
        for (const char* c : {"VendingStation", "CraftingStation", "GeneBank", "PlasmidEquipStation", "UpgradeStation"})
            for (void* a : FindObjectsOfClass(c, "", 128))
                if (!Deleted(a) && GetObjectProp(a, "Level") == level) s_stations.push_back(a);
    }
    bool atStation = false;
    for (void* a : s_stations)
        if (Dist2(ActorLoc(a), lp.location) < 260.f * 260.f) {
            atStation = true;
            break;
        }
    static bool s_loggedStation = false;
    if (atStation && now - s_pausedSince < 120000) {
        if (!s_loggedStation) Log("pvpmodes: popups: paused at a shop station; left open for the player");
        s_loggedStation = true;
        return;
    }
    s_loggedStation = false;
    if (now - s_pausedSince >= 750 && now - s_lastClose >= 1000) {
        s_lastClose = now;
        ++s_closed;
        const bool a = ExecConsole(L"stopmovie warning"), b = ExecConsole(L"ForceUnpause");
        Log("pvpmodes: popups: this copy was paused for %u ms during the round (a help popup or menu): stopmovie warning %d, "
            "ForceUnpause %d", now - s_pausedSince, a, b);
    }
}

// Reticle on teammates (user, 2026-12-22): ShockHUD.RenderReticle turns the reticle red ('Hover' / 'SoftLock') and
// ShowEnemyInfoHud shows a name plate whenever PlayerController.AimTarget is set; the same target drives aim assist
// and the magic bullet. A teammate's body (a puppet) is never a target: just before ShockHUD.PostRender, AimTarget
// (and ActionTarget / FoundMagicBullet with it) is cleared when it is a puppet of a player who is not an enemy. Enemy =
// FFA, or TDM on the other team; in co-op and Horde every player is a friend.
bool PuppetIsFriend(void* a) {
    const int owner = a ? PuppetOwnerOf(a) : -1;
    if (owner < 0) return false;
    if (g_round.mode == kFfa) return false;
    if (g_round.mode == kTdm) {
        const uint8_t me = LocalPlayerId(), t = PvpModesTeamOf(static_cast<uint8_t>(owner));
        return t <= 1 && t == PvpModesTeamOf(me);
    }
    return true;
}
bool OnHudPostRender(void* hud, void*, void*) {
    void* pc = GetObjectProp(hud, "PlayerOwner");
    if (!pc) return false;
    void* aim = GetObjectProp(pc, "AimTarget");
    if (!aim || !PuppetIsFriend(aim)) return false;
    SetObjectProp(pc, "AimTarget", nullptr);
    if (GetObjectProp(pc, "ActionTarget") == aim) SetObjectProp(pc, "ActionTarget", nullptr);
    SetBoolProp(pc, "FoundMagicBullet", false);
    static DWORD s_logAt = 0;
    if (GetTickCount() - s_logAt > 30000) {
        s_logAt = GetTickCount();
        Log("pvpmodes: reticle: aim target %s is a friendly player's body: cleared (no red reticle, no aim assist)",
            ObjectName(aim).c_str());
    }
    return false;
}
void EnsureReticleHook() {
    static std::set<void*> s_hooked;
    static DWORD s_checkAt = 0;
    const DWORD now = GetTickCount();
    if (now < s_checkAt) return;
    s_checkAt = now + 2000;
    LocalPlayer lp = ReadLocalPlayer();
    void* hud = lp.controller ? GetObjectProp(lp.controller, "myHUD") : nullptr;
    if (!hud || (!ScriptHookInstalled() && !EnsureScriptHook())) return;
    void* f = FindFunctionObject(hud, L"PostRender");
    if (!f || s_hooked.count(f)) return;
    s_hooked.insert(f);
    HookScriptFunction(f, &OnHudPostRender);
    Log("pvpmodes: reticle: watching %s (friendly players never become the aim target)", ObjectPath(f).c_str());
}

// The player limit of the mode this host is in: the running round's mode, else a match start under way (pvpmatch),
// else the configured [PvP] Mode (a PvP server waiting on the menu), else co-op.
uint8_t HostSessionMode() {
    if (g_round.mode != kOff) return g_round.mode;
    const int starting = PvpMatchStartingMode();
    if (starting >= kFfa && starting <= kHorde) return static_cast<uint8_t>(starting);
    return g_set.mode;
}
int HostJoinLimit() {
    const uint8_t m = HostSessionMode();
    const SessionKind k = m == kFfa ? SessionKind::Ffa : m == kTdm ? SessionKind::Tdm : m == kHorde ? SessionKind::Horde
                                                                                                     : SessionKind::Coop;
    return PlayerLimitFor(k, g_set.limits);
}
int HostJoinLimitFwd() { return HostJoinLimit(); }

void ModesFrame(float /*dt*/) {
    EnsureReticleHook();
    PERF_SCOPE("pvpmodes");
    for (auto& c : TakeMenuQueue()) PvpModesCommand(c.c_str());
    EnforcePvpHealth();
    AdamShopFrame();
    EnforceCountdownHold();
    if (IsHost()) {
        const int lim = HostJoinLimit();
        static int s_said = 0;
        if (lim != s_said) {
            Log("pvpmodes: join limit %d players (%s)", lim, kModeName[HostSessionMode() < kModes ? HostSessionMode() : 0]);
            s_said = lim;
        }
        SetJoinLimit(lim);
    }
    const DWORD now = GetTickCount();
    PvpPopupGuard(now);
    static DWORD lastNames = 0, lastRound = 0, lastTable = 0, lastUi = 0;
    if (now - lastNames > 1000) {
        lastNames = now;
        // Not cleared: a player who left keeps his last name for his "(left)" row (Shift 46: "Player 3 (left)" for
        // Guest3). A new player on that id overwrites it.
        g_names[LocalPlayerId()] = GetNetStatus().name;
        for (auto& r : RemotePlayers())
            if (!r.name.empty()) g_names[r.id] = r.name;
    }
    if (!IsHost() && !IsNetActive() && g_round.mode != kOff) {  // lost the host: forget its round
        g_round = Round{};
        g_players.clear();
        OnLocalRoundChange();
    }
    if (!IsHost()) ApplyPendingVariants();
    HordeMarksFrame(now);
    if (!(IsHost() && g_round.mode == kHorde && g_round.state == kMatch && g_round.waveActive)) g_hordeDmgPawns.clear();
    if (IsHost()) {
        HostFrame(now);
        if (g_dirtyRound || now - lastRound > 1000) {
            if (g_round.mode != kOff || g_dirtyRound) SendRound();
            g_dirtyRound = false;
            lastRound = now;
        }
        if (g_dirtyTable || (g_round.mode != kOff && now - lastTable > 2000)) {
            SendTable();
            g_dirtyTable = false;
            lastTable = now;
        }
    }
    if (now - lastUi > 200) {
        lastUi = now;
        RefreshUi();
    }
}

// ---- Overlay -------------------------------------------------------------------------------------------
ImVec4 TeamCol(uint8_t t) {
    return t == 0 ? ImVec4(1.f, 0.35f, 0.3f, 1.f) : t == 1 ? ImVec4(0.4f, 0.65f, 1.f, 1.f) : ImVec4(0.9f, 0.9f, 0.9f, 1.f);
}
std::string Clock(DWORD ms) {
    char b[16];
    const DWORD s = (ms + 999) / 1000;
    snprintf(b, sizeof(b), "%lu:%02lu", s / 60, s % 60);
    return b;
}

std::string PlaceText(int place) { return OrdinalText(place); }

// Up to kBoardRowsPerColumn rows in one column; more (FFA/TDM with up to 16 players + bots) go into balanced columns
// side by side, so the results window stays on screen at 1080p with the 1.4x font. TDM with more rows: the two
// teams side by side.
constexpr int kBoardRowsPerColumn = 10;

void DrawRow(const UiRow& row, const Round& r, const ImVec4& teamCol) {
    const ImVec4 c = row.me ? ImVec4(1.f, 0.85f, 0.3f, 1.f) : teamCol;
    if (r.mode == kHorde)
        ImGui::TextColored(c, "%-23s %3d / %d%s", row.name.c_str(), row.kills, row.deaths, row.dead ? "  (down)" : "");
    else if (r.mode == kTdm)
        ImGui::TextColored(c, "   %s%-4s %-20s %3d / %d%s", row.tied ? "=" : " ", PlaceText(row.place).c_str(), row.name.c_str(),
                           row.kills, row.deaths, row.dead ? "  (down)" : "");
    else
        ImGui::TextColored(c, "%s%-4s %-23s %3d / %d", row.tied ? "=" : " ", PlaceText(row.place).c_str(), row.name.c_str(),
                           row.kills, row.deaths);
}

void DrawScoreboard(const Ui& u) {
    const Round& r = u.round;
    const float gap = ImGui::GetFontSize() * 2.f;
    if (r.mode == kTdm) {
        // Teams in placement order (the leading team first; equal scores: both 1st, Red first).
        const uint8_t first = r.teamScore[1] > r.teamScore[0] ? 1 : 0;
        const bool sideBySide = static_cast<int>(u.rows.size()) > kBoardRowsPerColumn;
        bool firstTeam = true;
        for (uint8_t t : {first, static_cast<uint8_t>(1 - first)}) {
            if (sideBySide && !firstTeam) ImGui::SameLine(0.f, gap);
            if (sideBySide) ImGui::BeginGroup();
            firstTeam = false;
            const int place = r.teamScore[t] >= r.teamScore[1 - t] ? 1 : 2;
            ImGui::TextColored(TeamCol(t), "%s%s  %s  %d", r.teamScore[0] == r.teamScore[1] ? "=" : "", PlaceText(place).c_str(),
                               kTeamName[t], r.teamScore[t]);
            for (auto& row : u.rows)
                if (row.team == t) DrawRow(row, r, TeamCol(t));
            if (sideBySide) ImGui::EndGroup();
        }
        return;
    }
    if (u.rows.empty()) {
        ImGui::TextDisabled("no players");
        return;
    }
    const BoardLayout lay = ScoreboardLayout(static_cast<int>(u.rows.size()), kBoardRowsPerColumn);
    const ImVec4 plain(0.92f, 0.92f, 0.92f, 1.f);
    for (int col = 0; col < lay.columns; ++col) {
        if (col) ImGui::SameLine(0.f, gap);
        if (lay.columns > 1) ImGui::BeginGroup();
        if (r.mode == kHorde) ImGui::TextDisabled("%-23s kills / deaths", "player");
        else ImGui::TextDisabled("      %-23s kills / deaths", "player");
        const size_t from = static_cast<size_t>(col) * lay.rowsPerColumn;
        for (size_t i = from; i < u.rows.size() && i < from + lay.rowsPerColumn; ++i) DrawRow(u.rows[i], r, plain);
        if (lay.columns > 1) ImGui::EndGroup();
    }
}

// Big centred text (countdown numbers, wave banners). sizeFrac: share of HudBigSize(); y: top edge as a share of the screen height.
void DrawBig(const char* text, float sizeFrac, float y, ImU32 col) {
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImFont* f = HudBigFont();
    const float size = HudBigSize() * sizeFrac;
    const ImVec2 s = f->CalcTextSizeA(size, FLT_MAX, 0.f, text);
    const ImVec2 at((io.DisplaySize.x - s.x) * 0.5f, io.DisplaySize.y * y);
    const float o = (std::max)(1.f, 2.f * HudScale());
    dl->AddText(f, size, ImVec2(at.x + o, at.y + o), IM_COL32(0, 0, 0, (col >> 24) * 3 / 4), text);
    dl->AddText(f, size, at, col, text);
}

// Countdown look shared by the match start and the Horde wave break: a small caption and a big number.
void DrawCountdown(const char* caption, DWORD remMs) {
    char b[16];
    snprintf(b, sizeof(b), "%lu", (remMs + 999) / 1000);
    if (caption && *caption) DrawBig(caption, 0.32f, 0.24f, IM_COL32(255, 235, 170, 240));
    DrawBig(b, 1.f, 0.30f, IM_COL32(255, 220, 90, 255));
}

void DrawModes(bool panelVisible) {
    Ui u;
    {
        std::lock_guard<std::mutex> lk(g_uiLock);
        u = g_ui;
    }
    const Round& r = u.round;
    if (r.mode == kOff || r.mode >= kModes || r.state == kIdle) return;
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const DWORD rem = Remaining(r.endTick);
    const float hs = HudScale();

    // Top-centre status line.
    std::string line = std::string("[") + kModeTitle[r.mode] + "]  ";
    switch (r.state) {
        case kWarmup:
            line += r.endTick ? "WARMUP  " + Clock(rem) + "  (no scoring)" : "WARMUP  (waiting for players / !round start)";
            break;
        case kCountdown: line += "GET READY"; break;
        case kMatch:
            if (r.mode == kHorde) {
                if (ArenaHordeDown()) line += "DEAD - revive at end of wave  (fire: free camera / follow)   ";
                line += "WAVE " + std::to_string(r.wave) + (r.hordeWaves ? "/" + std::to_string(r.hordeWaves) : "");
                line += r.waveActive ? "   enemies left " + std::to_string(r.hordeLeft)
                                     : "   next wave in " + Clock(Remaining(r.intermissionEnd));
                line += "   kills " + std::to_string(r.hordeKills);
            } else if (r.mode == kTdm) {
                line += std::string(kTeamName[0]) + " " + std::to_string(r.teamScore[0]) + " : " +
                        std::to_string(r.teamScore[1]) + " " + kTeamName[1];
                if (r.killLimit) line += "   (to " + std::to_string(r.killLimit) + ")";
            } else {
                int myKills = 0, best = 0;
                for (auto& row : u.rows) {
                    if (row.me) myKills = row.kills;
                    best = (std::max)(best, row.kills);
                }
                line += "kills " + std::to_string(myKills) + "   lead " + std::to_string(best);
                if (r.killLimit) line += "   (to " + std::to_string(r.killLimit) + ")";
            }
            if (r.endTick) line += "   " + Clock(rem);
            break;
        case kResults: line += "MATCH OVER"; break;
        case kTravel: line += "CHANGING MAP..."; break;
        default: break;
    }
    const ImVec2 ts = ImGui::CalcTextSize(line.c_str());
    const ImVec2 at((io.DisplaySize.x - ts.x) * 0.5f, 12.f * hs);
    dl->AddRectFilled(ImVec2(at.x - 10 * hs, at.y - 4 * hs), ImVec2(at.x + ts.x + 10 * hs, at.y + ts.y + 4 * hs),
                      IM_COL32(0, 0, 0, 150), 4.f * hs);
    ImU32 col = IM_COL32(240, 240, 240, 255);
    if (r.mode == kTdm) {
        auto it = u.teams.find(u.me);
        if (it != u.teams.end() && it->second <= 1) col = ImGui::GetColorU32(TeamCol(it->second));
    }
    dl->AddText(at, col, line.c_str());
    if (r.mode == kTdm) {
        auto it = u.teams.find(u.me);
        if (it != u.teams.end() && it->second <= 1) {
            const std::string t = std::string("You are on team ") + kTeamName[it->second];
            const ImVec2 s2 = ImGui::CalcTextSize(t.c_str());
            dl->AddText(ImVec2((io.DisplaySize.x - s2.x) * 0.5f, at.y + ts.y + 8 * hs), ImGui::GetColorU32(TeamCol(it->second)),
                        t.c_str());
        }
    }

    // Big countdown number (match start; movement is held only here).
    if (r.state == kCountdown) DrawCountdown(r.mode == kHorde ? "WAVE 1" : "GET READY", rem);

    // Bots: "Bots alive N / M" (top right) and, on the host, name tags at any range.
    if ((r.mode == kFfa || r.mode == kTdm) && r.state >= kWarmup && r.state <= kMatch) {
        int bots = 0, alive = 0;
        for (auto& row : u.rows)
            if (IsBotId(row.id)) {
                ++bots;
                alive += row.dead ? 0 : 1;
            }
        const float hsb = HudScale();
        if (bots) {
            char botLine[48];
            snprintf(botLine, sizeof(botLine), "Bots alive %d / %d", alive, bots);
            const ImVec2 bts = ImGui::CalcTextSize(botLine);
            const ImVec2 pos(io.DisplaySize.x - bts.x - 14.f * hsb, 12.f * hsb);
            dl->AddText(ImVec2(pos.x + hsb, pos.y + hsb), IM_COL32(0, 0, 0, 200), botLine);
            dl->AddText(pos, IM_COL32(255, 170, 70, 240), botLine);
        }
        std::vector<BotMark> marks;
        {
            std::lock_guard<std::mutex> lk(g_uiLock);
            marks = g_botMarks;
        }
        for (auto& m : marks) {
            float sx = 0.f, sy = 0.f, dist = 0.f;
            const float w[3] = {m.loc.X, m.loc.Y, m.loc.Z + 90.f};
            if (!HudProject(w, sx, sy, dist)) continue;
            const ImU32 tagCol = IM_COL32(255, 140, 60, 230);
            dl->AddCircle(ImVec2(sx, sy), 8.f * hsb, tagCol, 16, 2.f * hsb);
            char label[80];
            snprintf(label, sizeof(label), "%s  %.0f uu", m.name.c_str(), dist);
            const ImVec2 lts = ImGui::CalcTextSize(label);
            const ImVec2 pos(sx - lts.x * 0.5f, sy - 14.f * hsb - lts.y);
            dl->AddText(ImVec2(pos.x + hsb, pos.y + hsb), IM_COL32(0, 0, 0, 200), label);
            dl->AddText(pos, tagCol, label);
        }
    }

    // Horde: red markers over the last enemies of a wave (through walls; edge arrow when off-screen).
    if (r.mode == kHorde && r.state == kMatch) {
        std::vector<FVector> marks;
        {
            std::lock_guard<std::mutex> lk(g_uiLock);
            marks = g_hordeMarksUi;
        }
        const float hm = HudScale();
        const ImU32 red = IM_COL32(255, 60, 50, 240), shadow = IM_COL32(0, 0, 0, 200);
        const float cx = io.DisplaySize.x * 0.5f, cy = io.DisplaySize.y * 0.5f, margin = 44.f * hm;
        for (auto& m : marks) {
            const float w[3] = {m.X, m.Y, m.Z + 100.f};
            float sx = 0.f, sy = 0.f, dist = 0.f, rx = 0.f, uy = 0.f, fz = 0.f;
            if (!HudCameraSpace(w, rx, uy, fz)) continue;
            dist = sqrtf(rx * rx + uy * uy + fz * fz);
            char label[32];
            snprintf(label, sizeof(label), "%.0f uu", dist);
            const ImVec2 lts = ImGui::CalcTextSize(label);
            const bool onScreen = HudProject(w, sx, sy, dist) && sx >= margin && sx <= io.DisplaySize.x - margin &&
                                  sy >= margin && sy <= io.DisplaySize.y - margin;
            if (onScreen) {
                const float d = 9.f * hm;  // diamond
                const ImVec2 q[4] = {ImVec2(sx, sy - d), ImVec2(sx + d, sy), ImVec2(sx, sy + d), ImVec2(sx - d, sy)};
                const ImVec2 qs[4] = {ImVec2(q[0].x + hm, q[0].y + hm), ImVec2(q[1].x + hm, q[1].y + hm),
                                      ImVec2(q[2].x + hm, q[2].y + hm), ImVec2(q[3].x + hm, q[3].y + hm)};
                dl->AddConvexPolyFilled(qs, 4, shadow);
                dl->AddConvexPolyFilled(q, 4, red);
                dl->AddPolyline(q, 4, IM_COL32(255, 220, 210, 255), ImDrawFlags_Closed, 1.5f * hm);
                const ImVec2 pos(sx - lts.x * 0.5f, sy - d - 4.f * hm - lts.y);
                dl->AddText(ImVec2(pos.x + hm, pos.y + hm), shadow, label);
                dl->AddText(pos, red, label);
                continue;
            }
            // Off-screen: an arrow on the screen edge pointing at it (behind the camera: mirrored).
            float dx = rx, dy = -uy;
            if (fz > 1.f) {
                dx = sx - cx;
                dy = sy - cy;
                if (!HudProject(w, sx, sy, dist)) {
                    dx = rx;
                    dy = -uy;
                }
            }
            const float len = sqrtf(dx * dx + dy * dy);
            if (len < 1e-3f) {
                dx = 0.f;
                dy = 1.f;
            } else {
                dx /= len;
                dy /= len;
            }
            const float hx = cx - margin, hy = cy - margin;
            const float k = (std::min)(fabsf(dx) > 1e-4f ? hx / fabsf(dx) : 1e9f, fabsf(dy) > 1e-4f ? hy / fabsf(dy) : 1e9f);
            const ImVec2 tip(cx + dx * k, cy + dy * k);
            const float a = 14.f * hm, b = 8.f * hm;
            const ImVec2 back(tip.x - dx * a, tip.y - dy * a);
            const ImVec2 t[3] = {tip, ImVec2(back.x - dy * b, back.y + dx * b), ImVec2(back.x + dy * b, back.y - dx * b)};
            const ImVec2 ts3[3] = {ImVec2(t[0].x + hm, t[0].y + hm), ImVec2(t[1].x + hm, t[1].y + hm),
                                   ImVec2(t[2].x + hm, t[2].y + hm)};
            dl->AddConvexPolyFilled(ts3, 3, shadow);
            dl->AddConvexPolyFilled(t, 3, red);
            const ImVec2 lp(back.x - dx * (lts.x * 0.5f + 6.f * hm) - lts.x * 0.5f,
                            back.y - dy * (lts.y * 0.5f + 6.f * hm) - lts.y * 0.5f);
            dl->AddText(ImVec2(lp.x + hm, lp.y + hm), shadow, label);
            dl->AddText(lp, red, label);
        }
    }

    // Horde: the wave break counts down like the match start (players keep moving), and short
    // "WAVE N" / "WAVE N CLEARED" banners when a wave starts and ends.
    static uint8_t s_wave = 0;
    static bool s_waveActive = false;
    static DWORD s_bannerUntil = 0;
    static char s_banner[48] = {};
    if (r.mode == kHorde && r.state == kMatch) {
        if (r.waveActive && (!s_waveActive || r.wave != s_wave)) {
            snprintf(s_banner, sizeof(s_banner), "WAVE %u", r.wave);
            s_bannerUntil = GetTickCount() + 2500;
        } else if (!r.waveActive && s_waveActive && r.wave == s_wave && r.wave > 0) {
            snprintf(s_banner, sizeof(s_banner), "WAVE %u CLEARED", r.wave);
            s_bannerUntil = GetTickCount() + 2500;
        }
        s_wave = r.wave;
        s_waveActive = r.waveActive;
        const DWORD toWave = Remaining(r.intermissionEnd);
        if (!r.waveActive && toWave > 0 && toWave <= 10000 && !Remaining(s_bannerUntil)) {
            char cap[32];
            snprintf(cap, sizeof(cap), "WAVE %u IN", static_cast<unsigned>(r.wave) + 1u);
            DrawCountdown(cap, toWave);
        }
        if (Remaining(s_bannerUntil)) {
            const DWORD left = Remaining(s_bannerUntil);
            const int alpha = left < 500 ? static_cast<int>(255 * left / 500) : 255;
            const bool cleared = strstr(s_banner, "CLEARED") != nullptr;
            DrawBig(s_banner, 0.6f, 0.26f,
                    cleared ? IM_COL32(120, 255, 140, alpha) : IM_COL32(255, 120, 90, alpha));
        }
    } else {
        s_wave = 0;
        s_waveActive = false;
        s_bannerUntil = 0;
    }
    // Horde roster (user 13:23: "the match ended when two died but the other two were still alive"): who is up, on
    // every copy, all match long (the table's synced dead flag).
    if (r.mode == kHorde && r.state == kMatch && !u.rows.empty()) {
        ImGui::SetNextWindowPos(ImVec2(12.f * hs, 160.f * hs), ImGuiCond_Always);
        ImGui::SetNextWindowBgAlpha(0.55f);
        ImGui::Begin("##hordeRoster", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                         ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove);
        int up = 0;
        for (auto& row : u.rows) up += row.dead ? 0 : 1;
        ImGui::TextDisabled("Players up: %d / %d", up, static_cast<int>(u.rows.size()));
        for (auto& row : u.rows)
            ImGui::TextColored(row.dead ? ImVec4(1.f, 0.4f, 0.35f, 1.f) : ImVec4(0.45f, 1.f, 0.55f, 1.f), "%-5s %s%s",
                               row.dead ? "DOWN" : "ALIVE", row.name.c_str(), row.me ? " (you)" : "");
        ImGui::End();
    }


    // Horde ADAM shop between waves (B / Esc; the window posts "horde buy <id>" to the game thread).
    if (r.mode == kHorde && r.state == kMatch && g_shopAvailable && !g_shopOpen && !ArenaHordeDown()) {
        const char* hint = "Press B for the ADAM shop";
        const ImVec2 ts = ImGui::CalcTextSize(hint);
        dl->AddText(ImVec2((io.DisplaySize.x - ts.x) * 0.5f, io.DisplaySize.y * 0.78f), IM_COL32(255, 220, 120, 230), hint);
    }
    if (r.mode == kHorde && g_shopOpen && g_shopAvailable) {
        ShopUi s;
        {
            std::lock_guard<std::mutex> lk(g_uiLock);
            s = g_shopUi;
        }
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.45f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowBgAlpha(0.92f);
        ImGui::PushStyleColor(ImGuiCol_TitleBgActive, ImVec4(0.45f, 0.12f, 0.08f, 1.f));
        ImGui::PushStyleColor(ImGuiCol_TitleBg, ImVec4(0.45f, 0.12f, 0.08f, 1.f));
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.35f, 0.08f, 1.f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.75f, 0.5f, 0.12f, 1.f));
        if (ImGui::Begin("ADAM shop###hordeshop", nullptr,
                         ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoMove)) {
            ImGui::SetWindowFontScale(1.25f);
            ImGui::TextColored(ImVec4(1.f, 0.35f, 0.55f, 1.f), "ADAM: %d", s.adam);
            ImGui::SameLine();
            ImGui::TextDisabled("   next wave in %s   (B or Esc closes)", Clock(s.closesInMs).c_str());
            ImGui::Separator();
            if (ImGui::BeginTable("##shopitems", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
                for (size_t i = 0; i < s.items.size(); ++i) {
                    const ShopItem& it = s.items[i];
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(it.label.c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextDisabled("%s", it.note.c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", it.price);
                    ImGui::TableNextColumn();
                    ImGui::PushID(static_cast<int>(i));
                    if (it.canBuy) {
                        if (ImGui::Button("Buy")) {
                            std::lock_guard<std::mutex> lk(g_uiLock);
                            g_menuQueue.push_back("horde buy " + it.id);
                        }
                    } else {
                        ImGui::TextDisabled("%s", it.note.rfind("equipped", 0) == 0 ? "owned"
                                                : it.note.rfind("all 6", 0) == 0 ? "no slot"
                                                : s.adam < it.price              ? "need ADAM"
                                                                                 : "max");
                    }
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            if (!s.last.empty()) {
                ImGui::Separator();
                ImGui::TextUnformatted(s.last.c_str());
            }
        }
        ImGui::End();
        ImGui::PopStyleColor(4);
    }

    // Results window (centre) or the scoreboard panel (with the Insert panel).
    if (r.state == kResults) {
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.4f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowBgAlpha(0.85f);
        ImGui::Begin("Match results###pvpresults", nullptr,
                     ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                         ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoMove);
        ImGui::SetWindowFontScale(1.4f);  // on top of the HUD-scaled font
        if (r.mode == kFfa) {
            if (r.winnerTeam == 2)
                ImGui::TextColored(ImVec4(1.f, 0.85f, 0.3f, 1.f), "Draw!  %s tied for first", u.drawNames.c_str());
            else
                ImGui::TextColored(ImVec4(1.f, 0.85f, 0.3f, 1.f), "%s wins!", u.winnerName.empty() ? "Nobody" : u.winnerName.c_str());
        } else if (r.mode == kTdm) {
            if (r.winnerTeam <= 1) ImGui::TextColored(TeamCol(r.winnerTeam), "Team %s wins!  %d : %d", kTeamName[r.winnerTeam],
                                                      r.teamScore[0], r.teamScore[1]);
            else ImGui::Text("Draw!  %d : %d", r.teamScore[0], r.teamScore[1]);
        } else {
            const int survived = r.hordeWon ? r.wave : (r.wave > 0 ? r.wave - 1 : 0);
            ImGui::TextColored(r.hordeWon ? ImVec4(0.4f, 1.f, 0.5f, 1.f) : ImVec4(1.f, 0.4f, 0.35f, 1.f), "%s",
                               r.hordeWon ? "Victory! Every wave cleared." : "The horde wins.");
            ImGui::Text("Waves survived: %d   Wave reached: %u%s   Enemies killed: %u", survived, r.wave,
                        r.hordeWaves ? (" of " + std::to_string(r.hordeWaves)).c_str() : "", r.hordeKills);
            ImGui::Text("Survival time: %s   Stragglers moved by the director: %u", Clock(g_matchLasted).c_str(), r.directorMoves);
        }
        ImGui::Separator();
        DrawScoreboard(u);
        ImGui::Separator();
        ImGui::TextDisabled("Next round in %s", Clock(rem).c_str());
        ImGui::End();
    } else if (panelVisible) {
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 300.f * hs, 420.f * hs), ImGuiCond_Once);
        ImGui::SetNextWindowBgAlpha(0.75f);
        ImGui::Begin("Scoreboard###pvpmodes", nullptr,
                     ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
        ImGui::Text("%s - %s", kModeTitle[r.mode], kStateName[r.state]);
        if (r.mode == kTdm) ImGui::TextDisabled("friendly fire %s", r.ff ? "on" : "off");
        if (r.mode != kHorde && r.killLimit) ImGui::TextDisabled("kill limit %u", r.killLimit);
        if (r.timeLimitSec) ImGui::TextDisabled("time limit %u min", r.timeLimitSec / 60u);
        ImGui::Separator();
        DrawScoreboard(u);
        ImGui::End();
    }
}

// ---- Commands ----------------------------------------------------------------------------------------------
bool OnOff(const char* s) { return !_stricmp(s, "on") || !strcmp(s, "1") || !_stricmp(s, "true"); }

void PrintStatus() {
    Log("pvpmodes: mode %s, state %s, round %u, %s; kills %d, time %d min, ff %d, warmup %d s, countdown %d s, results %d "
        "s, min players %d, rotation '%s', horde waves %d / intermission %d s / base %d",
        kModeName[g_round.mode < kModes ? g_round.mode : 0], kStateName[g_round.state < kStates ? g_round.state : 0],
        g_round.roundId, IsHost() ? "host" : "client", g_set.killLimit, g_set.timeLimitMin, g_set.friendlyFire,
        g_set.warmupSec, g_set.countdownSec, g_set.resultsSec, g_set.minPlayers, g_set.rotation.c_str(), g_set.hordeWaves,
        g_set.hordeIntermission, g_set.hordeBase);
    for (auto& [id, p] : g_players)
        Log("pvpmodes:  [%u] %-20s team %d kills %d deaths %d %s%s", id, NameOf(id).c_str(), p.team == kNone ? -1 : p.team,
            p.kills, p.deaths, p.present ? "present" : "away", p.dead ? " dead" : "");
    if (g_round.mode == kTdm) Log("pvpmodes:  team score %d : %d", g_round.teamScore[0], g_round.teamScore[1]);
    if (g_round.mode == kHorde)
        Log("pvpmodes:  wave %u, left %u, alive %u, kills %u, classes %u", g_round.wave, g_round.hordeLeft, g_round.hordeAlive,
            g_round.hordeKills, static_cast<unsigned>(g_hordeClasses.size()));
}
}  // namespace

// ---- Hooks -------------------------------------------------------------------------------------------------
bool PvpModesAllowHit(uint8_t attacker, uint8_t victim) {
    if (g_round.mode == kOff || g_round.mode == kHorde) return true;
    if (g_round.state == kCountdown || g_round.state == kResults || g_round.state == kTravel) return false;
    if (g_round.mode == kTdm && !g_round.ff && attacker != victim) {
        auto a = g_players.find(attacker), v = g_players.find(victim);
        if (a != g_players.end() && v != g_players.end() && a->second.team <= 1 && a->second.team == v->second.team)
            return false;
    }
    return true;
}

// Horde (coordinator 13:13: results need kills per player): an enemy killed by a player (ai.cpp kill message, sent once
// by the copy where it died). Host only; the score table carries it to everyone.
void PvpModesOnAiKill(uint8_t killer) {
    if (!IsHost() || g_round.mode != kHorde || g_round.state != kMatch) return;
    auto it = g_players.find(killer);
    if (it == g_players.end()) return;
    ++it->second.kills;
    g_dirtyTable = true;
}
void PvpModesOnKill(uint8_t victim, uint8_t killer) {
    if (!IsHost() || g_round.state != kMatch || (g_round.mode != kFfa && g_round.mode != kTdm)) return;
    if (g_round.hostServer && victim == 0) return;
    g_players[victim].deaths++;
    const bool pvpKill = killer != kNone && killer != victim;
    if (pvpKill) {
        PlayerRec& k = g_players[killer];
        const uint8_t vt = g_players[victim].team;
        const bool teamKill = g_round.mode == kTdm && k.team <= 1 && k.team == vt;
        if (teamKill) {
            k.kills--;
            g_round.teamScore[k.team]--;
        } else {
            k.kills++;
            if (g_round.mode == kTdm && k.team <= 1) g_round.teamScore[k.team]++;
        }
        Log("pvpmodes: kill %s -> %s%s", NameOf(killer).c_str(), NameOf(victim).c_str(), teamKill ? " (team kill)" : "");
    }
    g_dirtyTable = g_dirtyRound = true;
    if (g_round.killLimit) {
        if (g_round.mode == kFfa && pvpKill && g_players[killer].kills >= g_round.killLimit) EndMatch("kill limit");
        else if (g_round.mode == kTdm &&
                 (g_round.teamScore[0] >= g_round.killLimit || g_round.teamScore[1] >= g_round.killLimit))
            EndMatch("team score limit");
    }
}

bool PvpModesRandomRespawn() {
    if (ArenaHandlesRespawn()) return false;  // arena.cpp moves the player after the vanilla revive
    return (g_round.mode == kFfa || g_round.mode == kTdm) && (g_round.state == kWarmup || g_round.state == kMatch);
}

bool PvpModesArenaMode() { return g_round.mode == kFfa || g_round.mode == kTdm; }
bool PvpModesHordeActive() { return g_round.mode == kHorde; }
bool PvpModesHordeLive() { return g_round.mode == kHorde && g_round.state == kMatch; }
bool PvpModesHordeWaveActive() { return g_round.mode == kHorde && g_round.state == kMatch && g_round.waveActive; }
bool PvpModesAnyMode() { return g_round.mode == kFfa || g_round.mode == kTdm || g_round.mode == kHorde; }
bool PvpModesArenaActive() {
    return PvpModesArenaMode() && (g_round.state == kWarmup || g_round.state == kCountdown || g_round.state == kMatch);
}
int PvpModesArenaPhase() {
    if (!PvpModesArenaMode()) return 0;
    return g_round.state == kWarmup ? 1 : g_round.state == kCountdown ? 2 : g_round.state == kMatch ? 3 : 0;
}
uint16_t PvpModesRoundId() { return g_round.roundId; }
std::vector<PvpBotPos> PvpModesLiveBots() {
    std::vector<PvpBotPos> out;
    for (auto& b : g_bots) {
        if (!b.alive || !b.actor || Health(b.actor) <= 0.f) continue;
        const FVector l = ActorLoc(b.actor);
        out.push_back(PvpBotPos{b.id, l.X, l.Y, l.Z});
    }
    return out;
}
int PvpModesLoadoutMode() {
    if (g_round.mode == kOff || g_round.mode >= kModes || g_round.state == kIdle) return 0;
    return g_round.mode;
}
int PvpModesStateCode() { return g_round.state; }
void PvpModesListingRules(int* killLimit, int* timeLimitMin, bool* friendlyFire) {
    if (killLimit) *killLimit = g_set.killLimit;
    if (timeLimitMin) *timeLimitMin = g_set.timeLimitMin;
    if (friendlyFire) *friendlyFire = g_set.friendlyFire;
}
uint8_t PvpModesTeamOf(uint8_t id) {
    if (g_round.mode != kTdm) return kNone;
    auto it = g_players.find(id);
    return it == g_players.end() ? kNone : it->second.team;
}

// FFA/TDM running: markers (name + distance) only over teammates (LAN request).
bool PvpModesShowMarker(uint8_t playerId) {
    std::lock_guard<std::mutex> lk(g_uiLock);
    const Round& r = g_ui.round;
    if (r.mode != kFfa && r.mode != kTdm) return true;
    if (r.state != kWarmup && r.state != kCountdown && r.state != kMatch) return true;
    if (r.mode == kFfa) return false;
    auto me = g_ui.teams.find(LocalPlayerId()), them = g_ui.teams.find(playerId);
    return me != g_ui.teams.end() && them != g_ui.teams.end() && me->second <= 1 && me->second == them->second;
}

bool PvpModesTagColor(uint8_t playerId, uint32_t* colour) {
    std::lock_guard<std::mutex> lk(g_uiLock);
    if (g_ui.round.mode != kTdm) return false;
    auto it = g_ui.teams.find(playerId);
    if (it == g_ui.teams.end() || it->second > 1) return false;
    *colour = it->second == 0 ? IM_COL32(255, 90, 75, 235) : IM_COL32(90, 150, 255, 235);
    return true;
}

void DrawPvpModesSettings() {
    Settings s;
    Round r;
    {
        std::lock_guard<std::mutex> lk(g_uiLock);
        s = g_uiSet;
        r = g_ui.round;
    }
    if (!ImGui::CollapsingHeader("PvP game mode (host)")) return;
    ImGui::Text("Now: %s, %s", kModeTitle[r.mode < kModes ? r.mode : 0], kStateName[r.state < kStates ? r.state : 0]);
    int mode = s.mode;
    ImGui::Combo("Mode", &mode, "Off\0Free-for-all\0Team Deathmatch\0Horde (co-op waves)\0");
    s.mode = static_cast<uint8_t>(mode);
    ImGui::InputInt("Kill limit (0 = none)", &s.killLimit);
    ImGui::InputInt("Time limit, minutes (0 = none)", &s.timeLimitMin);
    ImGui::Checkbox("Friendly fire (TDM)", &s.friendlyFire);
    ImGui::InputInt("Warmup seconds (0 = manual start)", &s.warmupSec);
    ImGui::InputInt("Min players to start", &s.minPlayers);
    ImGui::InputInt("Horde waves (0 = endless)", &s.hordeWaves);
    ImGui::InputInt("Horde downtime seconds", &s.hordeIntermission);
    char rot[512];
    strncpy_s(rot, s.rotation.c_str(), _TRUNCATE);
    if (ImGui::InputText("Map rotation (a,b,c)", rot, sizeof(rot))) s.rotation = rot;
    s.killLimit = (std::max)(0, (std::min)(s.killLimit, 999));
    s.timeLimitMin = (std::max)(0, (std::min)(s.timeLimitMin, 180));
    s.warmupSec = (std::max)(0, (std::min)(s.warmupSec, 3600));
    s.minPlayers = (std::max)(1, (std::min)(s.minPlayers, 32));
    s.hordeWaves = (std::max)(0, (std::min)(s.hordeWaves, 255));
    s.hordeIntermission = (std::max)(3, (std::min)(s.hordeIntermission, 600));
    const bool apply = ImGui::Button("Apply");
    ImGui::SameLine();
    const bool save = ImGui::Button("Apply + save to coop.ini");
    ImGui::SameLine();
    const bool start = ImGui::Button("Start round");
    ImGui::SameLine();
    const bool end = ImGui::Button("End round");
    ImGui::SameLine();
    const bool restart = ImGui::Button("Restart");
    std::lock_guard<std::mutex> lk(g_uiLock);
    g_uiSet = s;
    auto post = [](const std::string& c) { g_menuQueue.push_back(c); };
    if (apply || save) {
        post("pvpcfg kills " + std::to_string(s.killLimit));
        post("pvpcfg time " + std::to_string(s.timeLimitMin));
        post(std::string("pvpcfg ff ") + (s.friendlyFire ? "on" : "off"));
        post("pvpcfg warmup " + std::to_string(s.warmupSec));
        post("pvpcfg minplayers " + std::to_string(s.minPlayers));
        post("pvpcfg waves " + std::to_string(s.hordeWaves));
        post("pvpcfg intermission " + std::to_string(s.hordeIntermission));
        post("pvpcfg rotation " + s.rotation);
        if (s.mode != r.mode) post(std::string("mode ") + kModeName[s.mode < kModes ? s.mode : 0]);
        if (save) post("pvpcfg save");
    }
    if (start) post("round start");
    if (end) post("round end");
    if (restart) post("round restart");
}

void StartPvpModes() {
    LoadSettings();
    Log("pvpmodes: AI safety: bot hunt orders %s, bot brawlers %d ([Match] BotBrawlers), Horde brawlers %d ([Horde] "
        "Brawlers), rescue forced enemy %d ([Horde] RescueForcedEnemy); a RangedAggressor with an empty gun slot is never ordered",
        g_set.botOrders ? "on" : "none (sight only)", g_set.botBrawlers, g_set.hordeBrawlers, g_set.rescueEnemy);
    g_round = Round{};
    ApplyModeSettings();
    g_round.mode = kOff;  // switched on in the first frame (SetMode needs a level)
    RegisterMsgHandler(kMsgRound, &OnRoundMsg);
    RegisterMsgHandler(kMsgTable, &OnTableMsg);
    RegisterMsgHandler(kMsgHordeVariant, &OnHordeVariantMsg);
    RegisterMsgHandler(kMsgHordeMarks, &OnHordeMarksMsg);
    SetDamageObserver(&OnHordeDamage);
    AddFrameCallback(&ModesFrame);
    AddOverlayDrawCallback(&DrawModes);
    // The configured mode starts once the host is in a playable map.
    static uint8_t s_startMode = g_set.mode;
    s_startMode = g_set.mode;
    if (s_startMode != kOff) {
        AddFrameCallback([](float) {
            static bool done = false;
            if (done || !IsHost() || !PlayableMap(CurrentMapName()) || !ReadLocalPlayer().pawn) return;
            done = true;
            SetMode(s_startMode);
        });
    }
    Log("pvpmodes: started ([PvP] Mode=%s KillLimit=%d TimeLimit=%d FriendlyFire=%d WarmupSeconds=%d MapRotation='%s')",
        kModeName[g_set.mode], g_set.killLimit, g_set.timeLimitMin, g_set.friendlyFire, g_set.warmupSec,
        g_set.rotation.c_str());
}

bool PvpModesShopVisible() { return g_shopOpen && g_shopAvailable; }
bool PvpModesShopAvailable() { return g_shopAvailable; }
void PvpModesShopToggle() {
    if (g_shopAvailable) g_shopOpen = !g_shopOpen.load();
}
void PvpModesShopClose() { g_shopOpen = false; }

bool PvpModesCommand(const char* line) {
    auto word = [&](const char* w) {
        const size_t n = strlen(w);
        return strncmp(line, w, n) == 0 && (line[n] == 0 || line[n] == ' ');
    };
    auto argOf = [&](const char* w) {
        const char* a = line + strlen(w);
        while (*a == ' ') ++a;
        return a;
    };
    if (word("mode")) {
        const char* a = argOf("mode");
        if (*a) {
            const uint8_t m = ParseMode(a);
            if (m == kNone) Log("pvpmodes: usage: !mode ffa|dm|tdm|horde|off");
            else if (!IsHost()) Log("pvpmodes: only the host can change the mode");
            else SetMode(m);
        }
        PrintStatus();
        return true;
    }
    if (word("round")) {
        const char* a = argOf("round");
        if (!strcmp(a, "stats")) {  // user 2026-12-22 ("one of the bots has more hp"): the local player's stats
            LocalPlayer lp = ReadLocalPlayer();
            if (lp.pawn) Log("pvpmodes: stats: pawn %s", DumpProps(lp.pawn, "health|bioammo|eve|armor|resist|upgrade|damage").c_str());
            if (lp.controller) {
                void* hud = GetObjectProp(lp.controller, "myHUD");
                if (hud) Log("pvpmodes: stats: HUD %s %s", ClassName(hud).c_str(), DumpProps(hud, "health|bio|eve|bar|max").c_str());
            }
            return true;
        }
        if (!*a || !strcmp(a, "status")) {
            PrintStatus();
            return true;
        }
        if (!IsHost()) {
            Log("pvpmodes: only the host controls rounds");
            return true;
        }
        if (g_round.mode == kOff) {
            Log("pvpmodes: no mode active (!mode ffa|tdm|horde)");
            return true;
        }
        if (!strcmp(a, "start")) {
            if (g_round.state == kWarmup || g_round.state == kResults || g_round.state == kIdle)
                EnterState(kCountdown, static_cast<DWORD>(g_set.countdownSec) * 1000u);
            else Log("pvpmodes: a round is already running (%s)", kStateName[g_round.state]);
        } else if (!strcmp(a, "end")) {
            if (g_round.state == kMatch || g_round.state == kCountdown) EndMatch("ended by the host");
            else if (g_round.state == kResults) NextMap();
            else Log("pvpmodes: no match running");
        } else if (!strcmp(a, "restart")) {
            ApplyModeSettings();
            EnterState(kWarmup, g_set.warmupSec ? static_cast<DWORD>(g_set.warmupSec) * 1000u : 0);
        } else if (!strcmp(a, "next")) {
            NextMap();
        } else {
            Log("pvpmodes: usage: !round start|end|restart|next|status");
        }
        return true;
    }
    if (word("horde")) {  // !horde classes | !horde brawler keep|destroy
        const char* a = argOf("horde");
        if (!strncmp(a, "adam", 4)) {  // !horde adam on|off: this copy's prototype ADAM shop flag
            const char* w = a + 4;
            while (*w == ' ') ++w;
            if (!strncmp(w, "give ", 5)) {
                const int n = atoi(w + 5);
                g_adam.adam += n;
                Log("pvpmodes: CHEAT adam give %d -> %d ADAM", n, g_adam.adam);
            } else if (*w) {
                g_set.adamShop = OnOff(w) ? 1 : 0;
            }
            Log("pvpmodes: adam: HordeAdamShop=%d on this copy, %d ADAM, +%d max health bought", g_set.adamShop, g_adam.adam,
                g_adam.healthBonus);
        } else if (!strncmp(a, "buy", 3)) {  // !horde buy [health|eve|refill|tonic:<Class>]  (tests; the window posts these)
            const char* w = a + 3;
            while (*w == ' ') ++w;
            const bool ok = AdamBuy(w);
            if (ok)
                g_shopLast = std::string("Bought: ") + (!strncmp(w, "tonic:", 6)     ? TonicLabel(w + 6)
                                                       : !strncmp(w, "plasmid:", 8) ? TonicLabel(w + 8)
                                                                                    : std::string(w));
            else if (*w && (strncmp(w, "tonic:", 6) || g_shopLast.find(TonicLabel(w + 6)) != 0)) g_shopLast = std::string("Could not buy: ") + w;
        } else if (!strncmp(a, "shop", 4)) {  // !horde shop open|close (window; tests open it on bot copies too)
            const char* w = a + 4;
            while (*w == ' ') ++w;
            g_shopOpen = !_stricmp(w, "open") ? true : !_stricmp(w, "close") ? false : !g_shopOpen.load();
            Log("pvpmodes: adam shop window %s (available %d)", g_shopOpen ? "open" : "closed", g_shopAvailable.load());
        } else if (!strcmp(a, "classes")) {
            LoadHordeClasses();
            LogHordeClasses();
        } else if (!strncmp(a, "brawler", 7)) {
            const char* m = a + 7;
            while (*m == ' ') ++m;
            if (!strcmp(m, "keep")) g_brawlerKeepGun = true;
            else if (!strcmp(m, "destroy")) g_brawlerKeepGun = false;
            Log("pvpmodes: horde: brawler gun mode %s (new spawns)", g_brawlerKeepGun ? "keep" : "destroy");
        } else {
            Log("pvpmodes: usage: !horde classes | !horde brawler keep|destroy");
        }
        return true;
    }
    if (word("team")) {  // !team <player> <0|1|red|blue>
        int id = -1;
        char t[16] = {};
        if (sscanf_s(argOf("team"), "%d %15s", &id, t, static_cast<unsigned>(sizeof(t))) == 2 && IsHost() && id >= 0 &&
            id < 255) {
            const uint8_t team = (!strcmp(t, "1") || !_stricmp(t, "blue")) ? 1 : 0;
            g_players[static_cast<uint8_t>(id)].team = team;
            g_dirtyTable = true;
            Log("pvpmodes: %s -> team %s", NameOf(static_cast<uint8_t>(id)).c_str(), kTeamName[team]);
        } else {
            Log("pvpmodes: usage (host): !team <player id> red|blue");
        }
        return true;
    }
    if (word("pvpcfg")) {
        const char* a = argOf("pvpcfg");
        char key[32] = {};
        int n = 0;
        if (sscanf_s(a, "%31s%n", key, static_cast<unsigned>(sizeof(key)), &n) < 1) {
            PrintStatus();
            Log("pvpmodes: !pvpcfg kills N | time MIN | ff on|off | warmup S | countdown S | results S | minplayers N | "
                "rotation a,b,c | waves N | intermission S | horde N (base enemies) | save | reload");
            return true;
        }
        const char* v = a + n;
        while (*v == ' ') ++v;
        const int iv = atoi(v);
        auto clampi = [](int x, int lo, int hi) { return x < lo ? lo : x > hi ? hi : x; };
        if (!IsHost()) {
            Log("pvpmodes: only the host changes PvP settings");
            return true;
        }
        if (!_stricmp(key, "kills")) g_set.killLimit = clampi(iv, 0, 999);
        else if (!_stricmp(key, "time")) g_set.timeLimitMin = clampi(iv, 0, 180);
        else if (!_stricmp(key, "ff")) g_set.friendlyFire = OnOff(v);
        else if (!_stricmp(key, "warmup")) g_set.warmupSec = clampi(iv, 0, 3600);
        else if (!_stricmp(key, "countdown")) g_set.countdownSec = clampi(iv, 1, 60);
        else if (!_stricmp(key, "results")) g_set.resultsSec = clampi(iv, 3, 300);
        else if (!_stricmp(key, "minplayers")) g_set.minPlayers = clampi(iv, 1, 32);
        else if (!_stricmp(key, "rotation")) g_set.rotation = v;
        else if (!_stricmp(key, "arena")) {
            Log("pvpmodes: spawn points now come from the players' breadcrumb trails (!arena status, !arena spawns; "
                "[PvP] Arena* settings)");
            return true;
        }
        else if (!_stricmp(key, "waves")) g_set.hordeWaves = clampi(iv, 0, 255);
        else if (!_stricmp(key, "intermission")) g_set.hordeIntermission = clampi(iv, 3, 600);
        else if (!_stricmp(key, "horde")) g_set.hordeBase = clampi(iv, 1, 40);
        else if (!_stricmp(key, "setwave")) {
            // Test cheat: the next wave to start is wave N (curve / Big Daddy tests without playing 10 waves).
            if (IsHost() && g_round.mode == kHorde && iv >= 1) g_round.wave = static_cast<decltype(g_round.wave)>(iv - 1);
            Log("pvpmodes: CHEAT setwave: the next wave is wave %d", iv);
            return true;
        }
        else if (!_stricmp(key, "clearwave")) {
            // Test cheat (user 2026-12-22: Horde flow tests "might need to be cheaty"): the host kills every enemy of the
            // running wave, so the wave clear, revives and the next wave can be checked on any map.
            int n = 0, left = 0;
            if (IsHost() && g_round.mode == kHorde && g_round.waveActive) {
                for (auto& e : g_hordeEnemies)
                    if (e.actor && !Deleted(e.actor) && Health(e.actor) > 0.f && CombatKillPawn(e.actor, "StandardBulletStimuliSet")) ++n;
                left = g_hordeToSpawn;  // the rest of the wave is dropped too, so the clear comes at once
                g_hordeToSpawn = 0;
                g_hordeBDLeft = 0;
            }
            Log("pvpmodes: CHEAT clearwave: killed %d enemies of wave %u, dropped %d still to spawn", n, g_round.wave, left);
            return true;
        }
        else if (!_stricmp(key, "health")) {
            g_set.pvpHealth = clampi(iv, 0, 2550);
            g_round.pvpHealth = static_cast<uint16_t>(g_set.pvpHealth);
            g_dirtyRound = true;
            PvpMatchSetHealth(g_set.pvpHealth);
        }
        else if (!_stricmp(key, "bots")) {
            g_set.bots = !_stricmp(v, "auto") ? -1 : clampi(iv, 0, kBotMax);
            Log("pvpmodes: bots %s (fill to %d, %s)", g_set.bots < 0 ? "auto" : std::to_string(g_set.bots).c_str(),
                g_set.botFill, kSkillName[g_set.botSkill]);
        }
        else if (!_stricmp(key, "botfill")) g_set.botFill = clampi(iv, 1, 8);
        else if (!_stricmp(key, "botskill")) g_set.botSkill = !_stricmp(v, "easy") ? 0 : !_stricmp(v, "hard") ? 2 : 1;
        else if (!_stricmp(key, "save")) {
            SaveSettings();
            Log("pvpmodes: settings saved to coop.ini [PvP]");
            return true;
        } else if (!_stricmp(key, "reload")) {
            const uint8_t m = g_round.mode;
            LoadSettings();
            g_set.mode = m;
        } else {
            Log("pvpmodes: unknown setting '%s'", key);
            return true;
        }
        // Live settings: limits apply to the running match too; the mode itself only via !mode.
        const uint8_t keepMode = g_round.mode;
        g_set.mode = keepMode;
        ApplyModeSettings();
        {
            std::lock_guard<std::mutex> lk(g_uiLock);
            g_uiSet = g_set;
        }
        PrintStatus();
        return true;
    }
    return false;
}
// ---- FFA/TDM damage table (user 2026-12-22: "same health pool and damage done and taken as players";
// PvpHealth 250 dies to 5-6 pistol body shots or 2 pistol headshots) -------------------------------------
// One number per hit, for players and bots alike, on whichever copy applies the hit:
//   base = the weapon's own stimulus amount (pistol 50, machine gun 52, buckshot 44 per pellet hit, crossbow
//          562, grenade 45+45; an AI* amount counts as its plain type, never both), ElectricInWater left out;
//   bots firing: the player weapon they carry (pistol 50, SMG 52, shotgun 44, melee = wrench 75), else as above;
//   damage = base x [Match] PvpDamageScale (0.9) x [Match] PvpHeadshotMul (2.8) when the hit bone is the head
//            or neck, x the hit's DamageAttenuation (falloff).
// Pistol at 250: 45 body (6 hits, 5 + 1 low), 126 head (2 hits).
namespace {
float g_dmgScale = -1.f, g_headMul = 2.8f;
DWORD g_dmgReadAt = 0;
void ReadDamageSettings() {
    const DWORD now = GetTickCount();
    if (g_dmgScale >= 0.f && now - g_dmgReadAt < 5000) return;  // ini re-read every 5 s (live tuning)
    g_dmgReadAt = now;
    wchar_t b[32];
    const std::wstring ini = ConfigPath();
    GetPrivateProfileStringW(L"Match", L"PvpDamageScale", L"0.9", b, 32, ini.c_str());
    float v = static_cast<float>(_wtof(b));
    g_dmgScale = v < 0.f ? 0.f : v > 20.f ? 20.f : v;
    GetPrivateProfileStringW(L"Match", L"PvpHeadshotMul", L"2.8", b, 32, ini.c_str());
    v = static_cast<float>(_wtof(b));
    g_headMul = v < 1.f ? 1.f : v > 10.f ? 10.f : v;
}
bool HasI(const char* s, const char* sub) {
    if (!s || !*s) return false;
    std::string a(s), b(sub);
    for (auto& c : a) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    for (auto& c : b) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return a.find(b) != std::string::npos;
}
}  // namespace

bool PvpModesDamageTableOn() {
    if (g_round.mode != kFfa && g_round.mode != kTdm) return false;
    if (!PvpModesArenaActive()) return false;
    ReadDamageSettings();
    return g_dmgScale > 0.f;
}

float PvpModesTableDamage(const char* setName, const unsigned char* types, const float* amounts, const float* chances,
                          int n, const char* hiBone, const char* loBone, bool fromBot, bool* head, std::string* basis) {
    ReadDamageSettings();
    // Falling (and other world damage) is not a weapon hit: the game's own numbers (2026-12-22 test: FallingDamage
    // StimuliSet came out as 2584 "table" damage and killed 3 bots that dropped a little after spawning).
    if (HasI(setName, "Falling") || HasI(setName, "Crush") || HasI(setName, "Drown")) return 0.f;
    float base = 0.f;
    std::string why;
    if (fromBot) {
        // Native splicer weapon sets (RangedAggressorPistolWeaponStimuliSet 20/15, ...SMG... 6/6, MeleeThugClub 25)
        // -> what a player with that weapon deals.
        if (HasI(setName, "Pistol")) base = 50.f, why = "bot pistol = pistol 50";
        else if (HasI(setName, "SMG") || HasI(setName, "Tommy") || HasI(setName, "MachineGun")) base = 52.f, why = "bot SMG = machine gun 52";
        else if (HasI(setName, "Shotgun") || HasI(setName, "Buck")) base = 44.f, why = "bot shotgun = buckshot 44";
        else if (HasI(setName, "Melee") || HasI(setName, "Club") || HasI(setName, "Hand") || HasI(setName, "Wrench"))
            base = 75.f, why = "bot melee = wrench 75";
    }
    if (base <= 0.f) {
        float plain[10] = {};
        float life = 0.f;
        for (int i = 0; i < n; ++i) {
            const unsigned t = types[i];
            const float a = chances && chances[i] <= 0.f ? 0.f : amounts[i];
            if (a <= 0.f) continue;
            if (t == 15) continue;  // ElectricInWater: only in water, chance-gated in the game
            if (t >= 8 && t <= 17) plain[t - 8] = (std::max)(plain[t - 8], a);
            else if (t >= 18 && t <= 26) plain[t - 18 + (t >= 25 ? 1 : 0)] = (std::max)(plain[t - 18 + (t >= 25 ? 1 : 0)], a);
            else if (t == 30) life = (std::max)(life, a);
        }
        for (float v : plain) base += v;
        base += life;
        why = "set amounts";
    }
    const bool h = HasI(hiBone, "head") || HasI(hiBone, "neck") || HasI(loBone, "head");
    if (head) *head = h;
    if (basis) *basis = why;
    return base * g_dmgScale * (h ? g_headMul : 1.f);
}

bool PvpModesIsBot(const void* actor) {
    if (!actor) return false;
    for (auto& b : g_bots)
        if (b.actor == actor) return true;
    if (InHordeDeadPool(actor)) return true;  // Horde dead pool: never touched again, not even by the level clear
    return InDeadPool(const_cast<void*>(actor));  // discarded bots: the level clear leaves them alone too
}

const char* PvpModesBotName(uint8_t id) { return BotNameOf(id); }

bool PvpModesBotsInPlay() {
    if (IsHost()) return !g_bots.empty();
    for (auto& [id, p] : g_players)
        if (IsBotId(id) && p.present) return true;
    return false;
}

uint8_t PvpModesBotKiller(uint8_t victim) {
    if (!IsHost() || g_bots.empty() || IsBotId(victim)) return kNone;
    FVector at{};
    bool found = false;
    if (victim == LocalPlayerId()) {
        LocalPlayer lp = ReadLocalPlayer();
        if (lp.pawn) {
            at = lp.location;
            found = true;
        }
    } else {
        for (auto& r : RemotePlayers())
            if (r.id == victim) {
                at = r.location;
                found = true;
            }
    }
    if (!found) return kNone;
    uint8_t best = kNone;
    float bestD = 3000.f * 3000.f;
    for (auto& b : g_bots)
        if (BotAlive(b) && Dist2(ActorLoc(b.actor), at) < bestD) {
            bestD = Dist2(ActorLoc(b.actor), at);
            best = b.id;
        }
    return best;
}
}  // namespace coop
