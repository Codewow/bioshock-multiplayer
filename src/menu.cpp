// Multiplayer menu (ImGui). See menu.h.
//
// Profile rule: a copy that JOINS someone else must run on a separate profile (profile.cpp) so it
// never writes into the player's real saves. That redirect is decided at launch (the game reads its
// folders during startup), so joining from a copy started normally cannot happen at runtime: the
// menu saves Mode=join + address to coop.ini and asks for a restart. Hosting and stopping work at
// runtime in any copy. A copy launched as a joiner (or with SeparateProfile=1) can host/join/stop
// freely.
#include "menu.h"
#include "gamesync.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <imgui.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "browser.h"
#include "config.h"
#include "engine.h"
#include "pvpmatch.h"
#include "pvpmodes.h"
#include "frontend.h"
#include "hud.h"
#include "input_isolation.h"
#include "log.h"
#include "perf.h"
#include "net.h"
#include "overlay.h"
#include "profile.h"
#include "steamnet.h"
#include "wire_policy.h"

namespace coop {
namespace {
constexpr int kMaxRecent = 6;
constexpr size_t kMaxName = 23;  // HelloMsg/StateMsg name[24]

enum class Page { Main, Host, Join, PvP, Settings, Match, Browser };
enum class ReqKind { None, Host, Join, Stop, Quit };

struct Request {
    ReqKind kind = ReqKind::None;
    std::string address;
    int port = 0;
    std::string name;
    bool pvp = false;
    bool saveAsStartup = false;
    NetTransport transport = NetTransport::Enet;
    uint64_t steamHost = 0;  // Join over Steam: the host's SteamID
};

volatile LONG g_visible = 0;
volatile LONG g_onMainMenu = 0;
std::mutex g_mu;            // guards g_pending, g_result, g_needRestart
Request g_pending;
std::string g_result;       // last outcome, shown in the menu
bool g_needRestart = false;

// Menu data (initialised from Cfg()/coop.ini on first use by either menu). Owned by the render thread
// while the ImGui window is open and by the game thread while a native page is up; the two are never
// driven at the same time (the ImGui window takes all input while open).
std::mutex g_initMu;
bool g_uiInit = false;
Page g_page = Page::Main;
char g_name[32] = {};
// Join password ([Net] Password): a host asks players for it, a joining player sends it. Edited on the Host, Join and
// Settings pages (F10) and the native HOST / SETTINGS pages; asked for when a listed game needs one.
char g_password[64] = {};
// A server list game that needs a password, waiting for the password prompt (0 none, 1 native page, 2 F10).
int g_pwJoinFrom = 0;
BrowserJoin g_pwJoin;
std::string g_pwJoinName;
char g_addr[96] = {};
char g_pvpAddr[96] = {};
int g_port = 27960;
int g_pvpPort = 27960;
bool g_autoShow = true;
bool g_saveAsStartup = false;
std::vector<std::string> g_recent, g_pvpRecent;
std::vector<std::string> g_lanIps;
NetTransport g_transport = NetTransport::Enet;  // co-op host/join pages (PvP servers use direct IP)
char g_steamHost[32] = {};                      // join over Steam: host SteamID as typed

// Text prompt (ImGui) used by the native pages for address/port/name entry.
enum class Field { None, Address, Port, PvPAddress, PvPPort, Name, DefaultPort, SteamHost, Password, ListPassword };
volatile LONG g_promptOpen = 0;
Field g_promptField = Field::None;  // guarded by g_mu
char g_promptBuf[96] = {};
std::string g_promptTitle;
bool g_promptFocus = false;
bool g_promptHasResult = false;     // guarded by g_mu
bool g_promptOk = false;
std::string g_promptValue;

std::wstring W(const std::string& s) {
    std::wstring w(s.size() + 1, L'\0');
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), static_cast<int>(w.size()));
    w.resize(n > 0 ? n - 1 : 0);
    return w;
}

std::string N(const std::wstring& w) {
    char buf[512];
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, buf, sizeof(buf), nullptr, nullptr);
    return n > 0 ? std::string(buf) : std::string();
}

void IniWrite(const wchar_t* sec, const wchar_t* key, const std::string& v) {
    if (!WritePrivateProfileStringW(sec, key, W(v).c_str(), ConfigPath().c_str()))
        Log("menu: could not write [%ls] %ls to coop.ini (err %lu)", sec, key, GetLastError());
}

std::string IniRead(const wchar_t* sec, const wchar_t* key, const wchar_t* def) {
    wchar_t buf[256];
    GetPrivateProfileStringW(sec, key, def, buf, 256, ConfigPath().c_str());
    return N(buf);
}

std::vector<std::string> LoadList(const wchar_t* prefix) {
    std::vector<std::string> out;
    for (int i = 1; i <= kMaxRecent; ++i) {
        std::wstring key = std::wstring(prefix) + std::to_wstring(i);
        std::string v = IniRead(L"Menu", key.c_str(), L"");
        if (!v.empty()) out.push_back(v);
    }
    return out;
}

void SaveList(const wchar_t* prefix, const std::vector<std::string>& list) {
    for (int i = 1; i <= kMaxRecent; ++i) {
        std::wstring key = std::wstring(prefix) + std::to_wstring(i);
        IniWrite(L"Menu", key.c_str(), i <= static_cast<int>(list.size()) ? list[i - 1] : std::string());
    }
}

void PushRecent(std::vector<std::string>& list, const std::string& entry) {
    for (auto it = list.begin(); it != list.end();) it = (*it == entry) ? list.erase(it) : it + 1;
    list.insert(list.begin(), entry);
    if (list.size() > kMaxRecent) list.resize(kMaxRecent);
}

// "host:port" or "host" -> host + port (port unchanged when absent/invalid).
void SplitHostPort(const std::string& in, std::string& host, int& port) {
    host = in;
    size_t c = in.rfind(':');
    if (c != std::string::npos && in.find(':') == c) {  // one colon only (not IPv6)
        int p = atoi(in.c_str() + c + 1);
        host = in.substr(0, c);
        if (p > 0 && p < 65536) port = p;
    }
    while (!host.empty() && host.back() == ' ') host.pop_back();
    while (!host.empty() && host.front() == ' ') host.erase(host.begin());
}

std::string Trimmed(const char* s) {
    std::string r(s);
    while (!r.empty() && r.back() == ' ') r.pop_back();
    while (!r.empty() && r.front() == ' ') r.erase(r.begin());
    if (r.size() > kMaxName) r.resize(kMaxName);
    return r;
}

void SetResult(const std::string& s) {
    std::lock_guard<std::mutex> l(g_mu);
    g_result = s;
}

void LoadLanIps() {
    g_lanIps.clear();
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return;
    char host[256];
    if (gethostname(host, sizeof(host)) == 0) {
        addrinfo hints{};
        hints.ai_family = AF_INET;
        addrinfo* res = nullptr;
        if (getaddrinfo(host, nullptr, &hints, &res) == 0) {
            for (addrinfo* a = res; a; a = a->ai_next) {
                char ip[64];
                auto* sin = reinterpret_cast<sockaddr_in*>(a->ai_addr);
                if (inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip))) g_lanIps.push_back(ip);
            }
            freeaddrinfo(res);
        }
    }
    WSACleanup();
}

void Post(const Request& r) {
    std::lock_guard<std::mutex> l(g_mu);
    g_pending = r;
    g_result = "working...";
}

// ---- game thread ---------------------------------------------------------------------------------
void PersistNet(const char* mode, const Request& r) {
    if (mode) IniWrite(L"Net", L"Mode", mode);
    if (!r.address.empty()) IniWrite(L"Net", L"Address", r.address);
    if (r.port > 0) IniWrite(L"Net", L"Port", std::to_string(r.port));
    if (!r.name.empty()) IniWrite(L"Net", L"Name", r.name);
    IniWrite(L"Net", L"Transport", r.transport == NetTransport::Steam ? "steam" : "enet");
    if (r.steamHost) IniWrite(L"Net", L"SteamHost", steamnet::SteamIdString(r.steamHost));
}

