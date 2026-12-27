#pragma once
#include <string>
#include <map>
// Autopilot combat (testing aid): the autopilot fights like a player. It aims by turning the
// controller's view rotation and fires through ShockPlayerController.BeginFiring/CeaseFiring and
// Reload (what the fire/reload keys run), so damage goes through the normal weapon code and the
// co-op damage sync (combat.cpp). No damage cheats; the only cheat is an optional console kill of a
// Big Daddy that the autopilot cannot beat in about 60 s (host only, logged).
// Setting: coop.ini [Coop] AutopilotCombat=1 (notarget/DisableVision are then off; god stays on).
// Commands: !autocombat on|off|status|list
#include "engine.h"

namespace coop {
struct CombatOrder {
    bool engaged = false;  // combat owns aim (and movement) this frame
    bool move = false;     // walk towards moveTo (melee chase)
    FVector moveTo{};
    bool path = false;     // go there by the nav path (A*), not straight
    bool run = false;      // no means against the only threats (wrench vs a flying bot): run to the objective
};
// Reads [Coop] AutopilotCombat. Called by the autopilot's LoadSettings.
void AutoCombatLoadSettings();
bool AutoCombatEnabled();
// Game thread, once per autopilot frame. allowed=false (no control, ghosting, using something):
// stop firing and do nothing else. Also draws a weapon when the player holds none.
CombatOrder AutoCombatTick(const LocalPlayer& p, float dt, bool allowed);
// After the autopilot moved this frame: point the view at the target and fire.
void AutoCombatAim(const LocalPlayer& p, float dt);
// A PvP round (FFA/TDM) is in its match phase: range bands, separation, no route walking during fights.
bool AutoCombatPvpFight();
// autopilot.cpp: the Incinerate / TK damage shortcut on an actor (used to melt the local copy of ice someone melted).
std::string AutopilotDamageActor(void* o, const char* setName, float atten);
// PvP hunt (coordinator 2026-12-22: host and Guest2 stood idle 30 s in FFA): the nearest living opponent (an enemy
// player's body, or in FFA / on the host an enemy bot) within 12000 uu: its location and name. False if none.
bool AutoCombatHuntTarget(const FVector& from, FVector& at, std::string& name);
// "!autocombat ..." commands. False if not one.
bool AutoCombatCommand(const char* line);
// ai.cpp: an enemy hit a player (victim = remote player id on the host, -1 = us on a client).
// Half or more of the guns have no ammo (or no guns): loot detours go further.
// Fight this pawn on purpose for `secs` (it holds a story item the level waits for), Big Daddies included.
void AutoCombatWant(void* pawn, float secs);
// Every gun at 0 (clip and reserve, any ammo type): loot detours are not capped then.
bool AutoCombatNoGunAmmo(const LocalPlayer& p);
bool AutoCombatAmmoLow(const LocalPlayer& p);
bool AutoCombatNoBulletAmmo(const LocalPlayer& p);
// The autopilot is on a resupply trip to a vending machine (called every frame of it): the starvation
// CHEAT top-up waits up to 5 min at 0 ammo instead of 60 s.
void AutoCombatResupplyTrip();
// Meltable ice blocked the route in the last 60 s and this player has no Incinerate.
bool AutoCombatNeedsIncinerate();
// IsPlayersFriend() (a hacked turret, camera or bot): true when it is on the players' side.
bool AutoCombatIsPlayersFriend(void* a);
// The autopilot searched a body or took a pickup: guns found empty may have ammo again.
void AutoCombatLooted();
// Item class -> count in this pawn's inventories (items, components; ammo stacks included).
std::map<void*, int> PlayerInventoryCounts(void* pawn);
// The pawn lost health (from any player) within the last `window` seconds while combat watched it.
bool AutoCombatDamaging(void* a, float window);
bool AutoCombatDamagingAny(float window);
// Line of sight by Actor.Trace (world geometry; `target`, if given, counts as clear when hit).
bool TraceClear(void* pawn, const FVector& from, const FVector& to, void* target = nullptr);
// Combat ignores enemies (except none) for `secs` so the route can move on.
void AutoCombatHoldOff(float secs, const char* why);
// Shift 39 test aid ("!autopilot atlassafe on|off"): Fontaine (Atlas) is never fought, wanted, staged at or drained,
// so staged host hits can run in 7-BossFight (his death starts the end-game chain).
void AutoCombatSetAtlasSafe(bool on);
bool AutoCombatAtlasSafe();
// Escort hacks: stun a turret (Electro Bolt, else Winter Blast) so Turret.CanBeHackedNow allows the hack.
bool AutoCombatShock(const LocalPlayer& p, void* target, const char* why);
bool AutoCombatShockBusy();
void AutoCombatDrainHold(float secs);  // shift 20: no weapon change or shot while draining Fontaine
void AutoCombatNoteHit(void* attacker, int victim, const char* set);
}  // namespace coop
