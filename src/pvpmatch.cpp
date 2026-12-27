// PvP match setup (map + mode picker, fresh map, automatic start). See pvpmatch.h and
// docs/pvp-match-menu.md.
//
// Threads: the ImGui page runs on the render thread, the native page, "!match" and the start sequence
// on the game thread. g_mu guards the choice (g_cfg), the start request and the status line; the
// sequence itself (g_run) is game thread only.
//
// Start sequence (host, game thread):
//   Leaving    "open <map>" issued; waits for the level to change (map name or pawn object changes)
//              and the pawn to exist on the target map. 120 s timeout.
//   Settling   1.5 s after arrival: "!mode <mode>" (pvpmodes warmup; arena/loadout follow the mode).
//   Waiting    until every connected player reports the match map (or WaitSeconds), then 3 s more:
//              "!round start" if the round is still in warmup (the warmup timer may have started it).
//   Done.
// Why "open" and not ServerTravel: ServerTravel goes through UGameEngine 0x4E0D20, which saves the
// level being left into MEMORY\CurrentGame and carries the travel state (re/m7_session.md §3);
// "open" is the console's absolute travel (Browse), the same thing the front end does for
// "open museum" and LoadLevel. Not yet verified in game: see the doc.
#include "pvpmatch.h"

#include <windows.h>
#include <imgui.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "config.h"
#include "engine.h"
#include "gamesync.h"
#include "log.h"
#include "perf.h"
#include "net.h"
#include "prefetch.h"
#include "pvpmodes.h"