bool Steam(const Request& r) { return r.transport == NetTransport::Steam; }
std::string JoinTarget(const Request& r) {
    return Steam(r) ? std::string("the Steam host") : r.address + ":" + std::to_string(r.port);
}

void ApplyRequest(const Request& r) {
    if (r.kind == ReqKind::Host || r.kind == ReqKind::Join) {
        SetNextNetPassword(g_password);  // applied while the network is stopped (net.h)
        IniWrite(L"Net", L"Password", g_password);
    }
    switch (r.kind) {
        case ReqKind::Host: {
            Log("menu: host requested (%s, port %d, name '%s')", Steam(r) ? "steam" : "enet", r.port, r.name.c_str());
            const bool ok = StartNetRuntimeTransport(NetMode::Host, r.transport, 0, std::string(), r.port, r.name);
            PersistNet(r.saveAsStartup ? "host" : nullptr, r);
            SetResult(!ok       ? "Could not restart networking (see log)."
                      : Steam(r) ? "Hosting through Steam. Friends can join from their Steam friends list (Join Game) "
                                   "or accept your invite."
                                 : "Hosting on port " + std::to_string(r.port) + ".");
            break;
        }
        case ReqKind::Join: {
            if (Steam(r)) Log("menu: join requested (Steam host, name '%s')", r.name.c_str());
            else {
                LogAddAddressSecret(r.address);  // log privacy: a typed host name shows as lan / host (log.h)
                Log("menu: join requested (%s:%d, name '%s', pvp %d)", LogAddress(r.address).c_str(), r.port, r.name.c_str(), r.pvp);
            }
            if (!ProfileRedirectActive()) {
                // Joining must use a separate profile, which is chosen at launch: save and ask for a restart.
                PersistNet("join", r);
                {
                    std::lock_guard<std::mutex> l(g_mu);
                    g_needRestart = true;
                    g_result = "Saved. Restart the game to join " + JoinTarget(r) +
                               " (joining copies use a separate save profile so your own saves are never touched).";
                }
                Log("menu: join saved to coop.ini; restart required (profile redirect not active)");
                break;
            }
            const bool ok = StartNetRuntimeTransport(NetMode::Join, r.transport, r.steamHost, r.address, r.port, r.name);
            PersistNet(r.saveAsStartup ? "join" : nullptr, r);
            SetResult(ok ? "Connecting to " + JoinTarget(r) + "..."
                         : "Could not restart networking (see log).");
            break;
        }
        case ReqKind::Stop: {
            Log("menu: stop requested");
            const bool ok = StopNet();
            if (r.saveAsStartup) IniWrite(L"Net", L"Mode", "off");
            SetResult(ok ? "Multiplayer stopped." : "Could not stop networking (see log).");
            break;
        }
        case ReqKind::Quit: {
            Log("menu: quit requested (restart to apply join)");
            GuestProgressFlush("quit");
            ExecConsole(L"quit");
            break;
        }
        default:
            break;
    }
}

bool IsMainMenuMap(const std::string& m) { return _stricmp(m.c_str(), "Entry") == 0; }

// Commands from the patched front end ("CoopMenu <args>"), queued by the console hook.
std::mutex g_feMu;
std::vector<std::string> g_feQueue;

void OnFrontEndCommand(const std::string& args) {
    std::lock_guard<std::mutex> l(g_feMu);
    g_feQueue.push_back(args);
}

// ---- native pages (game thread) ------------------------------------------------------------------
// The patched front end shows up to kRows rows in the game's own menu style; this side decides what
// they say and what selecting one does. Rows: 'h' header, 'i' info (not selectable), 's' selectable.
void InitUi();
void OpenPrompt(Field f, const std::string& title, const std::string& value);

constexpr int kRows = 10;
constexpr size_t kRowChars = 34;
enum class NPage { Main, Host, Join, PvP, Settings, Match, Browser };
enum NAct {
    NA_None, NA_Host, NA_Join, NA_PvP, NA_Settings, NA_Stop, NA_Back, NA_StartHost, NA_EditAddr, NA_EditPort,
    NA_Recent0, NA_Recent1, NA_Recent2, NA_JoinNow, NA_EditName, NA_EditDefPort, NA_TogglePanel, NA_OpenImGui,
    NA_Quit, NA_ToggleTransport, NA_Invite, NA_EditSteamHost, NA_Friend0, NA_Friend1,
    NA_Match, NA_MatchMap, NA_MatchMode, NA_MatchKills, NA_MatchTime, NA_MatchFF, NA_MatchStart, NA_MatchBots,
    NA_Browser, NA_ListMatch, NA_BrMode, NA_BrShow, NA_BrServer0, NA_BrServer1, NA_BrPage, NA_BrRefresh, NA_EditPassword
};
struct NRow {
    char kind;
    std::string text;
    int act;
};
std::vector<NPage> g_nStack;
std::vector<NRow> g_nRows;
int g_nSel = -1;
DWORD g_nLastRefresh = 0;
std::vector<steamnet::FriendHost> g_nFriends;  // friends listed on the native join page

// Native SERVER LIST page (same serverlist backends as the F10 page; its own filter state). Each game takes two rows:
// its name (selectable: joins) and a summary line (mode, map, players, ping); kBrPerPage games per page.
constexpr size_t kBrPerPage = 2;
int g_nbMode = 0;    // 0 any, 1 co-op, 2 ffa, 3 tdm, 4 horde
int g_nbShow = 0;    // bit 0: not full, bit 1: all versions
int g_nbPage = 0;
std::vector<serverlist::ServerEntry> g_nbShown;  // the games on the current page (row order)
const char* const kBrModeTags[] = {"", "coop", "ffa", "tdm", "horde"};
const char* const kBrModeNames[] = {"ANY", "CO-OP", "FREE-FOR-ALL", "TEAM DM", "HORDE"};

// The filtered, sorted games (ping first, unknown last) and the page's slice in g_nbShown.
std::vector<serverlist::ServerEntry> NBrowserFiltered(bool* running) {
    std::vector<serverlist::ServerEntry> all = BrowserRowsSnapshot(running), out;
    serverlist::Filter f;
    f.mode = kBrModeTags[g_nbMode];
    f.notFull = (g_nbShow & 1) != 0;
    f.versionMatch = (g_nbShow & 2) == 0;
    for (const auto& e : all)
        if (serverlist::PassesFilter(e, f, kProtocolVersion)) out.push_back(e);
    serverlist::SortEntries(out, serverlist::SortKey::Name, true);
    serverlist::SortEntries(out, serverlist::SortKey::Ping, true);
    return out;
}

std::string Upper(std::string s) {
    for (auto& ch : s)
        if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    if (s.size() > kRowChars) s = s.substr(0, kRowChars - 3) + "...";
    return s;
}

std::string StatusText() {
    NetStatus ns = GetNetStatus();
    if (ns.mode == "off") return "STATUS: NOT CONNECTED";
    std::string s = "STATUS: " + ns.state;
    if (ns.mode == "host") s += " (" + std::to_string(ns.peers) + " JOINED)";
    return s;
}

std::string ResultText() {
    std::lock_guard<std::mutex> l(g_mu);
    return g_result;
}

std::string TransportRowText() {
    return g_transport == NetTransport::Steam ? "CONNECTION: STEAM (FRIENDS)" : "CONNECTION: DIRECT IP";
}

