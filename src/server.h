#pragma once
// M8: "server" mode. A normal Steam copy of the game that hosts the session as cheaply as possible:
// frame-rate cap, small window, muted audio, and its own pawn invulnerable and ignored by AI. Its
// player has no body on clients (see the PvP session message in pvp.cpp).
namespace coop {
// Starts server mode if Cfg().server is set (registers its frame callback). Called by StartPvp.
void StartServerMode();
bool ServerModeActive();
// '!server ...' debug commands. Returns false if `line` is not one of them.
bool ServerCommand(const char* line);
}  // namespace coop