namespace coop {
namespace {
// ---- Maps -----------------------------------------------------------------------------------------
struct KnownMap {
    const char* file;      // package name = ContentBaked\pc\Maps\<file>.bsm
    const char* title;     // friendly name
    bool recommended;      // good for FFA/TDM (first guess; tune after play tests)
    const char* note;
};
// Campaign order. 0-Lighthouse is left out on purpose (tiny, scripted descent).
const KnownMap kKnown[] = {
    {"1-Welcome", "Welcome to Rapture", false, "opening area; scripted intro, poor for FFA/TDM"},
    {"1-Medical", "Medical Pavilion", true, "corridors, dental and surgery wings"},
    {"2-Fisheries", "Neptune's Bounty", true, "docks and the wharf"},
    {"2-SubBay", "Smuggler's Hideout", false, "small"},
    {"3-Arcadia", "Arcadia", true, "gardens, open areas"},
    {"3-Market", "Farmer's Market", true, "shops around a central hall"},
    {"4-Recreation", "Fort Frolic", true, "atrium, theatre, shops"},
    {"5-Hephaestus", "Hephaestus", true, "large core area"},
    {"5-Ryan", "Rapture Central Control", false, "story-heavy (Ryan's office)"},
    {"6-Resi", "Olympus Heights", true, "apartments, Mercury Suites"},
    {"6-Slums", "Apollo Square", true, "slums and the Fighting McDonagh's"},
    {"7-Science", "Point Prometheus", true, "Proving Grounds lobby, Mendel's"},
    {"7-Gauntlet", "Proving Grounds", false, "escort level, scripted"},
    {"7-BossFight", "Final boss", false, "small boss arena"},
};

struct MapEntry {
    std::string file, title, note;
    bool recommended = false;
    int order = 0;
};

std::vector<MapEntry> g_maps;  // recommended first, then the rest; campaign order inside each group
std::once_flag g_mapsOnce;

std::wstring GameRoot() {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring p(exe);
    for (int i = 0; i < 3; ++i) {  // ...\Build\Final\BioshockHD.exe -> game root
        const size_t s = p.find_last_of(L"\\/");
        if (s == std::wstring::npos) break;
        p.resize(s);
    }
    return p;
}

bool IsLanguageVariant(const std::string& n) {
    // 1-Medical_deu, 0-Lighthouse_chn ...: "_" + 3 letters at the end.
    const size_t u = n.rfind('_');
    if (u == std::string::npos || n.size() - u != 4) return false;
    for (size_t i = u + 1; i < n.size(); ++i)
        if (!isalpha(static_cast<unsigned char>(n[i]))) return false;
    return true;
}

void BuildMapList() {
    std::vector<std::string> files;
    const std::wstring dir = GameRoot() + L"\\ContentBaked\\pc\\Maps\\";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"*.bsm").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::string n;
            for (const wchar_t* c = fd.cFileName; *c; ++c) n += static_cast<char>(*c < 128 ? *c : '?');
            n.resize(n.size() - 4);  // ".bsm"
            // Campaign maps only: "<digit>-<name>", no language variant, not the Lighthouse.
            if (n.size() < 3 || !isdigit(static_cast<unsigned char>(n[0])) || n[1] != '-') continue;
            if (IsLanguageVariant(n) || _stricmp(n.c_str(), "0-Lighthouse") == 0) continue;
            files.push_back(n);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    const bool scanned = !files.empty();
    if (!scanned) {
        Log("match: no campaign maps found under %ls; using the built-in list", dir.c_str());
        for (const auto& k : kKnown) files.push_back(k.file);
    }
    std::vector<MapEntry> out;
    for (const auto& f : files) {
        MapEntry e;
        e.file = f;
        e.title = f;
        e.order = 1000;
        for (size_t i = 0; i < sizeof(kKnown) / sizeof(kKnown[0]); ++i)
            if (_stricmp(kKnown[i].file, f.c_str()) == 0) {
                e.file = kKnown[i].file;
                e.title = kKnown[i].title;
                e.note = kKnown[i].note;
                e.recommended = kKnown[i].recommended;
                e.order = static_cast<int>(i);
            }
        out.push_back(e);
    }
    std::stable_sort(out.begin(), out.end(), [](const MapEntry& a, const MapEntry& b) {
        if (a.recommended != b.recommended) return a.recommended;
        if (a.order != b.order) return a.order < b.order;
        return _stricmp(a.file.c_str(), b.file.c_str()) < 0;
    });
    g_maps = out;
    std::string list;
    for (const auto& m : g_maps) list += (list.empty() ? "" : ", ") + m.file + (m.recommended ? "*" : "");
    Log("match: %u maps (%s; * = recommended): %s", static_cast<unsigned>(g_maps.size()),
        scanned ? "from ContentBaked\\pc\\Maps" : "built-in", list.c_str());
}

const std::vector<MapEntry>& Maps() {
    std::call_once(g_mapsOnce, BuildMapList);
    return g_maps;
}

int FindMap(const std::string& name) {
    const auto& maps = Maps();
    for (size_t i = 0; i < maps.size(); ++i)
        if (_stricmp(maps[i].file.c_str(), name.c_str()) == 0) return static_cast<int>(i);
    // Without the number ("Recreation"), or the friendly name with or without spaces/apostrophes.
    auto squash = [](const std::string& s) {
        std::string r;
        for (char c : s)
            if (isalnum(static_cast<unsigned char>(c))) r += static_cast<char>(tolower(static_cast<unsigned char>(c)));
        return r;
    };
    const std::string want = squash(name);
    if (want.empty()) return -1;
    for (size_t i = 0; i < maps.size(); ++i) {
        const std::string& f = maps[i].file;
        const std::string tail = f.size() > 2 && f[1] == '-' ? f.substr(2) : f;
        if (squash(tail) == want || squash(maps[i].title) == want) return static_cast<int>(i);
    }
    int hit = -1;
    for (size_t i = 0; i < maps.size(); ++i)
        if (squash(maps[i].title).find(want) != std::string::npos || squash(maps[i].file).find(want) != std::string::npos) {
            if (hit >= 0) return -1;  // ambiguous
            hit = static_cast<int>(i);
        }
    return hit;
}

// ---- Settings (coop.ini [Match]) ----------------------------------------------------------------------
enum Mode { kFfa = 0, kTdm, kHorde, kModes };
const char* const kModeKey[kModes] = {"ffa", "tdm", "horde"};
const char* const kModeTitle[kModes] = {"Free-for-all", "Team Deathmatch", "Horde (co-op waves)"};
const char* const kModeUpper[kModes] = {"FREE-FOR-ALL", "TEAM DEATHMATCH", "HORDE"};

struct MatchSettings {
    std::string map = "4-Recreation";
    int mode = kFfa;
    int killLimit = 25;    // FFA: player kills, TDM: team score; 0 = none
    int timeLimit = 10;    // minutes, 0 = none
    bool friendlyFire = false;
    int pvpHealth = 250;   // FFA/TDM max health, 0 = players keep their own
    int warmupSec = 20;    // later rounds (after results): warmup before the auto countdown
    int minPlayers = 2;
    int hordeWaves = 10;
    int hordeBase = 6;
    int waitSec = 60;      // first round: how long to wait for joined players to arrive
    bool useTravel = false;  // Method=travel: ServerTravel (gamesync) instead of "open"
    int bots = -1;           // FFA/TDM: -1 auto (fill to [Match] BotFill, default 4), 0 off, 1-8
    int botSkill = 1;        // 0 easy, 1 normal, 2 hard
};
const char* const kSkillKey[3] = {"easy", "normal", "hard"};
std::string BotsKey(int b) { return b < 0 ? std::string("auto") : std::to_string(b); }

std::mutex g_mu;
MatchSettings g_cfg;           // the choice (menus, !match)
bool g_startRequested = false;  // ImGui Start button -> game thread
std::string g_status;           // shown in both menus

int ParseMode(const char* s) {
    if (!_stricmp(s, "ffa") || !_stricmp(s, "dm") || !_stricmp(s, "deathmatch")) return kFfa;
    if (!_stricmp(s, "tdm") || !_stricmp(s, "team")) return kTdm;
    if (!_stricmp(s, "horde")) return kHorde;
    return -1;
}

std::wstring W(const std::string& s) { return std::wstring(s.begin(), s.end()); }

std::string IniStr(const wchar_t* key, const char* def) {
    wchar_t buf[256];
    GetPrivateProfileStringW(L"Match", key, W(def).c_str(), buf, 256, ConfigPath().c_str());
    std::string s;
    for (const wchar_t* p = buf; *p; ++p) s += static_cast<char>(*p < 128 ? *p : '?');
    return s;
}

int IniInt(const wchar_t* key, int def, int lo, int hi) {
    const int v = static_cast<int>(GetPrivateProfileIntW(L"Match", key, def, ConfigPath().c_str()));
    return v < lo ? lo : v > hi ? hi : v;
}

void IniPut(const wchar_t* key, const std::string& v) {
    if (!WritePrivateProfileStringW(L"Match", key, W(v).c_str(), ConfigPath().c_str()))
        Log("match: could not write [Match] %ls to coop.ini (err %lu)", key, GetLastError());
}

int Clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

void Sanitize(MatchSettings& s) {
    s.mode = Clamp(s.mode, 0, kModes - 1);
    s.killLimit = Clamp(s.killLimit, 0, 999);
    s.timeLimit = Clamp(s.timeLimit, 0, 180);
    s.pvpHealth = Clamp(s.pvpHealth, 0, 2550);
    s.warmupSec = Clamp(s.warmupSec, 0, 3600);
    s.minPlayers = Clamp(s.minPlayers, 1, 32);
    s.hordeWaves = Clamp(s.hordeWaves, 0, 255);
    s.hordeBase = Clamp(s.hordeBase, 1, 40);
    s.waitSec = Clamp(s.waitSec, 0, 600);
    s.bots = Clamp(s.bots, -1, 8);
    s.botSkill = Clamp(s.botSkill, 0, 2);
}

void LoadSettings() {
    MatchSettings s;
    s.map = IniStr(L"Map", "4-Recreation");
    const int m = ParseMode(IniStr(L"Mode", "ffa").c_str());
    s.mode = m < 0 ? kFfa : m;
    s.killLimit = IniInt(L"KillLimit", 25, 0, 999);
    s.timeLimit = IniInt(L"TimeLimit", 10, 0, 180);
    s.friendlyFire = IniInt(L"FriendlyFire", 0, 0, 1) != 0;
    s.pvpHealth = IniInt(L"PvpHealth", 250, 0, 2550);
    s.warmupSec = IniInt(L"WarmupSeconds", 20, 0, 3600);
    s.minPlayers = IniInt(L"MinPlayers", 2, 1, 32);
    s.hordeWaves = IniInt(L"HordeWaves", 10, 0, 255);
    s.hordeBase = IniInt(L"HordeBaseEnemies", 6, 1, 40);
    s.waitSec = IniInt(L"WaitSeconds", 60, 0, 600);
    s.useTravel = _stricmp(IniStr(L"Method", "open").c_str(), "travel") == 0;
    const std::string bots = IniStr(L"Bots", "auto");
    s.bots = !_stricmp(bots.c_str(), "auto") ? -1 : Clamp(atoi(bots.c_str()), 0, 8);
    const std::string skill = IniStr(L"BotDifficulty", "normal");
    s.botSkill = !_stricmp(skill.c_str(), "easy") ? 0 : !_stricmp(skill.c_str(), "hard") ? 2 : 1;
    std::lock_guard<std::mutex> l(g_mu);
    g_cfg = s;
}

void SaveSettings(const MatchSettings& s) {
    IniPut(L"Map", s.map);
    IniPut(L"Mode", kModeKey[s.mode]);
    IniPut(L"KillLimit", std::to_string(s.killLimit));
    IniPut(L"TimeLimit", std::to_string(s.timeLimit));
    IniPut(L"FriendlyFire", s.friendlyFire ? "1" : "0");
    IniPut(L"PvpHealth", std::to_string(s.pvpHealth));
    IniPut(L"WarmupSeconds", std::to_string(s.warmupSec));
    IniPut(L"MinPlayers", std::to_string(s.minPlayers));
    IniPut(L"HordeWaves", std::to_string(s.hordeWaves));
    IniPut(L"HordeBaseEnemies", std::to_string(s.hordeBase));
    IniPut(L"WaitSeconds", std::to_string(s.waitSec));
    IniPut(L"Method", s.useTravel ? "travel" : "open");
    IniPut(L"Bots", BotsKey(s.bots));
    IniPut(L"BotDifficulty", kSkillKey[s.botSkill]);
}

MatchSettings Current() {
    std::lock_guard<std::mutex> l(g_mu);
    return g_cfg;
}
}  // namespace

