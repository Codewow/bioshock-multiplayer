#pragma once
// Player limits per mode (2026-12-27: FFA/TDM up to 16 players) and the small layout helpers that depend on the
// player count. Pure code (no engine, no network): unit-tested in tests/coop_tests.cpp.
//
// Settings (coop.ini):
//   [PvP]  MaxPlayers=16       FFA and TDM (2-16, host included unless it is a server copy)
//   [PvP]  HordeMaxPlayers=8   Horde (2-8; enemy counts and the shop were tuned for up to 8)
//   [Coop] MaxPlayers=4        campaign co-op (2-8; 8 only for stress tests)
// The host enforces the limit of the mode it is in when a player joins (net.cpp, Hello): a joiner over it gets
// "server full (N/N players)". A lower limit later (a TDM match back to co-op) never kicks anyone; it only stops
// new joins until enough players leave.
#include <cstdint>
#include <string>

namespace coop {
constexpr int kMaxPvpPlayers = 16;    // FFA/TDM hard cap
constexpr int kMaxHordePlayers = 8;   // Horde hard cap
constexpr int kMaxCoopPlayers = 8;    // co-op hard cap (default 4)
constexpr int kDefaultPvpPlayers = 16, kDefaultHordePlayers = 8, kDefaultCoopPlayers = 4;
constexpr int kMaxSessionPlayers = 16;  // any mode: what the wire, the id range and the tables are sized for
constexpr int kSpareConnSlots = 4;      // transport slots over the cap, so a joiner of a full game hears "full"
constexpr int kTransportSlots = kMaxSessionPlayers + kSpareConnSlots;

enum class SessionKind : uint8_t { Coop = 0, Ffa = 1, Tdm = 2, Horde = 3 };

struct PlayerLimits {
    int coop = kDefaultCoopPlayers;
    int pvp = kDefaultPvpPlayers;
    int horde = kDefaultHordePlayers;
};
// Clamps ini values into range (0 or garbage = the default).
PlayerLimits MakePlayerLimits(int coop, int pvp, int horde);
int PlayerLimitFor(SessionKind k, const PlayerLimits& l);
// Players in the session: the guests, plus the host unless it is a server copy (no body, not a player).
inline int SessionPlayers(int guests, bool hostIsPlayer) { return guests + (hostIsPlayer ? 1 : 0); }
// May one more guest join?
inline bool JoinAllowed(int guests, bool hostIsPlayer, int limit) { return SessionPlayers(guests, hostIsPlayer) < limit; }

// FFA/TDM bots: how many of `wanted` fit with `humans` players under `limit` participants (never negative).
int BotsAllowed(int wanted, int humans, int limit);

// Scoreboard: rows split into columns of at most maxRowsPerColumn (1 column up to that, then 2, ...).
struct BoardLayout {
    int columns = 1;
    int rowsPerColumn = 0;
};
BoardLayout ScoreboardLayout(int rows, int maxRowsPerColumn);

// "1st", "2nd", "3rd", "4th", ... "11th", "12th", "13th", "21st", "22nd" (any place >= 1; "-" otherwise).
std::string OrdinalText(int place);

// Spawn spacing: the k-th player sent to the same point (k = 0: the point itself) stands on rings around it
// (6 at 100 uu, 12 at 200 uu, ...), so many players starting together never stand inside each other.
void SpawnRingOffset(int k, float* dx, float* dy);
}  // namespace coop
