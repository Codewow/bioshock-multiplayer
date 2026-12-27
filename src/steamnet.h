#pragma once
// Steam networking for co-op: Steam Datagram Relay connections (ISteamNetworkingSockets, P2P by
// SteamID, no port forwarding), rich presence so friends can "Join Game" from the Steam friends
// list, and the in-game join request. Uses ONLY the game's own, already initialised Steam client
// through the flat C API of the game's steam_api.dll (looked up with GetProcAddress at runtime).
// Never calls SteamAPI_Init/Shutdown; never touches the AppID.
//
// Threads: Frame() runs on the game thread (lazy init, callback registration, rich presence,
// friends list). The transport functions (Listen/Connect/Poll/Send/...) are called by ONE thread at
// a time: the net thread (net.cpp), or the !steamnet selftest thread while networking is off.
// Everything else is safe from any thread.
#include <cstdint>
#include <string>
#include <vector>

namespace coop {
namespace steamnet {
// ---- game thread ----
// Registers the per-frame callback (call once at startup).
void Start();
// Debug commands from coop_cmd.txt: "!steamnet status|selftest|p2pself|friends|presence". Returns
// true if the line was a steamnet command.
bool HandleCommand(const char* line);
// Opens the Steam overlay's friends page (to invite friends). Queued; done on the game thread.
void OpenInviteOverlay();

// ---- any thread ----
bool Ready();                 // exports + interfaces found and Steam initialised by the game
std::string StatusText();     // one line for the menu: "Steam: ready, relay network: current" / reason
uint64_t LocalSteamId();      // 0 when unknown
std::string SteamIdString(uint64_t id);
// A 64-bit SteamID typed by a user (decimal, 17 digits) -> id; false if it is not an individual
// account id.
bool ParseSteamId(const char* s, uint64_t& id);
// Rich presence "connect" value: "-coopjoinsteam=<id>". Steam appends it to the game's command line
// when a friend starts the game from "Join Game" (config.cpp parses it there).
std::string ConnectStringFor(uint64_t hostId);
bool ParseConnectString(const char* s, uint64_t& hostId);
// Join requests from Steam (friends list "Join Game" / accepted invite while the game runs).
bool TakeJoinRequest(uint64_t& hostId);
// What rich presence advertises: the host friends should join (0 = nothing), players in session.
// The net thread sets it.
void SetAdvertisedHost(uint64_t hostId, bool hosting, uint32_t players);

struct FriendHost {
    uint64_t hostId = 0;  // SteamID to connect to (from the friend's "connect" rich presence)
    std::string name;     // friend's persona name
    std::string status;   // friend's "status" rich presence
};
// Friends in this game whose rich presence says they host (or play in) a co-op session. Cached;
// refreshed by Frame() for a few seconds after each call.
std::vector<FriendHost> FriendsHosting();

// ---- transport (one thread at a time, see above) ----
using Conn = uint32_t;  // HSteamNetConnection, 0 = none
struct Event {
    enum Kind { Connected, Received, Disconnected } kind = Received;
    Conn conn = 0;
    std::vector<uint8_t> data;
};
// Waits until Ready() (the game thread initialises it), at most timeoutMs or until *stop != 0.
bool WaitReady(const volatile long* stop, uint32_t timeoutMs, std::string& why);
// Host: P2P listen socket on virtual port 0, accepting up to maxPeers connections.
// friendsOnly: only the host's Steam friends are accepted ([Net] FriendsOnly=1).
bool Listen(int maxPeers, std::string& err, bool friendsOnly = false);
// Client: connect to hostId through the relay network. Returns 0 on failure.
Conn Connect(uint64_t hostId, std::string& err);
// Appends connection events and received messages (in that order). Connected comes before the first
// Received of a connection; Disconnected is the last event of a connection (its handle is freed).
void Poll(std::vector<Event>& out);
bool Send(Conn c, const void* data, size_t len, bool reliable);
bool IsConnected(Conn c);
uint32_t PingMs(Conn c);
// Closes one connection (linger = flush pending reliable messages first). No Disconnected event.
void Close(Conn c, bool linger);
// Closes every connection, the listen socket and the poll group.
void Shutdown();
}  // namespace steamnet
}  // namespace coop
