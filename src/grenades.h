#pragma once
// Enemy grenade replication and Telekinesis catch (message 180). See grenades.cpp.
#include <cstdint>
#include <functional>
#include "engine.h"
namespace coop {
void StartGrenades();
// Host: a hit on a player's body from (or right after) one of our enemy grenades, while that player has Telekinesis in
// hand, is held for the late-catch window. True: held (send runs later unless that player's catch of it is granted).
bool GrenadeHoldPuppetHit(uint8_t player, const FVector& victimLoc, std::function<void()> send);
// "!grenades status|on|off". False if not one.
bool GrenadesCommand(const char* line);
bool GrenadeAutoCatchOn();
// Before this copy's own travel: mirrors destroyed, lists cleared, a held catch let go (no stale pointer survives).
void GrenadesDropForTravel();  // test aid on: autocombat leaves the plasmid hand alone
// True if this hit comes from a grenade mirrored here from another copy (or its blast): that copy sends the hit.
bool GrenadeHitIsMirrors(void* victim, void* damager);
// Test trace ("!grenades dmgtrace <name part>|off"): every TakeDamage on a victim whose name holds that text is logged.
bool GrenadeDmgTrace(void* victim);
}  // namespace coop