// 2026-12-22: a live `pvpcfg health 250` was undone by the next match start, which saved the old g_cfg value (100)
// back to coop.ini.
void PvpMatchSetHealth(int hp) {
    MatchSettings s;
    {
        std::lock_guard<std::mutex> l(g_mu);
        g_cfg.pvpHealth = hp;
        s = g_cfg;
    }
    SaveSettings(s);
}

namespace {

void SetStatus(const std::string& s) {
    std::lock_guard<std::mutex> l(g_mu);
    g_status = s;
}

std::string TitleOf(const std::string& file) {
    const int i = FindMap(file);
    return i >= 0 ? Maps()[i].title : file;
}

// ---- Start sequence (game thread) ------------------------------------------------------------------------
enum class Phase { Idle, Leaving, Settling, Waiting };
struct Run {
    Phase phase = Phase::Idle;
    MatchSettings s;
    std::string fromMap;
    void* fromPawn = nullptr;
    bool left = false;
    DWORD t0 = 0;       // phase start
    DWORD allHere = 0;  // Waiting: when every player was first seen on the map (0 = not yet)
} g_run;

const char* PhaseName(Phase p) {
    switch (p) {
        case Phase::Leaving: return "opening the map";
        case Phase::Settling: return "arrived";
        case Phase::Waiting: return "waiting for players";
        default: return "idle";
    }
}

bool Cmd(const std::string& c) {
    const bool ok = PvpModesCommand(c.c_str());
    if (!ok) Log("match: pvpmodes did not take '%s'", c.c_str());
    return ok;
}

bool BeginStart(const MatchSettings& in, std::string* why) {
    MatchSettings s = in;
    Sanitize(s);
    auto fail = [&](const std::string& w) {
        Log("match: cannot start: %s", w.c_str());
        SetStatus("Cannot start: " + w);
        if (why) *why = w;
        return false;
    };
    if (!IsHost()) return fail("only the host starts a match (you are joined to someone)");
    const int mi = FindMap(s.map);
    if (mi < 0) return fail("unknown map '" + s.map + "' (!match maps lists them)");
    s.map = Maps()[mi].file;
    PrefetchMap(s.map, "PvP match start");
    if (g_run.phase != Phase::Idle) Log("match: a start was in progress (%s); replacing it", PhaseName(g_run.phase));
    SaveSettings(s);
    {
        std::lock_guard<std::mutex> l(g_mu);
        g_cfg = s;
    }
    // Round settings for pvpmodes (live; [PvP] in coop.ini is left as it is).
    if (PvpModesArenaMode() || PvpModesHordeActive()) Cmd("mode off");  // puts the real inventory back
    Cmd("pvpcfg kills " + std::to_string(s.killLimit));
    Cmd("pvpcfg time " + std::to_string(s.timeLimit));
    Cmd(std::string("pvpcfg ff ") + (s.friendlyFire ? "on" : "off"));
    Cmd("pvpcfg health " + std::to_string(s.pvpHealth));
    Cmd("pvpcfg warmup " + std::to_string(s.warmupSec));
    Cmd("pvpcfg minplayers " + std::to_string(s.minPlayers));
    Cmd("pvpcfg waves " + std::to_string(s.hordeWaves));
    Cmd("pvpcfg horde " + std::to_string(s.hordeBase));
    Cmd("pvpcfg rotation ");  // the match stays on this map (results -> warmup -> next round)
    Cmd("pvpcfg bots " + std::string(s.mode == kHorde ? "0" : BotsKey(s.bots)));
    Cmd(std::string("pvpcfg botskill ") + kSkillKey[s.botSkill]);

    const NetStatus ns = GetNetStatus();
    g_run = Run{};
    g_run.s = s;
    g_run.fromMap = CurrentMapName();
    g_run.fromPawn = ReadLocalPlayer().pawn;
    g_run.t0 = GetTickCount();
    Log("match: starting %s on %s (%s) from '%s'; net %s, %u player(s) joined; kills %d, time %d min, ff %d, "
        "health %d, method %s",
        kModeKey[s.mode], s.map.c_str(), Maps()[mi].title.c_str(), g_run.fromMap.c_str(), ns.mode.c_str(), ns.peers,
        s.killLimit, s.timeLimit, s.friendlyFire, s.pvpHealth, s.useTravel ? "travel" : "open");
    bool issued = false;
    if (!s.useTravel) {
        const std::wstring cmd = L"open " + W(s.map);
        issued = ExecConsole(cmd.c_str());
        Log("match: console 'open %s' -> %d", s.map.c_str(), issued);
    }
    if (!issued) {
        const bool inLevel = !g_run.fromMap.empty() && _stricmp(g_run.fromMap.c_str(), "Entry") != 0;
        if (!inLevel && !s.useTravel) return fail("the console did not take 'open " + s.map + "' (see log)");
        Log("match: travelling with gamesync's ServerTravel (!travel %s)", s.map.c_str());
        const std::string t = "travel " + s.map;
        HandleGameSyncCommand(t.c_str());
    }
    g_run.phase = Phase::Leaving;
    SetStatus("Opening " + Maps()[mi].title + "...");
    return true;
}

void RunFrame(float) {
    PERF_SCOPE("pvpmatch");
    bool req = false;
    MatchSettings s;
    {
        std::lock_guard<std::mutex> l(g_mu);
        req = g_startRequested;
        g_startRequested = false;
        s = g_cfg;
    }
    if (req) BeginStart(s, nullptr);
    if (g_run.phase == Phase::Idle) return;

    const DWORD now = GetTickCount();
    const std::string map = CurrentMapName();
    const LocalPlayer lp = ReadLocalPlayer();
    const bool onTarget = _stricmp(map.c_str(), g_run.s.map.c_str()) == 0;
    switch (g_run.phase) {
        case Phase::Leaving: {
            if (!g_run.left && (map != g_run.fromMap || !lp.pawn || lp.pawn != g_run.fromPawn)) {
                g_run.left = true;
                Log("match: level changing ('%s' -> '%s', pawn %p)", g_run.fromMap.c_str(), map.c_str(), lp.pawn);
            }
            if (g_run.left && onTarget && lp.pawn) {
                Log("match: arrived on %s after %.1f s", map.c_str(), (now - g_run.t0) / 1000.f);
                g_run.phase = Phase::Settling;
                g_run.t0 = now;
                SetStatus("Arrived on " + TitleOf(map) + "; starting " + kModeTitle[g_run.s.mode] + "...");
            } else if (g_run.left && !map.empty() && !onTarget && _stricmp(map.c_str(), "Entry") != 0 && lp.pawn &&
                       now - g_run.t0 > 5000) {
                Log("match: ended up on '%s' instead of %s; giving up", map.c_str(), g_run.s.map.c_str());
                SetStatus("The map did not open (now on " + map + "). See the log.");
                g_run.phase = Phase::Idle;
            } else if (now - g_run.t0 > 120000) {
                Log("match: %s did not open within 120 s (map '%s', left %d); giving up", g_run.s.map.c_str(), map.c_str(),
                    g_run.left);
                SetStatus("The map did not open within 2 minutes. See the log.");
                g_run.phase = Phase::Idle;
            }
            break;
        }
        case Phase::Settling:
            if (!onTarget) {
                Log("match: left %s before the mode started; cancelled", g_run.s.map.c_str());
                g_run.phase = Phase::Idle;
                SetStatus("Cancelled: the map changed.");
                break;
            }
            if (now - g_run.t0 < 1500 || !lp.pawn) break;
            Cmd(std::string("mode ") + kModeKey[g_run.s.mode]);
            g_run.phase = Phase::Waiting;
            g_run.t0 = now;
            g_run.allHere = 0;
            break;
        case Phase::Waiting: {
            if (!onTarget) {
                g_run.phase = Phase::Idle;
                SetStatus("Cancelled: the map changed.");
                break;
            }
            const uint32_t peers = GetNetStatus().mode == "host" ? GetNetStatus().peers : 0;
            uint32_t here = 0;
            for (const auto& r : RemotePlayers())
                if (_stricmp(r.map.c_str(), g_run.s.map.c_str()) == 0 && r.ageMs < 3000) ++here;
            if (here >= peers && !g_run.allHere) {
                g_run.allHere = now;
                Log("match: %u of %u joined player(s) on the map", here, peers);
            }
            if (here < peers) g_run.allHere = 0;
            const bool timeout = now - g_run.t0 > static_cast<DWORD>(g_run.s.waitSec) * 1000u;
            if ((g_run.allHere && now - g_run.allHere > 3000) || timeout) {
                if (timeout && here < peers)
                    Log("match: %u of %u player(s) arrived within %d s; starting anyway (late players join the round)",
                        here, peers, g_run.s.waitSec);
                const int st = PvpModesStateCode();
                if (st == 1) Cmd("round start");  // warmup -> countdown -> match
                else Log("match: round already %s (state %d); not starting it again", st == 2 ? "counting down" : "running", st);
                Log("match: %s on %s started", kModeKey[g_run.s.mode], g_run.s.map.c_str());
                SetStatus(std::string(kModeTitle[g_run.s.mode]) + " on " + TitleOf(g_run.s.map) + " started.");
                g_run.phase = Phase::Idle;
            } else {
                char b[128];
                snprintf(b, sizeof(b), "Waiting for players: %u of %u on the map", here, peers);
                SetStatus(b);
            }
            break;
        }
        default: break;
    }
}

const int kKillSteps[] = {10, 15, 25, 50, 0};
const int kTimeSteps[] = {5, 10, 15, 20, 30, 0};

template <size_t N>
int NextStep(const int (&steps)[N], int cur) {
    for (size_t i = 0; i < N; ++i)
        if (steps[i] == cur) return steps[(i + 1) % N];
    return steps[0];
}

std::string Upper(std::string s) {
    for (auto& c : s) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    return s;
}
}  // namespace

