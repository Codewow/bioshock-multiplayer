#pragma once
#include <string>
#include <vector>
// PvP game modes on top of pvp.cpp: a host-authoritative round system (warmup -> countdown -> match ->
// results -> next map / restart) with three modes:
//   ffa   free-for-all deathmatch (kill limit / time limit, most kills wins)
//   tdm   team deathmatch (two auto-balanced teams, team score, optional friendly fire)
//   horde co-op waves of host-spawned Splicers that get harder each wave (score = waves survived)
// Settings: coop.ini [PvP] (Mode, KillLimit, TimeLimit, FriendlyFire, WarmupSeconds, MapRotation, ...).
// Messages 90-93 (90 round, 91 table, 92 Horde variant, 93 Horde last-enemy markers; PvP range 80-95; pvp.cpp uses 80-84, arena.cpp 85-88). Design notes: header of pvpmodes.cpp.
#include <cstdint>

namespace coop {
// From StartSession (after StartPvp): reads [PvP], registers handlers, frame and overlay callbacks.
void StartPvpModes();
// '!mode', '!round', '!pvpcfg', '!team' commands. Returns false if `line` is not one of them.
bool PvpModesCommand(const char* line);

// ---- hook points used by pvp.cpp (game thread) ---------------------------------------------------
// False if a PvP hit from `attacker` on `victim` must be dropped (teammates without friendly fire,
// countdown/results). Called on the attacker side before sending and on the victim side on receipt.
bool PvpModesAllowHit(uint8_t attacker, uint8_t victim);
// Host: a player died (killer 0xFF = no PvP killer). Called by pvp.cpp's kill feed.
void PvpModesOnKill(uint8_t victim, uint8_t killer);
// True while a mode wants deaths to respawn at a random Vita-Chamber (false while arena.cpp handles it).
bool PvpModesRandomRespawn();

// ---- queries used by arena.cpp (game thread) ---------------------------------------------------------
bool PvpModesArenaMode();     // the mode is FFA or TDM (any state)
bool PvpModesArenaActive();
void PvpModesOnAiKill(uint8_t killer);  // Horde: an enemy killed by this player (host counts it)
bool PvpModesHordeWaveActive();  // Horde match with a wave running (dead players stay down)
bool PvpModesHordeLive();      // Horde, match state (waves running)
bool PvpModesAnyMode();        // FFA, TDM or Horde (any state)
bool PvpModesHordeActive();    // the mode is Horde (any state): no enemy health scaling   // ... and the round is in warmup, countdown or match
int PvpModesArenaPhase();     // 0 none, 1 warmup, 2 countdown, 3 match (FFA/TDM only)
uint16_t PvpModesRoundId();
uint8_t PvpModesTeamOf(uint8_t id);  // TDM team 0/1; 0xFF if none or not TDM

// ---- queries used by loadout.cpp (game thread) -------------------------------------------------------
// The mode (1 ffa, 2 tdm, 3 horde) while its round is not idle (warmup, countdown, match, results,
// travel); 0 when the mode is off or the round is idle.
int PvpModesLoadoutMode();
int PvpModesStateCode();  // 0 idle, 1 warmup, 2 countdown, 3 match, 4 results, 5 travel
// Server list (browser.cpp): the FFA/TDM round rules shown in a listing.
void PvpModesListingRules(int* killLimit, int* timeLimitMin, bool* friendlyFire);

// ---- bots (FFA/TDM fill, host-run Splicers; see the bots section of pvpmodes.cpp) ---------------------
// FFA/TDM damage table: one damage number per hit for players and bots (see pvpmodes.cpp).
bool PvpModesDamageTableOn();
float PvpModesTableDamage(const char* setName, const unsigned char* types, const float* amounts, const float* chances,
                          int n, const char* hiBone, const char* loBone, bool fromBot, bool* head, std::string* basis);
bool PvpModesIsBot(const void* actor);            // host: this pawn is a bot (arena/scaling leave it alone)
const char* PvpModesBotName(uint8_t id);          // "Bot Rosie" for a bot id (any copy), else nullptr
bool PvpModesBotsInPlay();
// Host: living bots (id, location) for spawn placement.
struct PvpBotPos { uint8_t id; float x, y, z; };
std::vector<PvpBotPos> PvpModesLiveBots();                        // bots are in the round (host: own list; clients: table)
uint8_t PvpModesBotKiller(uint8_t victim);        // host: nearest living bot to a dead player, or 0xFF

// ---- Horde ADAM shop window (any thread) ----
bool PvpModesShopVisible();    // open and usable: the overlay takes keyboard/mouse like the MP menu
bool PvpModesShopAvailable();  // between Horde waves, alive, HordeAdamShop on
void PvpModesShopToggle();     // B key
void PvpModesShopClose();      // Esc

// ---- render thread ----------------------------------------------------------------------------------
// Name-tag colour (IM_COL32 layout) for a remote player: true + colour while teams are in play.
bool PvpModesShowMarker(uint8_t playerId);  // false: hide the marker over this player (enemy in FFA/TDM)
bool PvpModesTagColor(uint8_t playerId, uint32_t* colour);
// Host settings block for the multiplayer menu (inside an ImGui window).
void DrawPvpModesSettings();
}  // namespace coop
