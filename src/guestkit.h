#pragma once
// A guest's player state when it has no own state of this level (user decision 2026-12-27, "story kit + own progress"):
// a first join, or a guest dead when a travel began. Text in the LoadoutSerialize format (loadout.cpp).
//  - Story kit, from the host's state: the weapons (no upgrades: Power to the People is the picker's), their ammo and
//    the story / quest items, health and EVE, and the plasmids the story itself hands out up to the host's level
//    (StoryKitPlasmids, from the level scripts that grant them, not from the host's inventory).
//  - Own progress, from this guest's last state with this host (saved per host and profile): tonics, other plasmids,
//    plasmid/tonic slots, weapon upgrades, money, ADAM and consumables. Nothing saved: those start at 0 / empty.
// Pure text code (no game calls): the offline tests run it.
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace coop {
// The plasmid classes the campaign's story hands out by `map`: each one granted by a level script on an earlier
// level, and those of `map` itself once the host has passed that grant (`hostAvailable`: the host's plasmid/tonic
// names, base#number or base). An unknown map (menu, arena) gives the ones the host has.
std::vector<std::string> StoryKitPlasmids(const std::string& map, const std::vector<std::string>& hostAvailable);
// The story pickups of `map` (plasmid class, pickup Label): once one is gone (taken by any player), every player gets
// that plasmid (its story script may react only to the equip, which a player who has it already never sends).
std::vector<std::pair<std::string, std::string>> StoryKitPickups(const std::string& map);
// True for a plasmid class (or its Two/Three upgrade) in the story kit table, on any level.
bool IsStoryKitPlasmid(const std::string& cls);
// `itemIsOwn(class)`: true for a consumable (own progress), false for ammo and story / quest items (kit).
std::string ComposeGuestState(const std::string& hostText, const std::string& ownText, const std::string& map,
                              const std::function<bool(const std::string&)>& itemIsOwn, std::string& report);
// Name-based fallback for itemIsOwn (the game copy checks the class hierarchy first).
bool GuestItemLooksConsumable(const std::string& cls);
}  // namespace coop
