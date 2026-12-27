#pragma once
#include <string>
#include <vector>
#include "net.h"

namespace coop {
// Game thread, once per frame: keeps one in-world body ("puppet") per remote player that is in the
// same map, spawning, moving and removing them as needed.
void UpdatePuppets(const std::vector<PlayerState>& remotes, const std::string& localMap, float dt);
// Forget all puppets without touching them (the level that owned them is gone).
void ForgetPuppets();
// Destroys every body so a save does not contain them (they respawn on the next frame).
void ForgetPuppetClassCaches();  // at every level change: cached UClass pointers may be reused
void DespawnPuppetsForSave(unsigned holdMs = 0);  // holdMs: no bodies spawn for this long
size_t PuppetCount();
// Live puppet pawns in the current level (for world sync: doors open for remote players).
std::vector<void*> PuppetActors();
// Testing aid: when disabled, all puppets are removed and none are spawned.
void SetPuppetsEnabled(bool on);
// (player id, pawn) of every puppet body currently in the world (ai.cpp marks them as targets).
std::vector<std::pair<uint8_t, void*>> PuppetBodies();

// Weapon family a remote player holds (set by the combat module); the puppet body follows it when
// a matching Splicer class is loaded in the level (pistol -> Pistol splicer, rifle-type -> SMG
// splicer, melee -> MeleeThug).
enum PuppetWeaponKind : int {
    kPuppetWeaponNone = 0,
    kPuppetWeaponPistol = 1,
    kPuppetWeaponRifle = 2,  // machine gun, shotgun, chemical thrower, crossbow, grenade launcher
    kPuppetWeaponMelee = 3,  // wrench
    kPuppetWeaponCamera = 4,
};
void SetPuppetWeaponKind(uint8_t playerId, int kind);
// Exact weapon class a remote player holds ("Shotgun", "Crossbow"... from combat message 48). The
// body's held weapon shows that weapon's model (AI static mesh if one exists, else the player
// weapon mesh); the research camera hides it.
void SetPuppetWeaponClass(uint8_t playerId, const std::string& cls);
// "!pvpweapon ..." debug command (on|off, <player> <Class>, offset/rot/scale of skeletal models).
bool PuppetWeaponCommand(const char* line);
// Game thread. The puppet pawn of a remote player, or nullptr.
void* PuppetActor(uint8_t playerId);
// Game thread. The player id whose puppet this actor is, or -1.
int PuppetOwnerOf(const void* actor);
// Never show a body for player `id` (e.g. a server copy's own pawn); removes an existing one.
void SetPuppetSkipped(uint8_t id, bool skip);
}  // namespace coop
