#pragma once

namespace coop {
// Testing aid: lets several game instances run at once by giving the game's
// single-instance mutex a per-process name. Only active when coop.ini enables it.
void InstallMultiInstanceHooks();
// Appends " [coop pid N]" to the game window title once it exists (background thread).
void StartWindowTagger();
// -coopbackground (test copies): the window is shown without activation and never takes the foreground.
void InstallBackgroundHooks();
}  // namespace coop
