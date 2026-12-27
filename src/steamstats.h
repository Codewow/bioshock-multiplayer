#pragma once
namespace coop {
// Wraps the game's ISteamUserStats in-process; while testing, achievement and stat writes are logged no-ops.
void InstallSteamStatsGuard();
// From now on this run counts as testing (autopilot on, debug command file, a logged CHEAT).
void SteamStatsNoteTesting(const char* why);
// Debug: logs the account's unlocked achievements with their unlock times.
void SteamStatsListAchievements();
}  // namespace coop
