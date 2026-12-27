#pragma once
// Pull-in on lock (user decision 2026-12-21): when a story script closes and locks a door on one player
// (an ambush, a scene), the players left outside are teleported next to the player who is inside, the
// one who set it off. Host decides; message 178 tells a player where to go. Every pull-in is logged as
// "coop pull-in". Setting: coop.ini [Coop] PullInOnLock=1 (default on).
namespace coop {
void StartPullIn();
// Host, game thread: doors.cpp saw a script lock or force-close `door` on this copy.
void PullInDoorClosed(void* door, const char* op);
// Any copy, game thread: a door op ran here or was replayed (locked: lock/force-close; else unlock/open). A door
// locked and then unlocked or opened within 20 s is a cycling airlock: it never pulls anyone in on this map.
void PullInDoorOp(void* door, bool locked);
// "!pullin ..." commands (status | on | off | test <door name>). False if not one.
bool PullInCommand(const char* line);
}  // namespace coop
