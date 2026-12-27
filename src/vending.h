#pragma once
// Vending for the autopilot (testing aid): the bots buy ammo for the guns they carry, EVE hypos and
// first-aid kits at Circus of Values / El Ammo Bandito machines with their own money.
//
// Purchase path (re: BioshockHD.exe, see vending.cpp): the vending Flash screen sends OnMovieEvent to
// ShockPlayer (native AShockPlayer::execOnMovieEvent 0x1D1A30 -> 0x1E2FE0), which reads the "Slot" field
// and calls CurrentStation->vtable[0x300/4] (AVendingStation purchase, RVA 0x259ED0, thiscall(int
// displayIndex)). That function walks VendingTable.VendingLootSpec the way the screen lists it, and for
// the chosen row: RemoveCredits(cost), gives ItemClass x StackSize to the machine's CurrentPlayer (an
// ItemStack through InventoryManager, a pickup in front of the machine if that fails),
// PlayerStatsManager.PurchasedItem, ++AmountPurchased, then refreshes the screen if it is open.
// We call the same function directly, with CurrentPlayer = our pawn and no screen at all, after writing the
// row's price the way the screen's refresh computes it (that refresh only runs while the screen is open).
#include <functional>
#include <string>

#include "engine.h"

namespace coop {
// Objective role: the vending machine worth a detour now (within 1500 uu, reachable, offers an item
// the pawn needs and can pay for), or nullptr. Logs the level's machines once per map. `why` says what
// is needed. A machine picked for over 45 s without a visit is skipped for 10 minutes.
void* VendingPick(const LocalPlayer& p, std::string& why);
// Objective role with no gun ammo at all: the machine selling ammo for a carried gun with the shortest
// nav path (`pathLen`, -1 = no path), up to `maxLen` uu, any floor. A trip over 300 s skips it 10 min.
void* VendingPickFar(const LocalPlayer& p, std::string& why, const std::function<float(void*)>& pathLen, float maxLen);
// Next to the machine: buy what is needed (ammo for carried guns low, then EVE hypo, then first aid;
// at most 3 items). Returns the number bought. The machine is then skipped for 5 minutes.
int VendingVisit(const LocalPlayer& p, void* machine, const char* how);
// The autopilot gave up walking there: not picked again for `secs`.
void VendingSkip(void* machine, float secs, const char* why);
// "!vend [list|<ItemClass>]": buy at the nearest machine now (test aid). False if not a vend command.
bool VendingCommand(const char* line);
}  // namespace coop
