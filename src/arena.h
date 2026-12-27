#pragma once
// PvP arena support for FFA/TDM (pvpmodes.cpp): while a match is in warmup, countdown or match,
//   - every machine clears its own copy of the level (enemies, turrets, cameras, bots, spawners),
//     unlocks locked doors and blocks scripted story events (Script.onMessage);
//   - every machine records a breadcrumb trail of its player and sends it to the host;
//   - the host picks every spawn (match start, respawn) among reachable points near the trails,
//     as far as possible from the nearest enemy, and tells the player;
//   - deaths respawn there after a short vanilla Vita-Chamber sequence, with spawn protection.
// Messages 85-88 (PvP range 80-95). Settings: coop.ini [PvP] Arena*/Spawn*/Respawn*. Design notes:
// header of arena.cpp.
#include <cstddef>
#include <cstdint>

namespace coop {
// From StartSession (after StartPvpModes): reads settings, registers handlers and callbacks.
void StartArena();
bool ArenaRemoveEnemy(void* a);      // Destroy, else freeze/hide/park it (logged)
bool ArenaRetired(const void* a);    // parked by ArenaRemoveEnemy / the level clear
// "!arena ..." commands. Returns false if `line` is not one of them.
bool ArenaCommand(const char* line);

// ---- hooks (game thread) --------------------------------------------------------------------------
// Host: the countdown of a match began; picks and sends a spawn point for every present player.
void ArenaAssignMatchSpawns();
// A bot-driven player cannot get anywhere from here (no route): mark the spot bad and ask for another spawn.
bool ArenaHordeDown();  // Horde: the local player is down (spectating) until the wave is cleared
// Co-op (campaign): the local player died on a level with no usable Vita-Chamber and waits as a spectator.
bool ArenaCoopWaiting();
void ArenaReportStuck(const char* why);
// True while the arena handles respawns (pvp.cpp then leaves the Vita-Chamber choice alone).
bool ArenaHandlesRespawn();
// Victim side: the local player is under spawn protection (PvP hits on it are dropped).
bool ArenaLocalProtected();
// Attacker side: player `id` announced spawn protection that has not run out yet.
bool ArenaPlayerProtected(uint8_t id);
// The local player fired, cast a plasmid or hit a player: ends its spawn protection early.
void ArenaNoteLocalAttack(const char* what);
// Host: a spawn point for a match bot (pvpmodes.cpp), chosen like a player's (far from its enemies).
struct FVector;
bool ArenaBotSpawnPoint(uint8_t botId, FVector& at, int32_t& yaw);
// Host (Horde stuck-enemy rescue): up to `max` floor-backed spawn candidates minD..maxD uu from
// `center` (blacklisted spots skipped), the ones out of sight of `center` first (FastTrace from the
// local pawn when traces work; at most 12 traces), each group nearest to the middle of the band first.
// *hidden = how many of the returned points are out of sight. Returns the count.
size_t ArenaPointsAround(const FVector& center, float minD, float maxD, FVector* out, size_t max, size_t* hidden);
}  // namespace coop
