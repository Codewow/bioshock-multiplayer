#pragma once
#include <cstdint>
#include <string>

namespace coop {
// RemoteUse (2026-12-25): a client used a host-authoritative actor (Fontaine in his chair...); only the host runs it,
// as if that player had used it (world.cpp RunRemoteUse). Other clients ignore it.
enum class WorldEventKind : uint8_t { Used = 1, PickedUp = 2, Hacked = 3, HackFailed = 4, RemoteUse = 5, HostState = 6 };
// HostState (2026-12-25): host-only actor state a replica lacks, "chair|<host path>|<0/1>" (Fontaine's bInChair).

// Game thread, every frame: installs the use hook once a player exists and applies queued events
// from other players.
void UpdateWorld();
// Network thread: an event from another player (applied on the next UpdateWorld).
void QueueRemoteWorldEvent(WorldEventKind kind, const std::string& path, uint8_t fromPlayer);
// Game thread. True if a local use of obj is replayed on the other copies (world event "used"), so
// the scripts it starts there run from that replay (story.cpp does not forward them again).
bool WorldReplaysUse(void* obj);
// Implemented in net.cpp: sends a local event to the other players (reliable; host relays).
void SendWorldEvent(WorldEventKind kind, const std::string& path);
// Game thread. True if obj was hacked on any copy during this run (local hack or a remote one applied here).
bool WorldHackedSeen(void* obj);
// Game thread, clients: true while the host's word on Fontaine's chair is fresh (then his replica's bInChair is the host's).
bool WorldHostChairKnown();
}  // namespace coop
