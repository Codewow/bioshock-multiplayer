// In-game server list, BioShock 1 glue. See browser.h; core in serverlist.h, backends in serverlist_net.h.
//
// Threads: the backends are driven only by the game thread (BrowserFrame). The render thread (menu
// page) reads a snapshot of the merged rows and backend states under g_mu and posts requests
// (refresh, visibility) through atomics/g_mu. Nothing here blocks: the master backend has its own
// worker, LAN and Steam calls are non-blocking.
#include "browser.h"

#include <windows.h>
#include <imgui.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <mutex>
#include <vector>

#include "config.h"
#include "engine.h"
#include "hud.h"
#include "log.h"
#include "net.h"
#include "perf.h"
#include "pvpmodes.h"
#include "serverlist.h"
#include "serverlist_net.h"
#include "steamnet.h"

namespace coop {
namespace sl = serverlist;
namespace {
constexpr const char* kGameTag = "bs1";

struct Settings {
    sl::Visibility listing = sl::Visibility::Friends;
    std::string serverName;  // empty = "<player name>'s game"
    int maxPlayers = 0;      // 0 = auto: the host's join limit for its mode ([Coop]/[PvP] MaxPlayers, player_cap.h);
                             // a value only lowers what the listing shows (the join limit is what is enforced)
    bool lan = true;
    int lanPort = 27969;
    std::string masterUrl;   // empty = off (no requests)
    std::string region;
};
Settings g_set;

std::vector<std::unique_ptr<sl::ListingBackend>> g_backends;  // game thread only
std::vector<std::string> g_forbidden;                         // Windows user + PC name (never published)
std::string g_instance;

std::mutex g_mu;  // guards everything below
sl::Visibility g_vis = sl::Visibility::Friends;
bool g_refreshWanted = false;
bool g_queryRunning = false;
DWORD g_lastQuery = 0;
std::vector<sl::ServerEntry> g_rows;
std::vector<std::pair<std::string, std::string>> g_status;  // backend name, state text
std::string g_listedAs;  // "Host-1234's game (Co-op, 3-Arcadia, 2/4)" while hosting, else ""

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    return s;
}
std::wstring Wide(const std::string& s) {
    std::wstring w(s.size() + 1, L'\0');
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), static_cast<int>(w.size()));
    w.resize(n > 0 ? n - 1 : 0);
    return w;
}
std::string Ini(const wchar_t* key, const wchar_t* def) {
    wchar_t buf[512];
    GetPrivateProfileStringW(L"Browser", key, def, buf, 512, ConfigPath().c_str());
    return Narrow(buf);
}

void LoadForbidden() {
    wchar_t buf[256];
    DWORD n = 256;
    if (GetUserNameW(buf, &n)) g_forbidden.push_back(Narrow(buf));
    n = 256;
    if (GetComputerNameW(buf, &n)) g_forbidden.push_back(Narrow(buf));
}

std::string MapDisplay(const std::string& map) {
    if (map.empty() || _stricmp(map.c_str(), "Entry") == 0) return "Main menu";
    return map;
}

const char* ModeTag() {
    switch (PvpModesLoadoutMode()) {
        case 1: return "ffa";
        case 2: return "tdm";
        case 3: return "horde";
        default: return "coop";
    }
}

// Game thread: what this host lists right now.
sl::Listing BuildListing(const NetStatus& ns) {
    sl::Listing l;
    l.game = kGameTag;
    l.proto = kProtocolVersion;
    l.version = kModVersion;
    const std::string player = ns.name.empty() ? Cfg().playerName : ns.name;
    const std::string wanted = g_set.serverName.empty() ? player + "'s game" : g_set.serverName;
    l.name = sl::SafeServerName(wanted, g_forbidden, "BioShock game");
    l.mode = ModeTag();
    l.map = MapDisplay(CurrentMapName());
    l.players = static_cast<int>(ns.peers) + (Cfg().server ? 0 : 1);
    l.maxPlayers = g_set.maxPlayers > 0 ? std::min(g_set.maxPlayers, JoinLimit()) : JoinLimit();
    l.pvp = Cfg().pvp || l.mode == "ffa" || l.mode == "tdm";
    if (l.mode == "ffa" || l.mode == "tdm") PvpModesListingRules(&l.killLimit, &l.timeLimitMin, &l.friendlyFire);
    if (l.mode != "tdm") l.friendlyFire = false;
    l.transport = ns.transport.rfind("steam", 0) == 0 ? "steam" : "enet";
    if (l.transport == "steam") l.steamHost = steamnet::LocalSteamId();
    else l.port = Cfg().port;
    l.instance = g_instance;
    l.password = !Cfg().joinPassword.empty();
    return l;
}

