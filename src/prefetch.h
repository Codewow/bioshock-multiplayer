#pragma once
// Next-level prefetch: warms the Windows file cache with the map file(s) the game is likely to load
// next, so the loading screen reads from RAM. BioShock is 32-bit and cannot keep a second level
// loaded; the OS file cache (outside the process) can. A worker thread reads
// ContentBaked\pc\Maps\<map>.bsm (100-217 MB) and its language file <map>_<lang>.bsm (~11 MB)
// sequentially at low I/O priority and throws the data away.
//
// Which maps (each at most once per level change):
//   1. every ActionChangeLevel.MapName among the current level's scripts (the level's exits; the
//      quest's "Go to ..." exit is one of them), shortly after arrival;
//   2. clients: the host's map as soon as the host is on another level (the client follows it);
//   3. fallback when the level has no exit actions: the next map in campaign order;
//   4. PvP match: the map picked in the match menu (PrefetchMap from pvpmatch.cpp).
// The language suffix is learned from the map files the game itself opens (CreateFileW IAT hook,
// chained after gamesync's); "_int" until one is seen.
// Setting: coop.ini [Coop] PrefetchNextLevel=1 (default on). Command: !prefetch [status|<map>].
#include <string>

namespace coop {
// From StartSession, after InitGameSync (the CreateFileW hook chains after gamesync's).
void StartPrefetch();
// Any thread: queue a map ("4-Recreation", optionally "#label"/"?opts", which are ignored).
void PrefetchMap(const std::string& map, const char* why);
// "!prefetch ..." commands. Returns false if `line` is not one of them.
bool PrefetchCommand(const char* line);
}  // namespace coop