// ---- public ---------------------------------------------------------------------------------------------
void StartPvpMatch() {
    LoadSettings();
    AddFrameCallback(&RunFrame);
    const MatchSettings s = Current();
    Log("match: ready ([Match] Map=%s Mode=%s KillLimit=%d TimeLimit=%d Method=%s; !match <map> <mode>)", s.map.c_str(),
        kModeKey[s.mode], s.killLimit, s.timeLimit, s.useTravel ? "travel" : "open");
}

std::string PvpMatchStatus() {
    std::lock_guard<std::mutex> l(g_mu);
    return g_status;
}

bool PvpMatchStart(std::string* why) { return BeginStart(Current(), why); }

std::string PvpMatchMapText() {
    const MatchSettings s = Current();
    const int i = FindMap(s.map);
    if (i < 0) return "MAP: " + Upper(s.map) + " (MISSING)";
    return "MAP: " + Upper(Maps()[i].title) + (Maps()[i].recommended ? " *" : "");
}

std::string PvpMatchModeText() { return std::string("MODE: ") + kModeUpper[Current().mode]; }

std::string PvpMatchKillsText() {
    const MatchSettings s = Current();
    if (s.mode == kHorde) return "WAVES: " + (s.hordeWaves ? std::to_string(s.hordeWaves) : std::string("ENDLESS"));
    return (s.mode == kTdm ? "TEAM SCORE LIMIT: " : "KILL LIMIT: ") +
           (s.killLimit ? std::to_string(s.killLimit) : std::string("NONE"));
}