std::vector<NRow> BuildRows(NPage p) {
    std::vector<NRow> r;
    const NetStatus ns = GetNetStatus();
    switch (p) {
        case NPage::Main:
            r.push_back({'h', "MULTIPLAYER", NA_None});
            r.push_back({'s', "HOST CO-OP GAME", NA_Host});
            r.push_back({'s', "JOIN GAME", NA_Join});
            r.push_back({'s', "SERVER LIST (F10)", NA_Browser});
            r.push_back({'s', "JOIN PVP SERVER", NA_PvP});
            if (ns.mode != "join") r.push_back({'s', "PVP MATCH (MAP + MODE)", NA_Match});
            r.push_back({'s', "SETTINGS", NA_Settings});
            if (ns.mode != "off") r.push_back({'s', "STOP MULTIPLAYER", NA_Stop});
            r.push_back({'s', "BACK", NA_Back});
            r.push_back({'i', StatusText(), NA_None});
            break;
        case NPage::Host:
            r.push_back({'h', "HOST CO-OP GAME", NA_None});
            r.push_back({'s', TransportRowText(), NA_ToggleTransport});
            if (g_transport == NetTransport::Steam) {
                const uint64_t id = steamnet::LocalSteamId();
                r.push_back({'i', id ? "STEAM ID: " + steamnet::SteamIdString(id) : steamnet::StatusText(), NA_None});
            } else {
                r.push_back({'i', "YOUR IP: " + (g_lanIps.empty() ? std::string("UNKNOWN") : g_lanIps[0]) + "  PORT: " +
                                      std::to_string(g_port), NA_None});
            }
            r.push_back({'s', ns.mode == "host" ? "RESTART HOSTING" : "START HOSTING", NA_StartHost});
            r.push_back({'s', BrowserListingRowText(), NA_ListMatch});
            r.push_back({'s', g_password[0] ? "PASSWORD: SET (SELECT TO CHANGE)" : "PASSWORD: NONE (SELECT TO SET)", NA_EditPassword});
            if (g_transport == NetTransport::Steam && ns.mode == "host")
                r.push_back({'s', "INVITE FRIENDS (STEAM OVERLAY)", NA_Invite});
            if (ns.mode == "host") r.push_back({'s', "STOP HOSTING", NA_Stop});
            r.push_back({'s', "BACK", NA_Back});
            r.push_back({'i', StatusText(), NA_None});
            if (ns.mode == "host") r.push_back({'i', "THEN START OR LOAD A GAME", NA_None});
            break;
        case NPage::Join:
        case NPage::PvP: {
            const bool pvp = p == NPage::PvP;
            const std::vector<std::string>& recent = pvp ? g_pvpRecent : g_recent;
            r.push_back({'h', pvp ? "JOIN PVP SERVER" : "JOIN GAME", NA_None});
            if (!pvp) r.push_back({'s', TransportRowText(), NA_ToggleTransport});
            if (!pvp && g_transport == NetTransport::Steam) {
                r.push_back({'s', std::string("HOST STEAM ID: ") + (g_steamHost[0] ? g_steamHost : "(SELECT TO ENTER)"),
                             NA_EditSteamHost});
                g_nFriends = steamnet::FriendsHosting();
                for (size_t i = 0; i < g_nFriends.size() && i < 2; ++i)
                    r.push_back({'s', "JOIN FRIEND: " + g_nFriends[i].name, NA_Friend0 + static_cast<int>(i)});
            } else {
                r.push_back({'s', std::string("ADDRESS: ") + (pvp ? g_pvpAddr : g_addr), NA_EditAddr});
                r.push_back({'s', "PORT: " + std::to_string(pvp ? g_pvpPort : g_port), NA_EditPort});
                for (size_t i = 0; i < recent.size() && i < (pvp ? 3u : 2u); ++i)
                    r.push_back({'s', "RECENT: " + recent[i], NA_Recent0 + static_cast<int>(i)});
            }
            r.push_back({'s', ProfileRedirectActive() ? "JOIN" : "JOIN (NEEDS RESTART)", NA_JoinNow});
            bool restart;
            {
                std::lock_guard<std::mutex> l(g_mu);
                restart = g_needRestart;
            }
            if (restart) r.push_back({'s', "QUIT GAME NOW", NA_Quit});
            r.push_back({'s', "BACK", NA_Back});
            r.push_back({'i', restart ? std::string("SAVED: RELAUNCH TO JOIN") : StatusText(), NA_None});
            break;
        }
        case NPage::Match: {
            r.push_back({'h', "PVP MATCH", NA_None});
            r.push_back({'s', PvpMatchMapText(), NA_MatchMap});
            r.push_back({'s', PvpMatchModeText(), NA_MatchMode});
            r.push_back({'s', PvpMatchKillsText(), NA_MatchKills});
            r.push_back({'s', PvpMatchTimeText(), NA_MatchTime});
            if (PvpMatchIsTdm()) r.push_back({'s', PvpMatchFriendlyFireText(), NA_MatchFF});
            if (!PvpMatchIsHorde()) r.push_back({'s', PvpMatchBotsText(), NA_MatchBots});
            r.push_back({'s', "START MATCH", NA_MatchStart});
            if (!PvpMatchIsTdm()) r.push_back({'s', "MORE OPTIONS (F10)", NA_OpenImGui});  // 10 rows max
            r.push_back({'s', "BACK", NA_Back});
            const std::string st = PvpMatchStatus();
            r.push_back({'i', st.empty() ? std::string("* = RECOMMENDED MAP") : st, NA_None});
            break;
        }
        case NPage::Browser: {
            bool running = false;
            const std::vector<serverlist::ServerEntry> games = NBrowserFiltered(&running);
            const int pages = serverlist::PageCount(games.size(), kBrPerPage);
            g_nbPage = serverlist::ClampPage(g_nbPage, games.size(), kBrPerPage);
            g_nbShown.clear();
            for (size_t i = g_nbPage * kBrPerPage; i < games.size() && g_nbShown.size() < kBrPerPage; ++i)
                g_nbShown.push_back(games[i]);
            r.push_back({'h', games.empty() ? std::string("SERVER LIST")
                                            : "SERVER LIST: " + std::to_string(games.size()) + (games.size() == 1 ? " GAME" : " GAMES"),
                         NA_None});
            r.push_back({'s', std::string("MODE: ") + kBrModeNames[g_nbMode], NA_BrMode});
            static const char* const shows[] = {"SHOW: SAME VERSION", "SHOW: SAME VERSION, NOT FULL", "SHOW: ALL VERSIONS",
                                                "SHOW: ALL VERSIONS, NOT FULL"};
            r.push_back({'s', shows[g_nbShow & 3], NA_BrShow});
            for (size_t i = 0; i < g_nbShown.size(); ++i) {
                const serverlist::ServerEntry& e = g_nbShown[i];
                const bool joinable = e.info.proto == kProtocolVersion;  // other versions: shown, not selectable
                r.push_back({joinable ? 's' : 'i', (e.info.password ? "[PW] " : "") + e.info.name, NA_BrServer0 + static_cast<int>(i)});
                r.push_back({'i', "  " + serverlist::CompactSummary(e, kProtocolVersion, kRowChars - 2), NA_None});
            }
            if (pages > 1)
                r.push_back({'s', "NEXT PAGE (" + std::to_string(g_nbPage + 1) + "/" + std::to_string(pages) + ")", NA_BrPage});
            else
            {
                std::string st = running ? std::string("SEARCHING...") : games.empty() ? std::string("NO GAMES FOUND") : ResultText();
                if (st.empty() || st == "working...") st = "SELECT A GAME TO JOIN";
                r.push_back({'i', st, NA_None});
            }
            r.push_back({'s', running ? "REFRESH (SEARCHING...)" : "REFRESH", NA_BrRefresh});
            r.push_back({'s', "BACK", NA_Back});
            break;
        }
        case NPage::Settings:
            r.push_back({'h', "SETTINGS", NA_None});
            r.push_back({'s', std::string("NAME: ") + g_name, NA_EditName});
            r.push_back({'s', "PORT: " + std::to_string(g_port), NA_EditDefPort});
            r.push_back({'s', g_password[0] ? "JOIN PASSWORD: SET" : "JOIN PASSWORD: NONE", NA_EditPassword});
            r.push_back({'s', std::string("STATUS PANEL: ") + (OverlayPanelVisible() ? "ON" : "OFF"), NA_TogglePanel});
            r.push_back({'s', "MORE OPTIONS (F10)", NA_OpenImGui});
            r.push_back({'s', "BACK", NA_Back});
            break;
    }
    if (r.size() > kRows) r.resize(kRows);
    return r;
}

