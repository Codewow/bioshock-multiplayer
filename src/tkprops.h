#pragma once
// Telekinesis prop sync (user bug report 2026-12-23: "an object picked up with telekinesis isn't seen on other
// screens"). The copy whose player pulls a loose physics prop with Telekinesis owns it: it streams the prop's
// position, rotation and velocity (message 179, 20 Hz, unreliable) while it is held and for 3 s after the throw,
// then a final state (reliable). The other copies place the prop there (FarMoveActor + Havok velocity), so it
// flies along on every screen. Impact damage stays with the owner: pvp.cpp already takes thrown-object hits on
// puppets from the TakeDamage detour (TakeCollisionDamage) on the thrower's copy and sends them to the victim;
// receivers freeze the prop's own collision damage by keeping it under remote control until the final state.
// Setting: coop.ini [Coop] TelekinesisSync=1 (default on).
namespace coop {
void StartTkProps();
// "!tkprops status|on|off". False if not one.
bool TkPropsCommand(const char* line);
// True while `actor` is a prop moved by another copy's Telekinesis (its collision damage is that copy's).
bool TkPropRemoteControlled(const void* actor);
// The prop this copy's Telekinesis holds or just threw (nullptr if none); thrown: after the throw cast.
void* TkPropOwned(bool* thrown);
}  // namespace coop