void SaveListing(sl::Visibility v) {
    WritePrivateProfileStringW(L"Browser", L"Listing", Wide(sl::VisibilityName(v)).c_str(), ConfigPath().c_str());
}

void BrowserFrame(float) {
    PERF_SCOPE("browser");
    const DWORD now = GetTickCount();
    static DWORD lastListing = 0;
    static bool wasHosting = false;
    static sl::Visibility lastVis = sl::Visibility::Off;
    sl::Visibility vis;
    bool refresh;
    {
        std::lock_guard<std::mutex> l(g_mu);
        vis = g_vis;
        refresh = g_refreshWanted;
        g_refreshWanted = false;
    }
    const NetStatus ns = GetNetStatus();
    const bool hosting = ns.mode == "host";
    if (hosting && (now - lastListing >= 2000 || vis != lastVis || !wasHosting)) {
        lastListing = now;
        const sl::Listing listing = BuildListing(ns);
        for (auto& b : g_backends) b->Register(listing, vis);
        char line[160];
        snprintf(line, sizeof(line), "%s (%s, %s, %d/%d)", listing.name.c_str(), sl::ModeDisplay(listing.mode),
                 listing.map.c_str(), listing.players, listing.maxPlayers);
        std::lock_guard<std::mutex> l(g_mu);
        if (g_listedAs != line) {
            if (vis != sl::Visibility::Off) Log("serverlist: listing (%s): %s", sl::VisibilityName(vis), line);
            g_listedAs = line;
        }
    } else if (!hosting && wasHosting) {
        for (auto& b : g_backends) b->Unregister();
        std::lock_guard<std::mutex> l(g_mu);
        g_listedAs.clear();
    }
    if (vis != lastVis && wasHosting == hosting) Log("serverlist: listing set to %s", sl::VisibilityName(vis));
    wasHosting = hosting;
    lastVis = vis;
    if (refresh) {
        sl::Query q;
        q.game = kGameTag;
        q.proto = kProtocolVersion;
        for (auto& b : g_backends)
            if (b->Available(nullptr)) b->StartQuery(q);
        std::lock_guard<std::mutex> l(g_mu);
        g_rows.clear();
        g_lastQuery = now;
    }
    for (auto& b : g_backends) b->Tick(now);
    // Snapshot for the menu (a few times a second is plenty).
    static DWORD lastSnap = 0;
    if (now - lastSnap < 250 && !refresh) return;
    lastSnap = now;
    std::vector<sl::ServerEntry> rows;
    std::vector<std::pair<std::string, std::string>> status;
    bool running = false;
    for (auto& b : g_backends) {
        sl::MergeEntries(rows, b->Results());
        running |= b->QueryRunning();
        status.emplace_back(b->Name(), b->StatusText());
    }
    std::lock_guard<std::mutex> l(g_mu);
    g_rows.swap(rows);
    g_status.swap(status);
    g_queryRunning = running;
}

std::string RandomInstance() {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    uint64_t x = static_cast<uint64_t>(c.QuadPart) ^ (static_cast<uint64_t>(GetCurrentProcessId()) << 32) ^ GetTickCount64();
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    char b[20];
    snprintf(b, sizeof(b), "%016llx", static_cast<unsigned long long>(x));
    return b;
}

bool SteamReady() { return steamnet::Ready(); }

// ---- render thread state ----
sl::Filter g_filter;
int g_modeFilter = 0;  // 0 any, 1 coop, 2 ffa, 3 tdm, 4 horde
char g_search[48] = {};
bool g_autoRefreshed = false;
}  // namespace