bool NSetRow(int i, const NRow* row) {
    // Server and player names reach these rows: plain text only (the row is a Flash text field).
    const std::string text = row ? Upper(PlainMenuText(row->text)) : std::string();
    const wchar_t* kind = !row ? L"x" : row->kind == 's' ? L"s" : row->kind == 'h' ? L"h" : L"i";
    return FlashCallStrStrInt(L"CoopSetRow", W(text), kind, i);
}

// Shows the page on top of the stack. keepSel: stay on the same row if it is still selectable.
bool NRender(bool keepSel) {
    if (g_nStack.empty()) return false;
    g_nRows = BuildRows(g_nStack.back());
    for (int i = 0; i < kRows; ++i)
        if (!NSetRow(i, i < static_cast<int>(g_nRows.size()) ? &g_nRows[i] : nullptr)) {
            Log("menu: could not reach the front end movie (row %d)", i);
            return false;
        }
    int sel = keepSel ? g_nSel : -1;
    if (sel < 0 || sel >= static_cast<int>(g_nRows.size()) || g_nRows[sel].kind != 's') {
        sel = -1;
        for (int i = 0; i < static_cast<int>(g_nRows.size()) && sel < 0; ++i)
            if (g_nRows[i].kind == 's') sel = i;
    }
    g_nSel = sel < 0 ? 0 : sel;
    g_nLastRefresh = GetTickCount();
    return FlashCallInt(L"CoopShowPage", g_nSel);
}

void NClose() {
    g_nStack.clear();
    g_nRows.clear();
    FlashCallVoid(L"CoopHidePage");
}

void NPush(NPage p) {
    g_nStack.push_back(p);
    g_nSel = -1;
    NRender(false);
}

void NBack() {
    if (!g_nStack.empty()) g_nStack.pop_back();
    if (g_nStack.empty()) {
        NClose();
        return;
    }
    g_nSel = -1;
    NRender(false);
}

// Keeps info rows (status) current while a page is up.
void NRefresh() {
    if (g_nStack.empty() || GetTickCount() - g_nLastRefresh < 1000) return;
    g_nLastRefresh = GetTickCount();
    std::vector<NRow> rows = BuildRows(g_nStack.back());
    if (rows.size() != g_nRows.size()) {
        NRender(true);
        return;
    }
    for (size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].text == g_nRows[i].text && rows[i].kind == g_nRows[i].kind) continue;
        if (rows[i].kind != g_nRows[i].kind || rows[i].kind == 's') {
            NRender(true);  // a selectable row changed: redraw the page (keeps the selection)
            return;
        }
        NSetRow(static_cast<int>(i), &rows[i]);
        g_nRows[i] = rows[i];
    }
}

// Join over Steam (co-op page): the typed SteamID or a friend's host id.
void NJoinSteam(uint64_t id) {
    if (!id && !steamnet::ParseSteamId(g_steamHost, id)) {
        SetResult("Enter the host's SteamID first (17 digits; shown on the host's HOST CO-OP GAME page).");
        OpenPrompt(Field::SteamHost, "Host SteamID (17 digits)", g_steamHost);
        return;
    }
    strncpy_s(g_steamHost, steamnet::SteamIdString(id).c_str(), _TRUNCATE);
    Request r;
    r.kind = ReqKind::Join;
    r.transport = NetTransport::Steam;
    r.steamHost = id;
    r.name = Trimmed(g_name);
    ApplyRequest(r);
}

void NJoin(bool pvp) {
    if (!pvp && g_transport == NetTransport::Steam) {
        NJoinSteam(0);
        return;
    }
    std::string h;
    int p = pvp ? g_pvpPort : g_port;
    SplitHostPort(pvp ? g_pvpAddr : g_addr, h, p);
    if (h.empty()) {
        SetResult("Enter an address first.");
        OpenPrompt(pvp ? Field::PvPAddress : Field::Address, pvp ? "PvP server address" : "Host address", "");
        return;
    }
    std::vector<std::string>& recent = pvp ? g_pvpRecent : g_recent;
    PushRecent(recent, h + ":" + std::to_string(p));
    SaveList(pvp ? L"PvPRecent" : L"Recent", recent);
    if (pvp) {
        IniWrite(L"Menu", L"PvPAddress", h);
        IniWrite(L"Menu", L"PvPPort", std::to_string(p));
    }
    Request r;
    r.kind = ReqKind::Join;
    r.address = h;
    r.port = p;
    r.name = Trimmed(g_name);
    r.pvp = pvp;
    ApplyRequest(r);
}

void NSelect(int row) {
    if (g_nStack.empty() || row < 0 || row >= static_cast<int>(g_nRows.size()) || g_nRows[row].kind != 's') return;
    g_nSel = row;
    const NPage page = g_nStack.back();
    const bool pvp = page == NPage::PvP;
    const int act = g_nRows[row].act;
    switch (act) {
        case NA_Host: NPush(NPage::Host); return;
        case NA_Join: NPush(NPage::Join); return;
        case NA_PvP: NPush(NPage::PvP); return;
        case NA_Settings: NPush(NPage::Settings); return;
        case NA_Match: NPush(NPage::Match); return;
        case NA_MatchMap: PvpMatchCycleMap(1); break;
        case NA_MatchMode: PvpMatchCycleMode(); break;
        case NA_MatchKills: PvpMatchCycleKills(); break;
        case NA_MatchTime: PvpMatchCycleTime(); break;
        case NA_MatchFF: PvpMatchToggleFriendlyFire(); break;
        case NA_MatchBots: PvpMatchCycleBots(); break;
        case NA_MatchStart: {
            std::string why;
            if (PvpMatchStart(&why)) {
                NClose();  // the level is loading: leave the main menu page
                return;
            }
            SetResult("Cannot start the match: " + why);
            break;
        }
        case NA_Back: NBack(); return;
        case NA_Stop: {
            Request r;
            r.kind = ReqKind::Stop;
            ApplyRequest(r);
            break;
        }
        case NA_StartHost: {
            Request r;
            r.kind = ReqKind::Host;
            r.port = g_port;
            r.name = Trimmed(g_name);
            r.transport = g_transport;
            ApplyRequest(r);
            break;
        }
        case NA_ToggleTransport:
            g_transport = g_transport == NetTransport::Steam ? NetTransport::Enet : NetTransport::Steam;
            break;
        case NA_Invite: steamnet::OpenInviteOverlay(); break;
        case NA_ListMatch: BrowserCycleListing(); break;
        case NA_Browser:
            g_nbPage = 0;
            BrowserRequestRefresh();
            NPush(NPage::Browser);
            return;
        case NA_BrMode:
            g_nbMode = (g_nbMode + 1) % 5;
            g_nbPage = 0;
            break;
        case NA_BrShow:
            g_nbShow = (g_nbShow + 1) & 3;
            g_nbPage = 0;
            break;
        case NA_BrPage: {
            bool running = false;
            const size_t n = NBrowserFiltered(&running).size();
            g_nbPage = (g_nbPage + 1) % serverlist::PageCount(n, kBrPerPage);
            break;
        }
        case NA_BrRefresh:
            BrowserRequestRefresh();
            break;
        case NA_BrServer0:
        case NA_BrServer1: {
            const size_t i = static_cast<size_t>(act - NA_BrServer0);
            if (i >= g_nbShown.size()) break;
            const BrowserJoin j = BrowserJoinFor(g_nbShown[i]);
            if (j.password) {  // ask for the password first (NApplyPrompt joins)
                g_pwJoinFrom = 1;
                g_pwJoin = j;
                g_pwJoinName = g_nbShown[i].info.name;
                OpenPrompt(Field::ListPassword, "Password for " + g_pwJoinName, g_password);
                return;
            }
            Log("menu: native server list: join '%s' via %s", g_nbShown[i].info.name.c_str(), j.steam ? "steam relay" : "direct");
            if (j.steam) {
                g_transport = NetTransport::Steam;
                NJoinSteam(j.steamHost);
            } else if (!j.address.empty() && j.port > 0) {
                g_transport = NetTransport::Enet;
                LogAddAddressSecret(j.address);  // log privacy (log.h)
                strncpy_s(g_addr, j.address.c_str(), _TRUNCATE);
                g_port = j.port;
                NJoin(false);
            } else {
                SetResult("That listing has no address to join.");
                break;
            }
            NPush(NPage::Join);  // the join page shows the connection state (or the restart step)
            return;
        }
        case NA_EditSteamHost: OpenPrompt(Field::SteamHost, "Host SteamID (17 digits)", g_steamHost); return;
        case NA_Friend0:
        case NA_Friend1: {
            const size_t i = static_cast<size_t>(act - NA_Friend0);
            if (i < g_nFriends.size()) NJoinSteam(g_nFriends[i].hostId);
            break;
        }
        case NA_EditAddr:
            OpenPrompt(pvp ? Field::PvPAddress : Field::Address, pvp ? "PvP server address" : "Host address",
                       pvp ? g_pvpAddr : g_addr);
            return;
        case NA_EditPort:
            OpenPrompt(pvp ? Field::PvPPort : Field::Port, "Port", std::to_string(pvp ? g_pvpPort : g_port));
            return;
        case NA_Recent0:
        case NA_Recent1:
        case NA_Recent2: {
            const auto& recent = pvp ? g_pvpRecent : g_recent;
            const size_t i = static_cast<size_t>(act - NA_Recent0);
            if (i < recent.size()) {
                std::string h;
                int p = pvp ? g_pvpPort : g_port;
                SplitHostPort(recent[i], h, p);
                strncpy_s(pvp ? g_pvpAddr : g_addr, sizeof(g_addr), h.c_str(), _TRUNCATE);
                (pvp ? g_pvpPort : g_port) = p;
            }
            break;
        }
        case NA_JoinNow: NJoin(pvp); break;
        case NA_Quit: {
            Request r;
            r.kind = ReqKind::Quit;
            ApplyRequest(r);
            return;
        }
        case NA_EditName: OpenPrompt(Field::Name, "Player name", g_name); return;
        case NA_EditPassword: OpenPrompt(Field::Password, "Join password (empty = none)", g_password); return;
        case NA_EditDefPort: OpenPrompt(Field::DefaultPort, "Default port", std::to_string(g_port)); return;
        case NA_TogglePanel: {
            const bool on = !OverlayPanelVisible();
            SetOverlayPanelVisible(on);
            IniWrite(L"Overlay", L"StartVisible", on ? "1" : "0");
            break;
        }
        case NA_OpenImGui:
            if (page == NPage::Match) g_page = Page::Match;
            SetMenuVisible(true);
            return;
        default: return;
    }
    NRender(true);
}

