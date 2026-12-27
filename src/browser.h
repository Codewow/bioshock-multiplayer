#pragma once
// In-game server list (BioShock 1 glue around the game-agnostic serverlist core and backends).
//
// Host side: while this copy hosts, its match is listed at the chosen visibility ([Browser] Listing):
//   off      nothing is listed anywhere
//   friends  (default) a friends-only Steam lobby (Steam-hosted games) + answers LAN discovery
//   public   a public Steam lobby + LAN + the master server when [Browser] MasterUrl is set (https)
// Client side: the "Server list" page of the F10 menu queries every available backend, merges the
// rows, filters/sorts them and joins through the normal join path (Steam relay by SteamID, or
// direct ENet address:port from LAN/master).
// Settings: coop.ini [Browser] Listing, ServerName, MaxPlayers, Lan, LanPort, MasterUrl, Region.
// Protocol + privacy notes: docs/server-list.md.
#include <cstdint>
#include <string>
#include <vector>

#include "serverlist.h"

namespace coop {
// Game thread (StartSession): reads [Browser], creates the backends, registers the frame callback.
void StartBrowser();
// "!browser status|refresh|list|listing off|friends|public" (testing aid). False if not ours.
bool BrowserCommand(const char* line);

struct BrowserJoin {
    bool steam = false;
    uint64_t steamHost = 0;   // steam join
    std::string address;      // direct join
    int port = 0;
    bool pvp = false;         // FFA/TDM/Horde listing (for the menu's recent lists)
    bool password = false;    // the host asks for a join password (the menu asks for it first)
};
// ---- render thread (inside the multiplayer menu window) ----
// The Server list page. True when the player pressed Join on a row (out filled).
bool DrawServerListPage(BrowserJoin* out);
// Host page block: "List this match: Off / Friends / Public" + backend states.
void DrawListingOptions();
// ---- any thread ----
// Snapshot of the merged rows of the last query (unfiltered); *running = a query is still under way.
std::vector<serverlist::ServerEntry> BrowserRowsSnapshot(bool* running);
void BrowserRequestRefresh();
BrowserJoin BrowserJoinFor(const serverlist::ServerEntry& e);
// Row i of the last query (unfiltered, in arrival order) as join data. False if there is no such row.
bool BrowserRow(int i, BrowserJoin* out);
std::string BrowserListingRowText();  // "LIST MATCH: FRIENDS + LAN" (native host page)
void BrowserCycleListing();           // off -> friends -> public -> off (saved to coop.ini)
}  // namespace coop
