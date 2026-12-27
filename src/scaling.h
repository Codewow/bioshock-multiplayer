#pragma once
// Difficulty scaling by the number of connected players (host-controlled).
//   - enemy health (Splicers, Big Daddies, security, bosses; per-category caps; health ratio kept)
//   - damage enemies deal to players (through the DamageAttenuation argument of TakeDamage)
//   - repopulation spawn counts of the level's spawn zones (host only, needs host-run enemies)
//   - loot scale (worldsync SetLootScale) on top of the configured base LootScale
// Settings: coop.ini [Scaling]; the host sends them (and its player count) to every client with
// message 128 (module range 128-143). Design notes: scaling.cpp header.
#include <cstdint>
#include <string>

namespace coop {
// Startup (StartSession): reads [Scaling], registers the message handler and the overlay panel.
void StartScaling();
// Game thread, every frame.
void UpdateScaling(float dt);
// UGameEngine::SaveGame hook, just before the save: scaled pawns back on their base MaxHealth (no
// compounding through save/load).
void ScalingBeforeSave();
// For the perf report: alive hostile count (from the 0.5 s health scan), spawn multiplier, zones
// raised, SpawnHardCapAlive and whether the cap holds the zones at their originals now.
std::string ScalingSpawnSummary();
// "!scale ..." debug commands. Returns false if the line is not a scale command.
bool HandleScalingCommand(const char* line);

// ---- coordination with host-authoritative enemy replication ----------------------------------------
// While enemies run on every machine (src/ai.cpp authority "local", the M5 default), each machine
// scales its own enemy copies and its own incoming enemy damage with the HOST's parameters, so all
// machines agree. Once enemies are host-run and mirrored on clients, only the host may scale (the
// replicated health already carries the multiplier, and forwarded hits are scaled before they are
// sent). The replication module calls SetEnemyReplicationActive(true) when it takes over enemies
// (and false when it stops); that also enables extra spawns on the host.
// Game thread.
void SetEnemyReplicationActive(bool active);
// True unless enemy replication is active: health/damage scaling then also runs on clients.
bool ScalingAppliesLocally();

// ---- hook used by src/ai.cpp's AShockPawn::TakeDamage detour ---------------------------------------
// Factor to multiply DamageAttenuation by for a hit on a PLAYER (the local player, or - on the
// host - a hit about to be forwarded to a remote player). fromEnemy: the damager (or its
// Instigator/Owner) is a hostile ShockAI. fromPlayer: the damager is a player (PvP or own
// explosives; never scaled). Anything else is environmental (scaled only if EnvDamagePerPlayer>0).
// Returns 1 when scaling is off or does not run on this machine.
float PlayerDamageScale(bool fromEnemy, bool fromPlayer);
// Current health multiplier for an enemy pawn's category (1 if not scaled), e.g. for a replica
// that wants to show the same MaxHealth as the host.
float EnemyHealthScale(const void* pawn);
}  // namespace coop