std::string PvpMatchTimeText() {
    const int t = Current().timeLimit;
    return "TIME LIMIT: " + (t ? std::to_string(t) + " MIN" : std::string("NONE"));
}

std::string PvpMatchFriendlyFireText() { return std::string("FRIENDLY FIRE: ") + (Current().friendlyFire ? "ON" : "OFF"); }

bool PvpMatchIsTdm() { return Current().mode == kTdm; }
bool PvpMatchIsHorde() { return Current().mode == kHorde; }

std::string PvpMatchBotsText() {
    const MatchSettings s = Current();
    if (s.bots == 0) return "BOTS: OFF";
    return "BOTS: " + (s.bots < 0 ? std::string("AUTO") : std::to_string(s.bots)) + " (" + Upper(kSkillKey[s.botSkill]) + ")";
}

void PvpMatchCycleBots() {
    std::lock_guard<std::mutex> l(g_mu);
    g_cfg.bots = g_cfg.bots >= 8 ? -1 : g_cfg.bots + 1;  // auto, off, 1..8
}

void PvpMatchCycleMap(int dir) {
    const auto& maps = Maps();
    if (maps.empty()) return;
    std::lock_guard<std::mutex> l(g_mu);
    int i = FindMap(g_cfg.map);
    const int n = static_cast<int>(maps.size());
    i = i < 0 ? 0 : ((i + (dir < 0 ? -1 : 1)) % n + n) % n;
    g_cfg.map = maps[i].file;
    PrefetchMap(g_cfg.map, "PvP match menu");
}

