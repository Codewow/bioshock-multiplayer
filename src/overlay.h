#pragma once
#include <string>

namespace coop {
// Installs the D3D11 Present hook and draws the co-op overlay (status panel + markers over
// remote players) and the multiplayer menu (menu.h, F10), which captures input while open.
// Toggle the status panel with Insert.
// Call after the game's renderer exists (from the engine bootstrap / first frame).
void StartOverlay();
// Next Present writes the back buffer (with the overlay) to `path` as a 32-bit BMP (no focus needed).
void OverlayRequestShot(const std::wstring& path);

// Game thread: refresh the data the overlay draws (camera, local player, map).
void UpdateOverlayModel();

// Extra drawing by other modules, called inside the overlay's ImGui frame (render thread, so guard
// shared data). panelVisible = the Insert panel is shown. Register at startup, before StartOverlay.
using OverlayDrawFn = void (*)(bool panelVisible);
void AddOverlayDrawCallback(OverlayDrawFn fn);
// Status panel visibility (Insert). Any thread.
bool OverlayPanelVisible();
void SetOverlayPanelVisible(bool on);
}  // namespace coop
