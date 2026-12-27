#pragma once
// PvP match setup: the host picks a map and a mode (FFA / TDM / Horde) in the multiplayer menu (ImGui
// page "PvP match", native page PVP MATCH) or with "!match <map> <mode>", and the match starts on a
// freshly opened copy of that map, without loading a story save:
//   1. the chosen round settings go to pvpmodes (pvpcfg ...), a running mode is switched off;
//   2. the host opens the map ("open <map>" through the console; [Match] Method=travel uses
//      gamesync's LevelInfo.ServerTravel instead);
//   3. on arrival the mode starts (pvpmodes warmup; arena.cpp clears the level, blocks story scripts,
//      opens doors and picks spawns; loadout.cpp gives every weapon and plasmid);
//   4. once every connected player is on the map (or [Match] WaitSeconds pass) the host starts the
//      round: the usual countdown, then the match.
// Joined players follow through gamesync's normal path: the host's level changed, so they get a sync
// save made on the match map after the host has arrived. Settings: coop.ini [Match]. Notes and the
// in-game test plan: docs/pvp-match-menu.md.
#include <string>
#include <vector>

namespace coop {
// From StartSession: reads [Match], registers the frame callback.
void StartPvpMatch();
// "!match ..." commands. Returns false if `line` is not one of them.
bool PvpMatchCommand(const char* line);
// `pvpcfg health N` (pvpmodes): the match settings take the same value and save it, so the next start keeps it.
void PvpMatchSetHealth(int hp);
// A !match / menu start sequence is under way (it may pass through the main menu map).
bool PvpMatchStarting();
// The mode of that start (1 ffa, 2 tdm, 3 horde; 0 = none): the host's join limit follows it during the travel.
int PvpMatchStartingMode();

// ---- render thread: ImGui page body (inside the multiplayer menu window) ----------------------------
void DrawPvpMatchPage();

// ---- game thread: native PVP MATCH page (menu.cpp) ------------------------------------------------------
// Row texts for the current choice, e.g. "MAP: FORT FROLIC (RECOMMENDED)".
std::string PvpMatchMapText();
std::string PvpMatchModeText();
std::string PvpMatchKillsText();
std::string PvpMatchTimeText();
std::string PvpMatchFriendlyFireText();
bool PvpMatchIsTdm();
bool PvpMatchIsHorde();
std::string PvpMatchBotsText();
void PvpMatchCycleBots();
void PvpMatchCycleMap(int dir);
void PvpMatchCycleMode();
void PvpMatchCycleKills();
void PvpMatchCycleTime();
void PvpMatchToggleFriendlyFire();
// Saves [Match] and starts the match with the current choice. False + reason if it cannot start.
bool PvpMatchStart(std::string* why);
// One line on what the match start is doing ("" when idle).
std::string PvpMatchStatus();
}  // namespace coop