void PostBrowserJoin(const BrowserJoin& j);

// A game picked on the native server list page once its password is known.
void NJoinListed(const BrowserJoin& j, const std::string& name) {
    Log("menu: native server list: join '%s' via %s", name.c_str(), j.steam ? "steam relay" : "direct");
    if (j.steam) {
        g_transport = NetTransport::Steam;
        NJoinSteam(j.steamHost);
    } else if (!j.address.empty() && j.port > 0) {
        g_transport = NetTransport::Enet;
        LogAddAddressSecret(j.address);  // log privacy (log.h)
        strncpy_s(g_addr, j.address.c_str(), _TRUNCATE);
        g_port = j.port;
        NJoin(false);
    } else {
        SetResult("That listing has no address to join.");
        return;
    }
    NPush(NPage::Join);
}

// A value typed into the ImGui prompt.
void NApplyPrompt(Field f, bool ok, const std::string& value) {
    if (!ok && f == Field::ListPassword) g_pwJoinFrom = 0;  // cancelled: no join
    if (ok) {
        std::string v = value;
        while (!v.empty() && v.back() == ' ') v.pop_back();
        while (!v.empty() && v.front() == ' ') v.erase(v.begin());
        const int port = atoi(v.c_str());
        switch (f) {
            case Field::Address:
            case Field::PvPAddress: {
                std::string h;
                int p = f == Field::Address ? g_port : g_pvpPort;
                SplitHostPort(v, h, p);
                strncpy_s(f == Field::Address ? g_addr : g_pvpAddr, sizeof(g_addr), h.c_str(), _TRUNCATE);
                (f == Field::Address ? g_port : g_pvpPort) = p;
                break;
            }
            case Field::Port:
            case Field::PvPPort:
            case Field::DefaultPort:
                if (port > 0 && port < 65536) {
                    (f == Field::PvPPort ? g_pvpPort : g_port) = port;
                    if (f == Field::DefaultPort) IniWrite(L"Net", L"Port", std::to_string(port));
                }
                break;
            case Field::SteamHost: {
                uint64_t id = 0;
                if (steamnet::ParseSteamId(v.c_str(), id)) strncpy_s(g_steamHost, v.c_str(), _TRUNCATE);
                else SetResult("That is not a SteamID (17 digits, starts with 7656).");
                break;
            }
            case Field::Password:
            case Field::ListPassword: {
                strncpy_s(g_password, v.c_str(), _TRUNCATE);
                IniWrite(L"Net", L"Password", g_password);
                const int from = f == Field::ListPassword ? g_pwJoinFrom : 0;
                g_pwJoinFrom = 0;
                if (from == 1) {
                    NJoinListed(g_pwJoin, g_pwJoinName);
                    return;
                }
                if (from == 2) PostBrowserJoin(g_pwJoin);
                break;
            }
            case Field::Name: {
                const std::string name = Trimmed(v.c_str());
                if (!name.empty()) {
                    strncpy_s(g_name, name.c_str(), _TRUNCATE);
                    IniWrite(L"Net", L"Name", name);
                }
                break;
            }
            default:
                break;
        }
        Log("menu: prompt value set");
    }
    if (!g_nStack.empty()) NRender(true);
}

void HandleFrontEndCommand(const std::string& args) {
    if (args == "ready" || args.rfind("ready ", 0) == 0) {
        // "ready <screen>": Start (original 2007 start screen) or StartScreenPlus (Remastered).
        Log("menu: native MULTIPLAYER item is live on the main menu (%s)", args.size() > 6 ? args.c_str() + 6 : "?");
        FrontEndReady();
        g_nStack.clear();  // the start screen was (re)entered: its page mode starts closed
    } else if (args == "open") {
        InitUi();
        g_nStack.clear();
        g_nStack.push_back(NPage::Main);
        g_nSel = -1;
        if (!NRender(false)) {
            Log("menu: native pages unavailable; opening the ImGui menu instead");
            g_nStack.clear();
            SetMenuVisible(true);
        }
    } else if (args.rfind("select ", 0) == 0) {
        NSelect(atoi(args.c_str() + 7));
    } else if (args == "back") {
        NBack();
    } else {
        Log("menu: unhandled front end command '%s'", args.c_str());
    }
}

