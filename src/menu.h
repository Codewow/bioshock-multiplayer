#pragma once

namespace coop {
// "Multiplayer" menu (ImGui, drawn by the overlay): Host co-op game / Join a game / Join a PvP
// server / Settings. Toggle with F10; shown automatically when the main menu map ("Entry") loads
// ([Menu] AutoShow=1). While it is open the game receives no keyboard/mouse/gamepad input.
//
// Threads: DrawMenu runs on the render thread (Present hook). Network/config changes are queued
// and applied on the game thread by the frame callback that StartMenu registers.

// Game thread (or DllMain): loads [Menu] settings and registers the per-frame callback.
void StartMenu();

// Any thread.
bool MenuVisible();
void SetMenuVisible(bool on);
void ToggleMenu();
// Re-applies the game-input capture (menu, prompt or the Horde ADAM shop window open). Any thread.
void RefreshUiCapture();

// Render thread, inside an ImGui frame.
void DrawMenu();
// "BioShock Multiplayer - <repo>" for ~12 s once a session starts (hosting or joined), every frame from the overlay.
void DrawSessionBanner();
// The repo URL without "https://" (display text).
const char* RepoDisplay();
// Testing aid (coop_cmd.txt, marks the run as a test): "!menu main|host|join|browser|hide" opens the ImGui menu on a
// page without any OS input; "!menu join <row>" joins row <row> of the server list (as the Join button does);
// "!menu native main|host|browser" shows the game's own MULTIPLAYER page; "!menu select <row>" selects a native row.
bool MenuCommand(const char* line);
}  // namespace coop
