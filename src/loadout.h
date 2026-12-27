#pragma once
#include <string>
// PvP-mode loadout (pvpmodes.cpp FFA/TDM/Horde): while a round is not idle, every machine gives its
// OWN local player every weapon (fully upgraded, Power to the People), every ammo type at full, EVE
// and a combat plasmid set in unlocked slots. The player's real inventory is snapshotted first and put
// back exactly when the mode turns off / the round goes idle (weapons, upgrades, clips, ammo and items,
// plasmids + slots on all tracks, EVE, money, ADAM). Story saves made meanwhile get the real inventory
// (gamesync.cpp's SaveGame hook calls LoadoutBeforeSave/AfterSave). Design notes: loadout.cpp header.
// Settings: coop.ini [PvP] ModeLoadout and Loadout*. Commands: !loadout give|restore|status|...
namespace coop {
// From StartSession (after StartPvpModes): reads settings, registers the frame callback.
void StartLoadout();
// "!loadout ..." commands. Returns false if `line` is not one of them.
bool LoadoutCommand(const char* line);

// ---- gamesync.cpp's UGameEngine::SaveGame hook (not on joining copies, which never save) ---------------
// Before the save: if the loadout is granted, the real inventory is put back for the save (unless the
// settings say otherwise for this kind of save). After: the loadout is granted again.
void LoadoutBeforeSave(bool syncSave);
void LoadoutAfterSave();
// ShockPlayer.GiveItemClass(n, cls) (autocombat's logged CHEAT ammo top-up).
bool LoadoutGiveItems(void* pawn, void* cls, int n);
// Full restock (ammo for carried guns, clips, health, EVE, hypos); logged CHEAT with `why`.
void LoadoutRestock(void* pawn, const char* why);
// Horde ADAM shop (game thread): give and equip a gene tonic by class name for this match; false + msg on failure.
bool LoadoutBuyTonic(const char* className, std::string& msg);
bool LoadoutTonicEquipped(const char* className);
// Horde plasmids (start list + shop): the family's plasmid on track 1 now ("" none); buy a new one or the next tier.
std::string LoadoutPlasmidOfFamily(const char* family);
bool LoadoutHordeSetPlasmid(const char* className, std::string& msg);
// Save-free travel (gamesync.cpp TravelSync=snapshot): the player's state as text, and applying such a text to the
// local player (weapons, upgrades, clips, ammo and items, plasmids + slots, EVE, money, ADAM, health and maxima).
// True while a PvP mode loadout is granted (the real inventory is in its snapshot).
bool LoadoutGrantedNow();
// The local player has a plasmid/tonic of this family (Two/Three upgrades count) available.
bool LoadoutHasPlasmidFamily(const char* family);
std::string LoadoutSerialize(void* pawn);
bool LoadoutApplySerialized(const std::string& text, std::string& report);
}  // namespace coop