void MenuFrame(float) {
    PERF_SCOPE("menu");
    static std::string lastMap = "\x01";
    const std::string map = CurrentMapName();
    if (map != lastMap) {
        const bool main = IsMainMenuMap(map);
        InterlockedExchange(&g_onMainMenu, main ? 1 : 0);
        if (main) {
            // With the native MULTIPLAYER item in the game's menu, the ImGui window stays behind F10.
            const bool show = g_autoShow && !FrontEndPatched();
            Log("menu: main menu map '%s' loaded%s", map.c_str(), show ? "; showing multiplayer menu" : "");
            // Back at the main menu outside a match start: the PvP/Horde mode ends, so a story game started from
            // here is not a TDM round (user 2026-12-22: "I just started a new story game and it's saying I am in a
            // tdm match").
            if (IsHost() && (PvpModesArenaMode() || PvpModesHordeActive()) && !PvpMatchStarting()) {
                Log("menu: main menu outside a match start: arena mode off");
                PvpModesCommand("mode off");
            }
            if (show) SetMenuVisible(true);
        } else if (IsMainMenuMap(lastMap) && MenuVisible()) {
            SetMenuVisible(false);  // a level is loading: give the game its input back
        }
        g_nStack.clear();
        lastMap = map;
    }
    Request r;
    {
        std::lock_guard<std::mutex> l(g_mu);
        r = g_pending;
        g_pending = Request{};
    }
    if (r.kind != ReqKind::None) ApplyRequest(r);
    uint64_t steamHost = 0;
    if (steamnet::TakeJoinRequest(steamHost)) {
        // "Join Game" in the Steam friends list / an accepted invite while the game runs. A normally
        // launched copy saves the join and asks for a restart (separate profile), like the menu does.
        InitUi();
        g_transport = NetTransport::Steam;
        strncpy_s(g_steamHost, steamnet::SteamIdString(steamHost).c_str(), _TRUNCATE);
        Request j;
        j.kind = ReqKind::Join;
        j.transport = NetTransport::Steam;
        j.steamHost = steamHost;
        j.name = Trimmed(g_name);
        ApplyRequest(j);
        g_page = Page::Join;
        SetMenuVisible(true);
    }
    EnsureFrontEndExecHook();
    std::vector<std::string> fe;
    {
        std::lock_guard<std::mutex> l(g_feMu);
        fe.swap(g_feQueue);
    }
    for (auto& cmd : fe) HandleFrontEndCommand(cmd);
    {
        Field f = Field::None;
        bool ok = false;
        std::string value;
        {
            std::lock_guard<std::mutex> l(g_mu);
            if (g_promptHasResult) {
                g_promptHasResult = false;
                f = g_promptField;
                ok = g_promptOk;
                value = g_promptValue;
                g_promptField = Field::None;
            }
        }
        if (f != Field::None) NApplyPrompt(f, ok, value);
    }
    NRefresh();
}

void UpdateCapture() { SetUiInputCapture(g_visible != 0 || g_promptOpen != 0 || PvpModesShopVisible()); }

void OpenPrompt(Field f, const std::string& title, const std::string& value) {
    {
        std::lock_guard<std::mutex> l(g_mu);
        g_promptField = f;
        g_promptTitle = title;
        strncpy_s(g_promptBuf, value.c_str(), _TRUNCATE);
        g_promptFocus = true;
        g_promptHasResult = false;
    }
    InterlockedExchange(&g_promptOpen, 1);
    UpdateCapture();
    Log("menu: text prompt '%s' opened", title.c_str());
}

// Render thread.
void ClosePrompt(bool ok) {
    {
        std::lock_guard<std::mutex> l(g_mu);
        g_promptOk = ok;
        g_promptValue = g_promptBuf;
        g_promptHasResult = true;
    }
    InterlockedExchange(&g_promptOpen, 0);
    UpdateCapture();
}

void DrawPrompt(float scale) {
    ImGuiIO& io = ImGui::GetIO();
    std::string title;
    bool focus;
    {
        std::lock_guard<std::mutex> l(g_mu);
        title = g_promptTitle;
        focus = g_promptFocus;
        g_promptFocus = false;
    }
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.5f));
    const float w = (std::min)(480.f * scale, io.DisplaySize.x - 16.f);
    ImGui::SetNextWindowSizeConstraints(ImVec2(w, 0.f), ImVec2(w, io.DisplaySize.y));
    ImGui::SetNextWindowBgAlpha(0.95f);
    bool ok = false, cancel = false;
    if (ImGui::Begin((title + "###coopprompt").c_str(), nullptr,
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
        if (focus) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(-1.f);
        Field pf;
        {
            std::lock_guard<std::mutex> l(g_mu);
            pf = g_promptField;
        }
        const bool secret = pf == Field::Password || pf == Field::ListPassword;
        if (ImGui::InputText("##value", g_promptBuf, sizeof(g_promptBuf),
                             ImGuiInputTextFlags_EnterReturnsTrue | (secret ? ImGuiInputTextFlags_Password : 0)))
            ok = true;
        if (ImGui::Button("OK", ImVec2(120.f * scale, 0.f))) ok = true;
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(120.f * scale, 0.f))) cancel = true;
        ImGui::TextDisabled("Enter: OK   Esc: cancel");
    }
    ImGui::End();
    if (ok || cancel) ClosePrompt(ok);
}

// ---- render thread -------------------------------------------------------------------------------
void InitUi() {
    std::lock_guard<std::mutex> l(g_initMu);
    if (g_uiInit) return;
    g_uiInit = true;
    const Config& c = Cfg();
    strncpy_s(g_name, c.playerName.c_str(), _TRUNCATE);
    strncpy_s(g_password, c.joinPassword.c_str(), _TRUNCATE);
    strncpy_s(g_addr, c.address.c_str(), _TRUNCATE);
    g_port = c.port;
    std::string pvp = IniRead(L"Menu", L"PvPAddress", L"");
    strncpy_s(g_pvpAddr, (pvp.empty() ? c.address : pvp).c_str(), _TRUNCATE);
    g_pvpPort = atoi(IniRead(L"Menu", L"PvPPort", std::to_wstring(c.port).c_str()).c_str());
    if (g_pvpPort <= 0 || g_pvpPort > 65535) g_pvpPort = c.port;
    g_transport = c.transport;
    if (c.steamHost) strncpy_s(g_steamHost, steamnet::SteamIdString(c.steamHost).c_str(), _TRUNCATE);
    g_recent = LoadList(L"Recent");
    g_pvpRecent = LoadList(L"PvPRecent");
    LoadLanIps();
}

bool BigButton(const char* label) { return ImGui::Button(label, ImVec2(ImGui::GetContentRegionAvail().x, ImGui::GetFrameHeight() * 1.6f)); }

void StatusBlock() {
    NetStatus ns = GetNetStatus();
    ImGui::Text("Status: %s - %s", ns.mode.c_str(), ns.state.c_str());
    if (!g_onMainMenu)
        ImGui::TextDisabled("You are in a level: switching host/join mid-game works but is less tested.");
    if (ns.mode != "off") ImGui::Text("Players connected: %u%s", ns.peers, ns.mode == "join" ? "" : " (clients)");
    if (ns.mode != "off") ImGui::TextWrapped("Connection: %s", ns.transport.c_str());
    std::string result;
    bool restart;
    {
        std::lock_guard<std::mutex> l(g_mu);
        result = g_result;
        restart = g_needRestart;
    }
    if (!result.empty()) ImGui::TextWrapped("%s", result.c_str());
    if (restart) {
        if (ImGui::Button("Quit game now (relaunch from Steam to join)")) {
            Request r;
            r.kind = ReqKind::Quit;
            Post(r);
        }
    }
}

void NameField() {
    ImGui::InputText("Player name", g_name, kMaxName + 1);
    ImGui::InputTextWithHint("Join password", "none", g_password, sizeof(g_password), ImGuiInputTextFlags_Password);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Hosting: players must give this password to join (empty = anyone).\n"
                          "Joining: the password of the game you join. Saved to coop.ini [Net] Password.");
}

void PageMain() {
    const bool active = GetNetStatus().mode != "off";
    if (BigButton("Host co-op game")) g_page = Page::Host;
    if (BigButton("Join a game")) g_page = Page::Join;
    if (BigButton("Server list")) g_page = Page::Browser;
    if (BigButton("Join a PvP server")) g_page = Page::PvP;
    if (GetNetStatus().mode != "join" && BigButton("PvP match (pick map + mode)")) g_page = Page::Match;
    if (BigButton("Settings")) g_page = Page::Settings;
    if (active && BigButton("Stop multiplayer")) {
        Request r;
        r.kind = ReqKind::Stop;
        r.saveAsStartup = g_saveAsStartup;
        Post(r);
    }
    ImGui::Spacing();
    if (BigButton("Back to game (F10)")) SetMenuVisible(false);
}

void TransportPicker() {
    int t = g_transport == NetTransport::Steam ? 1 : 0;
    ImGui::RadioButton("Direct (IP address)", &t, 0);
    ImGui::SameLine();
    ImGui::RadioButton("Steam (friends, no port forwarding)", &t, 1);
    g_transport = t ? NetTransport::Steam : NetTransport::Enet;
    if (t) {
        ImGui::TextDisabled("%s", steamnet::StatusText().c_str());
        if (!steamnet::Ready())
            ImGui::TextWrapped("Steam networking is not available right now; starting will fall back to Direct.");
    }
}