void StartBrowser() {
    sl::Visibility v = sl::Visibility::Friends;
    const std::string vis = Ini(L"Listing", L"friends");
    if (!sl::ParseVisibility(vis, v)) {
        Log("serverlist: [Browser] Listing='%s' not understood; using friends", vis.c_str());
        v = sl::Visibility::Friends;
    }
    g_set.listing = v;
    g_set.serverName = sl::CleanText(Ini(L"ServerName", L""), sl::kMaxNameChars);
    g_set.maxPlayers = std::clamp(atoi(Ini(L"MaxPlayers", L"0").c_str()), 0, sl::kMaxPlayersCap);
    g_set.lan = Ini(L"Lan", L"1") != "0";
    g_set.lanPort = atoi(Ini(L"LanPort", L"27969").c_str());
    if (g_set.lanPort <= 0 || g_set.lanPort > 65535) g_set.lanPort = 27969;
    g_set.masterUrl = Ini(L"MasterUrl", L"");
    g_set.region = sl::CleanText(Ini(L"Region", L""), 16);
    {
        std::lock_guard<std::mutex> l(g_mu);
        g_vis = v;
    }
    LoadForbidden();
    g_instance = RandomInstance();
    g_backends.push_back(sl::MakeSteamLobbyBackend(&SteamReady));
    if (g_set.lan) g_backends.push_back(sl::MakeLanBackend(g_set.lanPort, Cfg().bindAddress));
    std::string master = "off (no MasterUrl)";
    if (!g_set.masterUrl.empty()) {
        if (sl::MasterUrlValid(g_set.masterUrl)) {
            g_backends.push_back(sl::MakeMasterBackend(g_set.masterUrl, g_set.region,
                                                       std::string("BioShockMultiplayer/") + kModVersion));
            master = "on (https)";
        } else {
            master = "off (MasterUrl must be https://)";
        }
    }
    AddFrameCallback(&BrowserFrame);
    Log("serverlist: ready (listing %s, LAN %s port %d, master %s)", sl::VisibilityName(v), g_set.lan ? "on" : "off",
        g_set.lanPort, master.c_str());
}

bool BrowserCommand(const char* line) {
    if (strncmp(line, "browser", 7) != 0 || (line[7] && line[7] != ' ')) return false;
    const char* a = line[7] ? line + 8 : "status";
    if (strncmp(a, "listing ", 8) == 0) {
        sl::Visibility v;
        if (!sl::ParseVisibility(a + 8, v)) {
            Log("serverlist: !browser listing off|friends|public");
            return true;
        }
        std::lock_guard<std::mutex> l(g_mu);
        g_vis = v;
        return true;
    }
    if (strcmp(a, "refresh") == 0) {
        std::lock_guard<std::mutex> l(g_mu);
        g_refreshWanted = true;
        Log("serverlist: refresh requested");
        return true;
    }
    std::lock_guard<std::mutex> l(g_mu);
    if (strcmp(a, "list") == 0) {
        Log("serverlist: %d row(s)%s", static_cast<int>(g_rows.size()), g_queryRunning ? " (query running)" : "");
        for (const auto& e : g_rows)
            Log("serverlist:   [%s%s] '%s' %s %s %d/%d ping %d v%s proto %d via %s", (e.via.empty() ? e.source : e.via).c_str(),
                e.friendsOnly ? ", friends" : "", e.info.name.c_str(), sl::ModeDisplay(e.info.mode), e.info.map.c_str(),
                e.info.players, e.info.maxPlayers, e.pingMs, e.info.version.c_str(), e.info.proto,
                e.info.transport.c_str());
        return true;
    }
    Log("serverlist: listing %s; listed as '%s'", sl::VisibilityName(g_vis), g_listedAs.c_str());
    for (const auto& s : g_status) Log("serverlist:   %s: %s", s.first.c_str(), s.second.c_str());
    return true;
}

std::vector<sl::ServerEntry> BrowserRowsSnapshot(bool* running) {
    std::lock_guard<std::mutex> l(g_mu);
    if (running) *running = g_queryRunning || g_refreshWanted;
    return g_rows;
}

void BrowserRequestRefresh() {
    std::lock_guard<std::mutex> l(g_mu);
    g_refreshWanted = true;
}

BrowserJoin BrowserJoinFor(const sl::ServerEntry& e) {
    BrowserJoin j;
    j.steam = e.info.transport == "steam";
    j.steamHost = e.info.steamHost;
    j.address = e.address;
    j.port = e.info.port;
    j.pvp = e.info.mode != "coop";
    j.password = e.info.password;
    return j;
}

bool BrowserRow(int i, BrowserJoin* out) {
    std::lock_guard<std::mutex> l(g_mu);
    if (i < 0 || i >= static_cast<int>(g_rows.size()) || !out) return false;
    const sl::ServerEntry& e = g_rows[static_cast<size_t>(i)];
    out->steam = e.info.transport == "steam";
    out->steamHost = e.info.steamHost;
    out->address = e.address;
    out->port = e.info.port;
    out->pvp = e.info.mode != "coop";
    return e.info.proto == kProtocolVersion;
}

