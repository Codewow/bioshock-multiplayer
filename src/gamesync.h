#pragma once
// M7: the co-op session. The host's game state reaches the clients as a save
// (join, level travel and host reloads), client travel goes through the host, and clients can't save.
// It also keeps a client's death from ending in a game over (see gamesync.cpp).
namespace coop {
// From StartSession (DllMain): installs the save-file redirect (IAT), message handlers and the
// per-frame callback (net mode is read live each frame).
void InitGameSync();
// "!" debug commands (sync, sendsave, travel, travelpolicy, syncstatus, savetest, loadsync).
// Returns true if the line was one of ours.
bool HandleGameSyncCommand(const char* line);
// A guest saves its own progress with this host now (quit, window close; it is also saved every 30 s and on leaving).
void GuestProgressFlush(const char* why);
}  // namespace coop