void PageHost() {
    TransportPicker();
    const bool steam = g_transport == NetTransport::Steam;
    ImGui::TextWrapped(steam ? "Host a co-op game through Steam: friends join you from their Steam friends list "
                               "(right-click you > Join Game) or from an invite. Start or load a game from the normal "
                               "menu after hosting; players can join while you play."
                             : "Host a co-op game: other players join your address. Start or load a game from the "
                               "normal menu after hosting; players can join while you play.");
    NameField();
    if (steam) {
        const uint64_t id = steamnet::LocalSteamId();
        if (id) {
            const std::string s = steamnet::SteamIdString(id);
            ImGui::Text("Your SteamID: %s", s.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("Copy")) ImGui::SetClipboardText(s.c_str());
            ImGui::TextWrapped("Friends can join you from Steam. Others can type this SteamID on their Join page.");
        }
        if (GetNetStatus().mode == "host" && ImGui::Button("Invite friends (Steam overlay)"))
            steamnet::OpenInviteOverlay();
    } else {
        ImGui::InputInt("Port", &g_port);
        if (g_port < 1) g_port = 1;
        if (g_port > 65535) g_port = 65535;
        ImGui::Text("Listening on: %s", Cfg().bindAddress.c_str());
        if (!g_lanIps.empty()) {
            std::string ips;
            for (auto& ip : g_lanIps) ips += (ips.empty() ? "" : ", ") + ip;
            ImGui::TextWrapped("Your LAN address: %s  (internet play needs port %d forwarded, UDP; or use Steam)",
                               ips.c_str(), g_port);
        }
    }
    DrawListingOptions();
    ImGui::Checkbox("Host automatically next launch", &g_saveAsStartup);
    if (BigButton(GetNetStatus().mode == "host" ? "Restart hosting" : "Start hosting")) {
        Request r;
        r.kind = ReqKind::Host;
        r.port = g_port;
        r.name = Trimmed(g_name);
        r.saveAsStartup = g_saveAsStartup;
        r.transport = g_transport;
        Post(r);
    }
    DrawPvpModesSettings();
}

void PostSteamJoin(uint64_t id) {
    strncpy_s(g_steamHost, steamnet::SteamIdString(id).c_str(), _TRUNCATE);
    Request r;
    r.kind = ReqKind::Join;
    r.transport = NetTransport::Steam;
    r.steamHost = id;
    r.name = Trimmed(g_name);
    r.saveAsStartup = g_saveAsStartup;
    Post(r);
}

// A row picked on the Server list page: Steam relay by SteamID, or direct ENet address:port.
void PostBrowserJoin(const BrowserJoin& j) {
    if (j.steam) {
        g_transport = NetTransport::Steam;
        PostSteamJoin(j.steamHost);
        return;
    }
    if (j.address.empty() || j.port <= 0) {
        SetResult("That listing has no address to join.");
        return;
    }
    g_transport = NetTransport::Enet;
    LogAddAddressSecret(j.address);  // log privacy (log.h)
    Request r;
    r.kind = ReqKind::Join;
    r.address = j.address;
    r.port = j.port;
    r.name = Trimmed(g_name);
    r.pvp = j.pvp;
    r.saveAsStartup = g_saveAsStartup;
    Post(r);
}

void SteamJoinForm() {
    NameField();
    ImGui::InputText("Host SteamID", g_steamHost, sizeof(g_steamHost));
    auto friends = steamnet::FriendsHosting();
    ImGui::TextDisabled("Friends hosting (BioShock Remastered, co-op):");
    if (friends.empty()) ImGui::TextDisabled("  none right now");
    for (size_t i = 0; i < friends.size() && i < 8; ++i) {
        ImGui::PushID(static_cast<int>(i));
        if (ImGui::SmallButton("Join")) PostSteamJoin(friends[i].hostId);
        ImGui::SameLine();
        ImGui::Text("%s  %s", friends[i].name.c_str(), friends[i].status.c_str());
        ImGui::PopID();
    }
    if (!ProfileRedirectActive())
        ImGui::TextWrapped("Joining needs a restart: this copy was started on your own save profile, and joining "
                           "copies always use a separate one. Your choice is saved to coop.ini.");
    ImGui::Checkbox("Join automatically next launch", &g_saveAsStartup);
    if (BigButton("Join game")) {
        uint64_t id = 0;
        if (!steamnet::ParseSteamId(g_steamHost, id)) {
            SetResult("Enter the host's SteamID (17 digits, shown on the host's Host page), or pick a friend.");
            return;
        }
        PostSteamJoin(id);
    }
}

void JoinForm(bool pvp) {
    if (!pvp) {
        TransportPicker();
        if (g_transport == NetTransport::Steam) {
            SteamJoinForm();
            return;
        }
    }
    char* addr = pvp ? g_pvpAddr : g_addr;
    int& port = pvp ? g_pvpPort : g_port;
    std::vector<std::string>& recent = pvp ? g_pvpRecent : g_recent;
    NameField();
    ImGui::InputText(pvp ? "Server address" : "Host address", addr, sizeof(g_addr));
    ImGui::InputInt("Port", &port);
    if (port < 1) port = 1;
    if (port > 65535) port = 65535;
    if (!recent.empty()) {
        ImGui::TextDisabled("Recent:");
        for (size_t i = 0; i < recent.size(); ++i) {
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::SmallButton(recent[i].c_str())) {
                std::string h;
                int p = port;
                SplitHostPort(recent[i], h, p);
                strncpy_s(addr, sizeof(g_addr), h.c_str(), _TRUNCATE);
                port = p;
            }
            ImGui::PopID();
            if (i + 1 < recent.size()) ImGui::SameLine();
        }
    }
    if (!ProfileRedirectActive())
        ImGui::TextWrapped("Joining needs a restart: this copy was started on your own save profile, and joining "
                           "copies always use a separate one. Your choice is saved to coop.ini.");
    ImGui::Checkbox("Join automatically next launch", &g_saveAsStartup);
    if (BigButton(pvp ? "Join server" : "Join game")) {
        std::string h;
        int p = port;
        SplitHostPort(addr, h, p);
        if (h.empty()) {
            SetResult("Enter an address first.");
            return;
        }
        port = p;
        strncpy_s(addr, sizeof(g_addr), h.c_str(), _TRUNCATE);
        PushRecent(recent, h + ":" + std::to_string(p));
        SaveList(pvp ? L"PvPRecent" : L"Recent", recent);
        if (pvp) {
            IniWrite(L"Menu", L"PvPAddress", h);
            IniWrite(L"Menu", L"PvPPort", std::to_string(p));
        }
        Request r;
        r.kind = ReqKind::Join;
        r.address = h;
        r.port = p;
        r.name = Trimmed(g_name);
        r.pvp = pvp;
        r.saveAsStartup = g_saveAsStartup;
        Post(r);
    }
}

void PageSettings() {
    NameField();
    ImGui::InputInt("Default port", &g_port);
    if (g_port < 1) g_port = 1;
    if (g_port > 65535) g_port = 65535;
    bool panel = OverlayPanelVisible();
    if (ImGui::Checkbox("Show co-op status panel (Insert)", &panel)) {
        SetOverlayPanelVisible(panel);
        IniWrite(L"Overlay", L"StartVisible", panel ? "1" : "0");
    }
    if (ImGui::Checkbox("Open this menu on the main menu", &g_autoShow))
        IniWrite(L"Menu", L"AutoShow", g_autoShow ? "1" : "0");
    if (BigButton("Save")) {
        const std::string name = Trimmed(g_name);
        if (!name.empty()) IniWrite(L"Net", L"Name", name);
        IniWrite(L"Net", L"Port", std::to_string(g_port));
        SetResult(GetNetStatus().mode == "off" ? "Saved." : "Saved. Name/port apply the next time you host or join.");
        Log("menu: settings saved (name '%s', port %d)", name.c_str(), g_port);
    }
    ImGui::TextDisabled("Note: a new name also means a new joining profile folder.");
    ImGui::TextDisabled("The whole overlay (and this menu) is [Overlay] Enabled in coop.ini.");
}
}  // namespace