std::string BrowserListingRowText() {
    std::lock_guard<std::mutex> l(g_mu);
    switch (g_vis) {
        case sl::Visibility::Public: return "LIST MATCH: PUBLIC";
        case sl::Visibility::Friends: return "LIST MATCH: FRIENDS + LAN";
        default: return "LIST MATCH: OFF";
    }
}

void BrowserCycleListing() {
    sl::Visibility v;
    {
        std::lock_guard<std::mutex> l(g_mu);
        g_vis = g_vis == sl::Visibility::Off ? sl::Visibility::Friends
                : g_vis == sl::Visibility::Friends ? sl::Visibility::Public
                                                    : sl::Visibility::Off;
        v = g_vis;
    }
    SaveListing(v);
}

void DrawListingOptions() {
    sl::Visibility v;
    std::string listed;
    std::vector<std::pair<std::string, std::string>> status;
    {
        std::lock_guard<std::mutex> l(g_mu);
        v = g_vis;
        listed = g_listedAs;
        status = g_status;
    }
    ImGui::Separator();
    ImGui::TextUnformatted("List this match in the server list:");
    int i = static_cast<int>(v);
    ImGui::RadioButton("Off", &i, 0);
    ImGui::SameLine();
    ImGui::RadioButton("Friends + LAN", &i, 1);
    ImGui::SameLine();
    ImGui::RadioButton("Public", &i, 2);
    if (i != static_cast<int>(v)) {
        v = static_cast<sl::Visibility>(i);
        {
            std::lock_guard<std::mutex> l(g_mu);
            g_vis = v;
        }
        SaveListing(v);
    }
    ImGui::TextDisabled(v == sl::Visibility::Off       ? "Nobody sees this match in a server list (direct join still works)."
                        : v == sl::Visibility::Friends ? "Steam friends (friends-only lobby) and players on your LAN see it."
                                                       : "Anyone with the mod sees it (public Steam lobby, LAN, master server).");
    ImGui::TextDisabled("Shown: server name, mode, map, players, version. Never your PC/Windows name or IP.");
    if (!listed.empty() && v != sl::Visibility::Off) ImGui::TextWrapped("Listed as: %s", listed.c_str());
    for (const auto& s : status) ImGui::TextDisabled("  %s: %s", s.first.c_str(), s.second.c_str());
}

