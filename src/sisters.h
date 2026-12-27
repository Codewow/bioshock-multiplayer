#pragma once
// Little Sisters in co-op: the first player to choose decides for everyone; the ADAM, effects and Tenenbaum's
// gifts go to the chooser only; the host keeps the harvest/rescue record. Messages 176-177. Details: header of sisters.cpp.
#include <string>
namespace coop {
void StartSisters();   // once, from StartSession
void UpdateSisters();  // game thread, every frame
bool SisterDecided(void* sister);
bool MySisterSequenceRunning();  // this player's rescue/harvest sequence began and has not ended (15 s cap)  // someone already rescued/harvested her (this map)
// Own gift globals ("name=f3;..."), taken before a travel / host save load and put back after it (client). Apply also
// re-runs the map's Present_LevelStartedCheck so this copy shows its own present.
std::string SisterGiftCapture();
void SisterGiftApply(const std::string& text, const char* when);
bool SistersCommand(const char* line);  // "!sisters gifts | setgift <global> <n> | giftcheck"
}  // namespace coop
