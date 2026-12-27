#pragma once
// Server list backends (serverlist.h ListingBackend). Game-agnostic: they only need Winsock, WinHTTP
// and the game's own steam_api.dll (looked up by export name; nothing is patched or replaced).
//
//   Steam lobbies  ISteamMatchmaking (SteamMatchmaking_v009, flat API). Host: a friends-only or public
//                  lobby whose lobby data is the listing. Clients: RequestLobbyList (public lobbies of
//                  the game tag) + friends' lobbies (GetFriendGamePlayed). Join = the host's SteamID
//                  from the lobby data, through the mod's Steam relay transport. Ping = Steam's relay
//                  ping estimate between the two players (SteamNetworkPingLocation strings).
//   LAN            UDP broadcast query/reply on the local subnet (+ 127.0.0.1 for copies on one PC).
//   Master         HTTPS JSON protocol v1 (docs/server-list.md). No URL = never constructed, no requests.
// All of them: methods from one thread (the game thread), never blocking.
#include <memory>
#include <string>

#include "serverlist.h"

namespace coop {
namespace serverlist {
// steamReady: true once the game has initialised Steam (the mod's steamnet::Ready()).
std::unique_ptr<ListingBackend> MakeSteamLobbyBackend(bool (*steamReady)());
// port: UDP discovery port; bindAddress: the host side listens there ("0.0.0.0" or "127.0.0.1").
std::unique_ptr<ListingBackend> MakeLanBackend(int port, const std::string& bindAddress);
// baseUrl must pass MasterUrlValid (https). region: optional label sent with register.
// userAgent: generic client name (no personal data).
std::unique_ptr<ListingBackend> MakeMasterBackend(const std::string& baseUrl, const std::string& region,
                                                  const std::string& userAgent);
}  // namespace serverlist
}  // namespace coop