bool DrawServerListPage(BrowserJoin* out) {
    std::vector<sl::ServerEntry> rows;
    std::vector<std::pair<std::string, std::string>> status;
    bool running;
    DWORD last;
    {
        std::lock_guard<std::mutex> l(g_mu);
        rows = g_rows;
        status = g_status;
        running = g_queryRunning;
        last = g_lastQuery;
        if (!g_autoRefreshed || (!running && g_lastQuery && GetTickCount() - g_lastQuery > 60000)) {
            g_autoRefreshed = true;
            g_refreshWanted = true;
        }
    }
    const float s = HudScale();
    if (ImGui::Button(running ? "Searching..." : "Refresh")) {
        std::lock_guard<std::mutex> l(g_mu);
        g_refreshWanted = true;
    }
    ImGui::SameLine();
    if (last) ImGui::TextDisabled("updated %lu s ago", (GetTickCount() - last) / 1000);
    const char* modes[] = {"Any mode", "Co-op", "Free-for-all", "Team DM", "Horde"};
    const char* tags[] = {"", "coop", "ffa", "tdm", "horde"};
    ImGui::SetNextItemWidth(140.f * s);
    ImGui::Combo("##mode", &g_modeFilter, modes, 5);
    g_filter.mode = tags[g_modeFilter];
    ImGui::SameLine();
    ImGui::SetNextItemWidth(160.f * s);
    ImGui::InputTextWithHint("##search", "search name/map", g_search, sizeof(g_search));
    g_filter.search = g_search;
    ImGui::Checkbox("Not full", &g_filter.notFull);
    ImGui::SameLine();
    ImGui::Checkbox("Has players", &g_filter.hasPlayers);
    ImGui::SameLine();
    ImGui::Checkbox("Same version", &g_filter.versionMatch);
    ImGui::SameLine();
    ImGui::Checkbox("No password", &g_filter.hidePassword);

    std::vector<sl::ServerEntry> shown;
    for (const auto& e : rows)
        if (sl::PassesFilter(e, g_filter, kProtocolVersion)) shown.push_back(e);
    bool joined = false;
    const ImGuiTableFlags tf = ImGuiTableFlags_Sortable | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                               ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit;
    if (ImGui::BeginTable("##servers", 8, tf, ImVec2(0.f, 260.f * s))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_DefaultSort, 0.f, 0);
        ImGui::TableSetupColumn("Mode", 0, 0.f, 1);
        ImGui::TableSetupColumn("Map", 0, 0.f, 2);
        ImGui::TableSetupColumn("Players", 0, 0.f, 3);
        ImGui::TableSetupColumn("Ping", 0, 0.f, 4);
        ImGui::TableSetupColumn("Ver", 0, 0.f, 5);
        ImGui::TableSetupColumn("Via", 0, 0.f, 6);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_NoSort, 0.f, 7);
        ImGui::TableHeadersRow();
        if (ImGuiTableSortSpecs* ss = ImGui::TableGetSortSpecs()) {
            if (ss->SpecsCount > 0) {
                static const sl::SortKey keys[] = {sl::SortKey::Name, sl::SortKey::Mode, sl::SortKey::Map,
                                                   sl::SortKey::Players, sl::SortKey::Ping, sl::SortKey::Version,
                                                   sl::SortKey::Source, sl::SortKey::Name};
                const ImGuiTableColumnSortSpecs& c = ss->Specs[0];
                sl::SortEntries(shown, keys[std::clamp<int>(static_cast<int>(c.ColumnUserID), 0, 7)],
                                c.SortDirection != ImGuiSortDirection_Descending);
            }
        }
        for (size_t i = 0; i < shown.size(); ++i) {
            const sl::ServerEntry& e = shown[i];
            ImGui::PushID(static_cast<int>(i));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            std::string flags;
            if (e.friendsOnly) flags += " [friends]";
            if (e.info.password) flags += " [password]";
            if (e.info.pvp && e.info.mode == "coop") flags += " [PvP]";
            ImGui::Text("%s%s", e.info.name.c_str(), flags.c_str());
            if (ImGui::IsItemHovered() && (e.info.killLimit || e.info.timeLimitMin))
                ImGui::SetTooltip("Kill limit %d, time limit %d min%s", e.info.killLimit, e.info.timeLimitMin,
                                  e.info.friendlyFire ? ", friendly fire" : "");
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(sl::ModeDisplay(e.info.mode));
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(e.info.map.c_str());
            ImGui::TableNextColumn();
            if (e.info.maxPlayers > 0) ImGui::Text("%d/%d", e.info.players, e.info.maxPlayers);
            else ImGui::Text("%d", e.info.players);
            ImGui::TableNextColumn();
            if (e.pingMs >= 0) ImGui::Text("%d%s%s", e.pingMs, e.region.empty() ? "" : " ", e.region.c_str());
            else ImGui::TextDisabled("%s", e.region.empty() ? "-" : e.region.c_str());
            ImGui::TableNextColumn();
            const bool match = e.info.proto == kProtocolVersion;
            if (match) ImGui::TextUnformatted(e.info.version.c_str());
            else ImGui::TextDisabled("%s!", e.info.version.c_str());
            if (!match && ImGui::IsItemHovered())
                ImGui::SetTooltip("Different mod version (protocol %d, ours %d): cannot join", e.info.proto, kProtocolVersion);
            ImGui::TableNextColumn();
            {
                std::string via;
                const std::string all = e.via.empty() ? e.source : e.via;
                for (const char* src : {"lan", "steam", "master"})
                    if (("+" + all + "+").find(std::string("+") + src + "+") != std::string::npos)
                        via += (via.empty() ? "" : "+") + std::string(src[0] == 'l' ? "LAN" : src[0] == 's' ? "Steam" : "Internet");
                ImGui::TextUnformatted(via.c_str());
            }
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(!match);
            if (ImGui::SmallButton("Join") && out) {
                out->steam = e.info.transport == "steam";
                out->steamHost = e.info.steamHost;
                out->address = e.address;
                out->port = e.info.port;
                out->pvp = e.info.mode != "coop";
                out->password = e.info.password;
                joined = true;
                Log("serverlist: join picked: '%s' via %s (%s)", e.info.name.c_str(), e.source.c_str(),
                    out->steam ? "steam relay" : "direct");
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (shown.empty())
        ImGui::TextDisabled(running ? "Searching..." : rows.empty() ? "No games found." : "No games match the filters (%d hidden).",
                            static_cast<int>(rows.size()));
    else if (shown.size() < rows.size())
        ImGui::TextDisabled("%d of %d games shown (filters).", static_cast<int>(shown.size()), static_cast<int>(rows.size()));
    for (const auto& st : status) ImGui::TextDisabled("%s: %s", st.first.c_str(), st.second.c_str());
    return joined;
}
}  // namespace coop
