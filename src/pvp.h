#pragma once
// M8: player-vs-player damage, kill feed / scores, PvP respawn, and the server-copy session flag.
namespace coop {
// Registers message handlers, the per-frame update and the overlay drawing; starts server mode
// when configured. Call once from StartSession (before the first frame).
void StartPvp();
// '!' debug commands owned by PvP / server mode. Returns false if `line` is not one of them.
bool PvpCommand(const char* line);
// True when PvP damage is on for this session (host setting, mirrored on clients).
bool PvpEnabled();
// Hits this copy sent to player `victim` so far.
int PvpHitsSentTo(unsigned char victim);
// Host: a bot died (pvpmodes.cpp bots): kill feed (relayed to clients), lifetime and match scores.
void PvpBotKill(unsigned char victim, unsigned char killer, const char* weapon);
// A private copy of the named DamageStimuliSet (via LevelInfo's template cache), or null.
void* PvpStimuliSet(void* pawn, const char* setName);
}  // namespace coop
