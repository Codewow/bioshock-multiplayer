#pragma once

namespace coop {
// M6 combat: weapon fire / plasmid casts shown on the shooter's puppet, and damage that a player
// deals to enemies replayed on every other copy (messages 48-63). See re/m6_combat.md.
// Registers the message handlers and a per-frame callback. Call once at startup.
void StartCombat();
// "!combat ..." debug commands (the line without the leading '!').
void CombatCommand(const char* line);
// Kill an AI pawn through the engine's own TakeDamage (death anim / ragdoll). Clears
// bDoNotTakeAnyDamage first. Returns true if it is dead afterwards.
// directOnKilled: skip native TakeDamage and run OnKilled (remote players' bodies: TakeDamage faults on them).
bool CombatKillPawn(void* victim, const char* stimuliSet, bool directOnKilled = false);
// This copy applied damage from `player` to `enemy` in the last `withinMs` (a remote player's damage message).
bool CombatDamagedRecently(void* enemy, unsigned char player, unsigned withinMs);
// A DamageStimuliSet by name (TKFragGrenadeStimuliSet, ...); pawn: any pawn for the PvP template fallback.
void* CombatStimuliSet(const char* name, void* pawn);
// Extra body yaw (65536 = 360) while a player's body holds its aim pose: the aim sheets are authored in a
// sideways stance, so the body turns by this much for the gun to point where the player looks. 0 otherwise.
int CombatAimYawOffset(unsigned char playerId);
// 2026-12-24 (Telekinesis parity): a hit seen by ai.cpp's native AShockPawn::TakeDamage detour on an enemy. Hits that
// never pass ProcessEvent (a thrown object's TakeCollisionDamage, projectiles) were not sent; this records them like
// the script hook does (once per victim per frame; a hit the script hook already recorded is not counted twice).
// Names are FName index/number pairs.
void CombatNativeHit(void* victim, void* stimuli, float crit, void* damager, const void* hitLoc, const void* hitNormal,
                     const void* impulse, int effectIdx, int effectNum, float atten, int hiIdx, int hiNum, int loIdx, int loNum,
                     int melee);
}  // namespace coop
