#pragma once
// Who may send which module message, per-peer receive budgets and peer text cleaning (security, 2026-12-27).
// Pure code (no engine, no network): unit-tested in tests/coop_tests.cpp.
//
// The host relays client messages (net.cpp). Without a policy a guest could send a host-only message (a travel order,
// a save, a story replay, a loadout snapshot) to kToAll and every other guest would run it as if the host had sent it.
#include <cstddef>
#include <cstdint>
#include <string>

namespace coop {
enum class MsgOrigin : uint8_t {
    Any,           // any player to any player (world events, combat, PvP claims checked by their handlers)
    HostOnly,      // only player 0 sends it; the host never relays one that a client sent
    ClientToHost,  // clients send it to the host only; the host never relays it
};
MsgOrigin MsgOriginOf(uint8_t type);

// Largest packet either side accepts (the biggest real one is a module message: 3 + 1000 bytes).
constexpr size_t kMaxWirePacket = 4096;
constexpr size_t kMaxModuleWirePayload = 1000;

// Host: what to do with a module message a client sent ([type][from][to][payload]).
enum class RelayAction : uint8_t { Drop, HostOnly, Relay };
RelayAction HostRouteClientMsg(uint8_t type, uint8_t to, size_t len);
// Client: a module message that came from the host connection, with the sender id the host stamped into it.
bool ClientAcceptMsg(uint8_t type, uint8_t from, size_t len);

// Per-peer receive budget on the host (one-second window). Cheap: two compares and two adds per packet.
struct PeerBudget {
    uint32_t windowStart = 0, msgs = 0, bytes = 0;
    uint32_t dropped = 0;  // in this window
    uint32_t badWindows = 0;  // windows in a row over the hard limit
};
constexpr uint32_t kBudgetMsgs = 600, kBudgetBytes = 384u << 10;  // per second; normal play is < 150 msgs/s
constexpr uint32_t kHardMsgs = 2400, kHardBytes = 1536u << 10;   // over this for kHardWindows windows: disconnect
constexpr uint32_t kHardWindows = 3;
enum class BudgetVerdict : uint8_t { Ok, Drop, Kick };
BudgetVerdict ChargeBudget(PeerBudget& b, uint32_t nowMs, size_t len);

// Peer-supplied text for display and logs: control characters (C0, DEL, C1, U+2028/2029, bidi overrides) become
// spaces, runs of spaces collapse, cut at maxBytes on a UTF-8 boundary. Never empty unless the input is.
std::string CleanPeerText(const std::string& s, size_t maxBytes);
// A player name from the wire (HelloMsg/StateMsg name[24]): CleanPeerText, then `<>&` removed (menu markup).
std::string CleanPlayerName(const char* name, size_t n);
}  // namespace coop
