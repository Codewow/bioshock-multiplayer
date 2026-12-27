#pragma once
#include <cstdint>
#include "engine.h"
// M5: enemies treat remote players (puppets) as targets, damage reaches the right player, and enemy
// deaths are kept in sync. Design and RE notes: ai.cpp header and re/m5_ai_damage.md.
namespace coop {
// Game thread, every frame (after UpdatePuppets): installs hooks once a player exists, marks
// puppets as hostile targets, keeps AI near puppets awake, sends local health, applies queued hits.
void UpdateAi(float dt);
// Damage the mod applies itself (a hit forwarded from another copy, a replay, a staged test): its kind while it runs,
// nullptr otherwise. An inner scope keeps the outer kind. sisters.cpp tells co-op damage from the game's own by it.
struct ModDamageScope {
    explicit ModDamageScope(const char* kind);
    ~ModDamageScope();
    const char* prev;
};
const char* ModDamageKind();
// "!ai ..." debug commands. Returns false if the line is not an ai command.
bool HandleAiCommand(const char* line);

// ---- Shared with PvP (pvp.cpp) -------------------------------------------------------------------
// One DamageStimulus as laid out in DamageStimuliSet.Stimulus (12 bytes).
struct AiStim {
    uint8_t type, pad[3];
    float amount, chance;
};
// A call of AShockPawn::TakeDamage (0x246890) on a puppet body, seen by the detour. This catches
// every hit, including the C++ callers that never pass through ProcessEvent (thrown objects /
// TakeCollisionDamage 0x245EE0, the projectile path 0x262F70, simple/scripted damage 0x2463D0).
struct PuppetHit {
    void* puppet;
    uint8_t playerId;
    void* stimuli;  // DamageStimuliSet (read it before the original runs: TakeDamage edits it)
    float crit;
    void* damager;
    FVector loc, nrm, imp;
    FNameValue effect;
    float atten;
    FNameValue hi, lo;
    int32_t melee;
};
// before=true: called before the original TakeDamage runs. Return true if the hit was handled
// (forwarded as PvP); ai.cpp then does not forward it as an enemy hit. before=false: called after
// the original ran (return value ignored). Not called while ScriptHooksSuppressed().
using PuppetHitObserver = bool (*)(const PuppetHit& hit, bool before);
void SetPuppetHitObserver(PuppetHitObserver fn);
// Every AShockPawn::TakeDamage call the detour sees (any victim), before anything else runs: victim
// and the damager argument (a pawn, weapon or projectile; may be null). Game thread; must be cheap,
// memory reads only (no engine calls). Exceptions inside are swallowed. One observer (pvpmodes: Horde).
using DamageObserver = void (*)(void* victim, void* damager);
void SetDamageObserver(DamageObserver fn);
// True once the TakeDamage detour is installed (the observer then sees every puppet hit).
bool AiDamageHookActive();
// Game thread. Runs the ORIGINAL TakeDamage (no detour logic) on `victim` with a fresh stimuli set
// named setName (MomentumScale/DamageType from the game's config; "DefaultStimuliSet" if unknown)
// holding exactly `stims`. False if the helpers are unavailable or the call faulted.
bool AiApplyStimuli(void* victim, const char* setName, const AiStim* stims, int n, float crit, void* damager,
                    const FVector& loc, const FVector& nrm, const FVector& imp, FNameValue effect, float atten,
                    FNameValue hi, FNameValue lo, bool melee);
}  // namespace coop
