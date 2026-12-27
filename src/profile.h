#pragma once
#include <string>

namespace coop {
// For joining copies (or [Testing] SeparateProfile=1): redirect the game's AppData and Documents
// folders to a private profile seeded from the real one. Call from DllMain after LoadConfig.
void InstallProfileRedirect();
// True when this copy runs on a separate profile (decided once at launch; cannot change later
// because the game reads its folders during startup). Joining requires it.
bool ProfileRedirectActive();
// Name (no extension) of the newest save in this copy's SaveGames folder, skipping the co-op sync save (BSCoopSync).
// Empty if there is none.
std::wstring NewestSaveName();
}  // namespace coop
