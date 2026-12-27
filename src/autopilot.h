#pragma once
#include <string>
// Autopilot (testing aid): plays the campaign by itself so two local copies can run unattended and
// co-op sync can be checked. Objective from the game's own GPS / quest arrow, A* over the level's
// navigation network, velocity steering with a tiered unstuck strategy, auto-use of usable objects,
// god mode + AI vision off. Guest role follows the host. Never skips a level.
// Settings: coop.ini [Coop] Autopilot=0 (and Autopilot* keys, see autopilot.cpp). Commands: !autopilot
namespace coop {
// From StartSession: reads the settings.
void StartAutopilot();
// Game thread, every frame (from SessionFrame).
void UpdateAutopilot(float dt);
// "!autopilot ..." commands. False if `line` is not one of them.
bool AutopilotCommand(const char* line);
bool AutopilotEscortActive();
// Leader mode: the leader's player name (empty = off). Game thread.
const std::string& AutopilotLeaderName();
}  // namespace coop