void PvpMatchCycleMode() {
    std::lock_guard<std::mutex> l(g_mu);
    g_cfg.mode = (g_cfg.mode + 1) % kModes;
}

void PvpMatchCycleKills() {
    static const int kWaves[] = {5, 10, 15, 0};
    std::lock_guard<std::mutex> l(g_mu);
    if (g_cfg.mode == kHorde) g_cfg.hordeWaves = NextStep(kWaves, g_cfg.hordeWaves);
    else g_cfg.killLimit = NextStep(kKillSteps, g_cfg.killLimit);
}

void PvpMatchCycleTime() {
    std::lock_guard<std::mutex> l(g_mu);
    g_cfg.timeLimit = NextStep(kTimeSteps, g_cfg.timeLimit);
}

void PvpMatchToggleFriendlyFire() {
    std::lock_guard<std::mutex> l(g_mu);
    g_cfg.friendlyFire = !g_cfg.friendlyFire;
}

void DrawPvpMatchPage() {
    const auto& maps = Maps();
    MatchSettings s = Current();
    const bool joined = GetNetStatus().mode == "join";
    ImGui::TextWrapped("Pick a map and a mode. The map opens fresh (no save, no story progress); the level is cleared "
                       "for FFA/TDM, everyone gets every weapon and plasmid, and the round starts after the countdown "
                       "once all joined players have arrived.");
    if (joined) ImGui::TextColored(ImVec4(1.f, .6f, .3f, 1.f), "Only the host starts a match.");
    if (GetNetStatus().mode == "off")
        ImGui::TextDisabled("Not hosting: start hosting first (Host co-op game) so others can join. Starting alone works too.");

    int sel = FindMap(s.map);
    ImGui::Text("Map (* = recommended for PvP):");
    if (ImGui::BeginListBox("##maps", ImVec2(-1.f, ImGui::GetTextLineHeightWithSpacing() * 9.5f))) {
        bool otherHeader = false;
        for (size_t i = 0; i < maps.size(); ++i) {
            const MapEntry& m = maps[i];
            if (!m.recommended && !otherHeader) {
                otherHeader = true;
                ImGui::Separator();
                ImGui::TextDisabled("Other maps");
            }
            char label[128];
            snprintf(label, sizeof(label), "%s%s  (%s)", m.recommended ? "* " : "  ", m.title.c_str(), m.file.c_str());
            if (ImGui::Selectable(label, sel == static_cast<int>(i))) {
                sel = static_cast<int>(i);
                s.map = m.file;
                PrefetchMap(m.file, "PvP match menu");
            }
            if (!m.note.empty() && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", m.note.c_str());
        }
        ImGui::EndListBox();
    }
    ImGui::Combo("Mode", &s.mode, "Free-for-all\0Team Deathmatch\0Horde (co-op waves)\0");
    if (s.mode == kHorde) {
        ImGui::InputInt("Waves (0 = endless)", &s.hordeWaves);
        ImGui::InputInt("Enemies in the first wave", &s.hordeBase);
    } else {
        ImGui::InputInt(s.mode == kTdm ? "Team score limit (0 = none)" : "Kill limit (0 = none)", &s.killLimit);
        ImGui::InputInt("Player health (0 = keep own)", &s.pvpHealth);
        if (s.mode == kTdm) ImGui::Checkbox("Friendly fire", &s.friendlyFire);
        int botSel = s.bots < 0 ? 0 : s.bots + 1;
        ImGui::Combo("Bots", &botSel, "Auto (fill to 4 players)\0Off\0" "1\0" "2\0" "3\0" "4\0" "5\0" "6\0" "7\0" "8\0");
        s.bots = botSel == 0 ? -1 : botSel - 1;
        if (s.bots != 0) {
            ImGui::Combo("Bot difficulty", &s.botSkill, "Easy\0Normal\0Hard\0");
            ImGui::TextDisabled(s.mode == kTdm ? "TDM with bots: humans (Red) vs bots (Blue)." : "Bots fight players, not each other.");
        }
    }
    ImGui::InputInt("Time limit, minutes (0 = none)", &s.timeLimit);
    if (ImGui::TreeNode("More round settings")) {
        ImGui::InputInt("Wait for joined players, s", &s.waitSec);
        ImGui::InputInt("Warmup before later rounds, s (0 = manual)", &s.warmupSec);
        ImGui::InputInt("Min players for later rounds", &s.minPlayers);
        int method = s.useTravel ? 1 : 0;
        ImGui::Combo("Open the map with", &method, "open <map> (fresh)\0ServerTravel (keeps travel state)\0");
        s.useTravel = method == 1;
        ImGui::TreePop();
    }
    Sanitize(s);
    bool start = false;
    if (!joined) start = ImGui::Button("Start match", ImVec2(ImGui::GetContentRegionAvail().x, ImGui::GetFrameHeight() * 1.6f));
    {
        std::lock_guard<std::mutex> l(g_mu);
        g_cfg = s;
        if (start) {
            g_startRequested = true;
            g_status = "Starting...";
        }
    }
    const std::string st = PvpMatchStatus();
    if (!st.empty()) ImGui::TextWrapped("%s", st.c_str());
}

bool PvpMatchCommand(const char* line) {
    if (strncmp(line, "match", 5) != 0 || (line[5] != 0 && line[5] != ' ')) return false;
    const char* a = line + 5;
    while (*a == ' ') ++a;
    char w1[64] = {}, w2[32] = {};
    const int n = sscanf_s(a, "%63s %31s", w1, static_cast<unsigned>(sizeof(w1)), w2, static_cast<unsigned>(sizeof(w2)));
    if (n < 1 || !_stricmp(w1, "status")) {
        const MatchSettings s = Current();
        Log("match: choice %s %s (kills %d, time %d min, ff %d, health %d, waves %d, wait %d s, method %s); %s; status '%s'",
            s.map.c_str(), kModeKey[s.mode], s.killLimit, s.timeLimit, s.friendlyFire, s.pvpHealth, s.hordeWaves,
            s.waitSec, s.useTravel ? "travel" : "open", PhaseName(g_run.phase), PvpMatchStatus().c_str());
        Log("match: usage: !match <map> <ffa|tdm|horde> [kills N] [time MIN] [bots auto|N] | "
            "!match bots auto|N [easy|normal|hard] | !match start | !match maps | !match cancel | !match status");
        return true;
    }
    if (!_stricmp(w1, "maps")) {
        for (const auto& m : Maps())
            Log("match:   %-14s %s%s%s", m.file.c_str(), m.title.c_str(), m.recommended ? "  (recommended)" : "",
                m.note.empty() ? "" : (" - " + m.note).c_str());
        return true;
    }
    if (!_stricmp(w1, "bots")) {  // !match bots auto|0-8 [easy|normal|hard]: choice + live
        if (n >= 2) {
            std::lock_guard<std::mutex> l(g_mu);
            g_cfg.bots = !_stricmp(w2, "auto") ? -1 : Clamp(atoi(w2), 0, 8);
            char sk[16] = {};
            if (sscanf_s(a, "%*s %*s %15s", sk, static_cast<unsigned>(sizeof(sk))) == 1)
                g_cfg.botSkill = !_stricmp(sk, "easy") ? 0 : !_stricmp(sk, "hard") ? 2 : 1;
        }
        const MatchSettings s = Current();
        SaveSettings(s);
        if (IsHost()) {
            Cmd("pvpcfg bots " + BotsKey(s.bots));
            Cmd(std::string("pvpcfg botskill ") + kSkillKey[s.botSkill]);
        }
        Log("match: bots %s, %s (saved to [Match])", BotsKey(s.bots).c_str(), kSkillKey[s.botSkill]);
        return true;
    }
    if (!_stricmp(w1, "cancel")) {
        Log("match: start sequence cancelled (%s)", PhaseName(g_run.phase));
        g_run.phase = Phase::Idle;
        SetStatus("");
        return true;
    }
    MatchSettings s = Current();
    if (_stricmp(w1, "start") != 0) {
        if (n < 2) {
            Log("match: usage: !match <map> <ffa|tdm|horde> [kills N] [time MIN]");
            return true;
        }
        const int mi = FindMap(w1);
        const int mode = ParseMode(w2);
        if (mi < 0 || mode < 0) {
            Log("match: %s%s", mi < 0 ? "unknown or ambiguous map (see !match maps)" : "",
                mode < 0 ? (mi < 0 ? "; mode must be ffa, tdm or horde" : "mode must be ffa, tdm or horde") : "");
            return true;
        }
        s.map = Maps()[mi].file;
        s.mode = mode;
        // Optional "kills N" / "time MIN" / "ff on|off" / "health N" / "wait S" / "method open|travel".
        const char* p = strstr(a, w2);
        p = p ? p + strlen(w2) : "";
        char key[16], val[16];
        int used = 0;
        while (sscanf_s(p, "%15s %15s%n", key, static_cast<unsigned>(sizeof(key)), val, static_cast<unsigned>(sizeof(val)),
                        &used) == 2) {
            p += used;
            if (!_stricmp(key, "kills")) s.killLimit = atoi(val);
            else if (!_stricmp(key, "time")) s.timeLimit = atoi(val);
            else if (!_stricmp(key, "ff")) s.friendlyFire = !_stricmp(val, "on") || !strcmp(val, "1");
            else if (!_stricmp(key, "health")) s.pvpHealth = atoi(val);
            else if (!_stricmp(key, "waves")) s.hordeWaves = atoi(val);
            else if (!_stricmp(key, "wait")) s.waitSec = atoi(val);
            else if (!_stricmp(key, "method")) s.useTravel = !_stricmp(val, "travel");
            else if (!_stricmp(key, "bots")) s.bots = !_stricmp(val, "auto") ? -1 : atoi(val);
            else Log("match: ignored option '%s %s'", key, val);
        }
    }
    BeginStart(s, nullptr);
    return true;
}
bool PvpMatchStarting() { return g_run.phase != Phase::Idle; }
int PvpMatchStartingMode() { return g_run.phase == Phase::Idle ? 0 : g_run.s.mode + 1; }
}  // namespace coop
