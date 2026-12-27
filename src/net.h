#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "config.h"
#include "engine.h"

namespace coop {
// Wire protocol version; bump on any message layout change.
constexpr uint16_t kProtocolVersion = 3;  // 3 (2026-12-27): host -> client state batches (statebatch.h), up to 16 players

struct PlayerState {
    uint8_t id = 0;  // 0 = host, 1.. = clients (assigned by host)
    std::string name;
    std::string map;
    FVector location{};
    FRotator rotation{};
    uint8_t physics = 0;
    FVector velocity{};  // uu/s
    uint8_t flags = 0;   // kPlayerCrouched, ...
    uint32_t ageMs = 0;  // time since last update (filled when reading)
};

constexpr uint8_t kPlayerCrouched = 1;
constexpr uint8_t kPlayerDead = 2;  // health <= 0 (dying / waiting for a Vita-Chamber)

struct NetStatus {
    std::string mode;     // "off", "host", "join"
    std::string state;    // human-readable: "listening on 27960", "connected", ...
    uint8_t localId = 0;
    uint32_t pingMs = 0;  // client: RTT to host
    uint32_t peers = 0;
    uint64_t packetsIn = 0, packetsOut = 0;
    std::string name;     // local player name in use (safe to read from any thread)
    std::string transport;  // "enet", "steam", or "enet (Steam unavailable: why)"
};

// Starts the network thread according to Cfg(). No-op when net mode is off.
void StartNet();

// Runtime control (multiplayer menu). GAME THREAD only. StopNet() signals the net thread, waits
// (<= 3 s) for it to disconnect peers and free ENet, then clears remote players and queued
// messages; Cfg().netMode becomes Off. Returns false if the thread did not stop (then nothing
// new is started). StartNetRuntime() stops any session, applies mode/address/port/name to the
// live config (empty address/name or port<=0 keep the current value) and starts a new one.
// Modules that cached the mode at startup will not notice a change: switch on the main menu.
bool StopNet();
bool StartNetRuntime(NetMode mode, const std::string& address, int port, const std::string& name);
// Same, also choosing the transport. Steam: clients connect to steamHost (64-bit SteamID; 0 keeps
// the current one); address/port are kept for ENet. If Steam networking is unavailable the net
// thread falls back to ENet and says so in NetStatus::transport.
// The join password the next StartNetRuntimeTransport applies ([Net] Password; set from the menu).
void SetNextNetPassword(const std::string& password);
bool StartNetRuntimeTransport(NetMode mode, NetTransport transport, uint64_t steamHost, const std::string& address,
                              int port, const std::string& name);

// Game thread: publish the local player's latest state (sent at 20 Hz by the net thread).
void PublishLocalState(const PlayerState& s);

// Any thread: remote players as of ~kInterpDelayMs ago, interpolated between received updates
// (extrapolated briefly from velocity if updates are late), plus status.
constexpr uint32_t kInterpDelayMs = 100;
std::vector<PlayerState> RemotePlayers();
NetStatus GetNetStatus();

// ---- Module messages (for milestone modules: doors, AI, combat, session...) ----
// Each module owns a range of message type ids (see the table below) and registers handlers at
// startup. Handlers run on the GAME thread, from PumpNetMessages() (called once per frame by the
// session), so they may touch engine memory.
//   16-31 world (doors, containers, corpses)   32-47 AI/damage (M5)
//   48-63 combat (weapons/plasmids, M6)        64-79 session (save/travel/respawn, M7)
//   80-95 PvP (M8)                             96-111 misc/tools (menu)
//   112-127 enemy replication (M9, rep.cpp: host-run enemies mirrored on clients)
//   128-143 difficulty scaling (scaling.cpp; 128 = host parameters + player count)
//   144-159 bots (reserved)
//   160-175 story sync (story.cpp: 160 trigger forward, 161 script forward, 162 script replay,
//           163 policy, 164 host note)
//   176-177 Little Sisters (sisters.cpp: 176 choice lock, 177 choice done + ADAM)
constexpr uint8_t kModuleMsgFirst = 16;
constexpr uint8_t kToAll = 255;   // every other player
constexpr uint8_t kToHost = 0;    // player 0 is always the host
using MsgHandler = void (*)(uint8_t fromPlayer, const uint8_t* payload, size_t len);
void RegisterMsgHandler(uint8_t type, MsgHandler handler);
// Host: a client-to-client message of this type that the host relays also goes to the host's own handler (with
// the sender's id), so the host keeps its own record (PvP hits, for kill credit).
void ObserveRelayedMsg(uint8_t type);
void MarkMsgTravelFragile(uint8_t type);  // dropped during the travel freeze (see TravelFrozen)
// Any thread. Sends payload (<= 1000 bytes) to `to` (kToAll, kToHost or a player id). The host
// relays client-to-client messages. Never delivered back to the sender.
void SendMsg(uint8_t type, const void* payload, size_t len, uint8_t to = kToAll, bool reliable = true);
// Game thread, once per frame: runs handlers for received module messages.
void PumpNetMessages();
// Host: players allowed in the session for the current mode (player_cap.h; pvpmodes sets it every frame). A joiner
// over it is rejected with "server full (N/N players)". Any thread.
void SetJoinLimit(int players);
int JoinLimit();
bool IsHost();          // true when hosting (or when net is off: the local game is authoritative)
bool IsNetActive();     // hosting, or connected to a host
uint8_t LocalPlayerId();
}  // namespace coop
