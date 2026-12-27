#pragma once
#include <string>
#include <vector>
#include <utility>
// Host-authoritative story progression (level scripts). Design and evidence: header of story.cpp.
// Messages 160-175 (story range): 160 trigger forward, 161 script forward, 162 script replay,
// 163 policy, 164 host note. Settings: coop.ini [Coop] Story*. Commands: !story ...
namespace coop {
// From StartSession: reads the settings and registers the message handlers.
void StartStory();
// Game thread, every frame (from SessionFrame, after PumpNetMessages).
void UpdateStory(float dt);
// "!story status | log on|off | list [filter] | sync on|off". False if not a story command.
bool StoryCommand(const char* line);
// Label of a level script running now (bIsExecuting) that is not local by class, e.g. the arrival
// cutscene; empty if none. Scans all scripts: call at most about once a second.
std::string StoryRunningScript();
// ActionEndGame ran on this map (ending movie, credits): until the next map loads.
bool StoryEndGameActive();
// Host: between these, a script that already ran in the last 5 s (same script, same message class) is skipped:
// world.cpp repeats a client's pickup for the host player (quest logs) without running its scripts twice.
// Sync saves and story replays (2026-12-23, 1-Medical quest): the host's last story exec # when a sync save was
// taken; a client queues replays for the map it is about to load and runs the ones after that # once it is loaded.
uint32_t StoryExecSeq();
bool StoryFireScript(void* script, const char* msgClass, const std::vector<std::pair<std::string, std::string>>& props);
void StoryExpectSave(const char* map, uint32_t seq);
void StorySaveLoaded(const std::string& map);
void StoryEchoBegin();
void StoryEchoEnd();
// While a player state is put back (gamesync: own state, story kit, travel snapshot): its inventory and equip
// messages are no story events (2026-12-27: a rejoining guest's own Telekinesis/Incinerate equip was forwarded and
// given to the host). Nests.
void StoryStateApplyBegin();
void StoryStateApplyEnd();
}  // namespace coop