void StartMenu() {
    g_autoShow = IniRead(L"Menu", L"AutoShow", L"1") != "0";
    SetFrontEndCommandHandler(&OnFrontEndCommand);
    AddFrameCallback(&MenuFrame);
    Log("menu: ready (F10 toggles; auto-show on main menu %d; separate profile %d)", g_autoShow,
        ProfileRedirectActive());
}

bool MenuVisible() { return g_visible != 0 || g_promptOpen != 0; }
void RefreshUiCapture() { UpdateCapture(); }

void SetMenuVisible(bool on) {
    if (!on && g_promptOpen) ClosePrompt(false);  // Esc while typing: cancel the prompt
    if ((g_visible != 0) == on) return;
    InterlockedExchange(&g_visible, on ? 1 : 0);
    UpdateCapture();
    Log("menu: %s", on ? "opened" : "closed");
}

void ToggleMenu() { SetMenuVisible(g_visible == 0); }

const char* RepoDisplay() {
    static std::string s;
    s = Cfg().repoUrl;
    if (s.rfind("https://", 0) == 0) s = s.substr(8);
    return s.c_str();
}

bool MenuCommand(const char* line) {
    if (strncmp(line, "menu ", 5) != 0) return false;
    const char* a = line + 5;
    InitUi();
    if (strncmp(a, "join ", 5) == 0) {
        BrowserJoin j;
        const int row = atoi(a + 5);
        if (BrowserRow(row, &j)) {
            Log("menu: !menu join: server list row %d", row);
            PostBrowserJoin(j);
        } else {
            Log("menu: !menu join: no joinable server list row %d", row);
        }
        return true;
    }
    if (strcmp(a, "hide") == 0) {
        SetMenuVisible(false);
        return true;
    }
    // "!menu native main|host|browser": the game's own MULTIPLAYER pages (patched front end); "!menu select <row>".
    if (strncmp(a, "native", 6) == 0) {
        const char* pg = a[6] == ' ' ? a + 7 : "main";
        SetMenuVisible(false);
        g_nStack.clear();
        g_nStack.push_back(NPage::Main);
        if (strcmp(pg, "host") == 0) g_nStack.push_back(NPage::Host);
        if (strcmp(pg, "browser") == 0) {
            g_nbPage = 0;
            BrowserRequestRefresh();
            g_nStack.push_back(NPage::Browser);
        }
        g_nSel = -1;
        Log("menu: !menu native %s -> %d", pg, NRender(false));
        return true;
    }
    if (strncmp(a, "select ", 7) == 0) {
        NSelect(atoi(a + 7));
        return true;
    }
    if (strncmp(a, "prompt ", 7) == 0) {  // testing aid: answer the open text prompt (as if typed + Enter)
        if (g_promptOpen) {
            {
                std::lock_guard<std::mutex> l(g_mu);
                strncpy_s(g_promptBuf, a + 7, _TRUNCATE);
            }
            ClosePrompt(true);
            Log("menu: !menu prompt: answered");
        } else {
            Log("menu: !menu prompt: no prompt open");
        }
        return true;
    }
    g_page = strcmp(a, "host") == 0      ? Page::Host
             : strcmp(a, "join") == 0    ? Page::Join
             : strcmp(a, "browser") == 0 ? Page::Browser
                                         : Page::Main;
    SetMenuVisible(true);
    return true;
}

void DrawSessionBanner() {
    static bool shown = false;
    static DWORD until = 0;
    if (!shown) {
        const NetStatus ns = GetNetStatus();
        const bool session = ns.state.rfind("connected as", 0) == 0 || (ns.mode == "host" && ns.peers > 0);
        if (!session) return;
        shown = true;
        until = GetTickCount() + 12000;
        Log("menu: session started: banner 'BioShock Multiplayer - %s' shown", RepoDisplay());
    }
    if (GetTickCount() > until) return;
    char text[256];
    snprintf(text, sizeof(text), "BioShock Multiplayer - %s", RepoDisplay());
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const ImVec2 ts = ImGui::CalcTextSize(text);
    const float s = HudScale();
    const ImVec2 at(io.DisplaySize.x * 0.5f - ts.x * 0.5f, io.DisplaySize.y - 90.f * s);
    dl->AddRectFilled(ImVec2(at.x - 10.f * s, at.y - 6.f * s), ImVec2(at.x + ts.x + 10.f * s, at.y + ts.y + 6.f * s),
                      IM_COL32(0, 0, 0, 150), 4.f * s);
    dl->AddText(at, IM_COL32(230, 230, 230, 255), text);
}

void DrawMenu() {
    if (!MenuVisible()) return;
    if (!g_uiInit) InitUi();
    ImGuiIO& io = ImGui::GetIO();
    if (g_promptOpen) {
        DrawPrompt(HudScale());
        if (!g_visible) return;
    }
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Appearing,
                            ImVec2(0.5f, 0.5f));
    // Fonts and style are already scaled to the window (hud.h); only fixed widths need the factor.
    const float scale = HudScale();
    const float w = (std::min)((g_page == Page::Browser ? 860.f : 560.f) * scale, io.DisplaySize.x - 16.f);
    ImGui::SetNextWindowSizeConstraints(ImVec2(w, 0.f), ImVec2(w, io.DisplaySize.y));
    ImGui::SetNextWindowBgAlpha(0.92f);
    bool open = true;
    const char* titles[] = {"Multiplayer", "Multiplayer - Host co-op game", "Multiplayer - Join a game",
                            "Multiplayer - Join a PvP server", "Multiplayer - Settings", "Multiplayer - PvP match",
                            "Multiplayer - Server list"};
    char title[96];
    snprintf(title, sizeof(title), "%s###coopmenu", titles[static_cast<int>(g_page)]);
    if (ImGui::Begin(title, &open, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize)) {
        switch (g_page) {
            case Page::Main: PageMain(); break;
            case Page::Host: PageHost(); break;
            case Page::Join: JoinForm(false); break;
            case Page::PvP:
                ImGui::TextWrapped("PvP rules (damage between players) are set by the server.");
                JoinForm(true);
                break;
            case Page::Settings: PageSettings(); break;
            case Page::Match: DrawPvpMatchPage(); break;
            case Page::Browser: {
                BrowserJoin j;
                if (DrawServerListPage(&j)) {
                    if (j.password) {
                        g_pwJoinFrom = 2;
                        g_pwJoin = j;
                        OpenPrompt(Field::ListPassword, "Password for this game", g_password);
                    } else {
                        PostBrowserJoin(j);
                    }
                }
                if (!ProfileRedirectActive())
                    ImGui::TextWrapped("Joining needs a restart: this copy was started on your own save profile, and "
                                       "joining copies always use a separate one. Your choice is saved to coop.ini.");
                break;
            }
        }
        if (g_page != Page::Main) {
            ImGui::Spacing();
            if (ImGui::Button("< Back")) g_page = Page::Main;
        }
        ImGui::Separator();
        StatusBlock();
        ImGui::TextDisabled("BioShock Multiplayer - %s", RepoDisplay());
        ImGui::SameLine();
        // Opens the browser only on the player's own click, and only the configured https link (never network data).
        if (ImGui::SmallButton("Open page")) {
            const std::string url = Cfg().repoUrl;
            if (url.rfind("https://", 0) == 0) {
                const std::wstring w(url.begin(), url.end());
                const auto r = reinterpret_cast<intptr_t>(ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
                Log("menu: project page opened on the player's click -> %d", static_cast<int>(r));
            }
        }
        ImGui::TextDisabled("F10: show/hide   Esc: close");
    }
    ImGui::End();
    if (!open) SetMenuVisible(false);
}
}  // namespace coop
