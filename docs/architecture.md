# BioShock Remastered Co-op — Architecture & Phased Plan

Target: 2–4 player co-op (shared enemies, shared world), optional PvP, as an injected 32-bit proxy DLL
(`dinput8.dll` in `Build\Final`). Exe build pinned: ChangeNumber 29852 (Dec 11 2026).

## 1. Network model — hybrid, host-authoritative listen server

- **Host** owns the world: AI, doors, triggers, scripted sequences, pickups, projectiles, synced props,
  damage to non-players.
- **Each player owns their own pawn**: movement, look, crouch/jump/swim, weapon selection, inventory,
  ammo, money/ADAM/EVE. Streamed out; host sanity-checks (speed clamp, teleport detection, rate limits).
- Lockstep rejected: Havok is non-deterministic, variable frame rate, frame-time-dependent script timers,
  per-client level streaming. Full server-authoritative movement rejected: can't re-run Havok steps for
  reconciliation.

| Stream | Direction | Rate | Channel |
|---|---|---|---|
| Owner pawn state (pos, vel, rot, flags, anim, weapon) | client→host→others | 30 Hz (20–60) | unreliable sequenced |
| World snapshot (delta-compressed) | host→client | 30 Hz per client | unreliable |
| Events (door, pickup, damage, death, spawn/destroy, trigger, fire/cast, map change) | both | on change | reliable ordered/unordered |
| Bulk (save file, profile) | host→client | ≤256 KB/s | reliable, 1 KB fragments |
| Heartbeat / clock sync | both | 2 Hz | unreliable |

**Snapshots:** entities carry `NetId` (u16) + `TypeTag` + per-type field bitmask. Delta against last
acked snapshot (32-baseline ring per client). Quantization: pos int32 @ 1/8 uu (zig-zag varint deltas),
rot 16-bit/axis, vel int16 @ 1/4 uu/s, health u16. Max payload 1200 B; priority accumulator
(relevance × time since sent). Relevance radius 6000 uu or always-relevant flag (Big Daddies, Little
Sisters, alarms). Budget ~8–15 KB/s down per client in combat.

**Interpolation:** remote entities render at `serverTime − interpDelay` (100 ms default, adaptive),
Hermite position + slerp rotation, extrapolation capped at 250 ms. Local player needs no prediction
(owner-authoritative); host overrides only via reliable `ForceTeleport{seq,pos,rot}`.

### Authority table
| Owner-authoritative | Host-authoritative |
|---|---|
| Own pawn transform/anim/crouch/swim | All AI (splicers, BD, LS, bots, turrets, cameras) |
| Own health/EVE, own death (PvE) | AI health/damage/death |
| Inventory, ammo, money, ADAM, plasmid/tonic loadout | Doors, switches, keypads |
| Vending/Gatherer's Garden/Power to the People/Gene Bank (local) | Pickup/loot claims, container contents |
| Weapon fire FX, hitscan hit claims (validated) | Projectiles, traps, swarms, decoys |
| Hacking minigame play | Hack results, alarms |
| Vita-Chamber respawn of self | Triggers/scripted events, level transitions, saves, difficulty |
| | Synced physics props (TK can temporarily transfer authority) |
| | PvP damage (host validates claims) |

## 2. Entity sync catalogue

**NetIds:** level-placed actors keyed by `hash(levelPackage + "." + actorObjectName)`; host sends the
key→NetId table once per map. Spawned actors get host-assigned NetIds via `Spawn{NetId, classPath,
transform, owner, params}`. Cosmetic actors (decals, emitters, gibs) never networked.

**Players:** remote players are puppet pawns (configurable mesh; default a splicer skeletal mesh) with
controller removed/suppressed, kinematic movement, collision on. Anim state `{moveState, aimPitch,
weaponClass, fireEvent}` drives UE2 anim natives. **On the host, puppets must be real AI targets**
(faction, pawn lists, perception, "is player" trigger checks). `TakeDamage` on a host proxy is forwarded
to the owning client as `DamageApplied{...}`. Preferred approach: give each proxy a dummy PlayerController
(UE2 allows viewport-less PlayerControllers) if HUD code tolerates it.

**AI:** fully simulated on host; snapshot transform/velocity/stance/target/health/status flags (burning,
frozen, shocked, enraged, hacked, team). On clients AI pawns become puppets — hook AI controller tick to
early-return for networked pawns; one-shot `AnimEvent`s; barks chosen on host. Client damage to puppets
becomes a hit claim. Death: host `Died{...}` → local death path → local ragdoll (unsynced).
Big Daddy/Little Sister: escort on host; `LSChoiceRequest` lock → local harvest/rescue sequence →
`LSChoice` → host applies, ADAM to that player. Hacking: `HackRequest` lock → local minigame (must not
pause host time) → `HackResult` → host applies team change/alarm.

**Weapons:** owner fires locally, sends `Fire{weapon, ammo, origin, dir, seed, t}`.
- Phase A (M5/M6): host proxy replays the shot with the same weapon class — game code resolves damage.
- Phase B (if latency feels bad): client hit claims validated against a 500 ms host rewind buffer.
Projectiles: owner spawns cosmetic, host spawns real one (replicated, matched by `shotSeq`). Chemical
thrower: `StreamStart/Stop`. Research camera: per-player.

**Plasmids:** Electro/Incinerate/Winter Blast via proxy cast; status effects host flags. Telekinesis:
`TKGrab` transfers prop authority to the grabber, `TKThrow` returns it. Swarm/Decoy/Cyclone/Sonic Boom:
host-spawned entities. Enrage/Hypnotize/Bullseye: host AI state. Passive tonics local, except
perception-affecting ones mirrored on the host proxy. Radial menus must not touch host TimeDilation.

**Doors/switches/keypads:** `UseRequest{netId}` → host runs real Use path → state replicated; clients
drive door alpha and suppress local state changes. Keypad codes validated on host.

**Pickups/loot:** `ClaimRequest` → first-come grant → `Destroyed` broadcast → claimer applies item.
Container contents host-auth. Vending etc. purely local. Optional shared audio diaries.

**Physics props:** static/sleeping unsynced; host promotes woken props to networked entities (clients
set kinematic + interpolate), demotes on sleep. Ragdolls cosmetic. Needs Havok keyframed-motion setter.

**Scripted sequences/triggers:** host-authoritative `TriggerEvent`; broadcast `Event{name, other,
instigator}`; clients suppress local world-logic triggers and replay host events under a guard flag.
Optional `cutscene_gather` teleports players before forced sequences. Player-possessing sequences run
per machine on a host event.

**Streaming/AI dormancy:** host decisions must use the union of all player positions (hook streaming +
AI LOD); fallback `max_spread` leash.

**Level transitions:** host-only; bathysphere requires host (or ready check).

**Saves/difficulty/pause:** only host saves; client saves no-op'd, client writes a character profile.
Difficulty from host. Host pause and TimeDilation changes suppressed during a session.

## 3. Session flow

1. **Host** from overlay (ENet UDP; Steam lobby later), game must be in a loaded level.
2. **Connect:** `Hello{proto, exeBuildHash, modVersion, name, profileGuid}` → reject on mismatch →
   `Welcome{slot, hostTime, difficulty, config}`.
3. **World sync / join-in-progress:** host writes private quicksave `coop_sync` (deferred while a
   blocking sequence runs), compresses, streams it; client loads it, applies its own character profile,
   builds NetId table, requests full snapshot, replays buffered events, teleports to host.
   Save transfer chosen because maps carry persistent state a save already serializes.
4. **Steady state:** snapshots + events.
5. **Level transition:** `TravelBegin{map}` → host loads → pushes arrival `coop_sync` save.
6. **Death/Vita-Chambers:** each player respawns locally via stock Vita-Chamber; `PlayerDied` /
   `PlayerRespawned` update puppets; chamber activation is a host world event. Host death must not
   reset/pause the world (verify).
7. **Saving:** host saves trigger `ProfileCheckpoint` on clients.
8. **Disconnect:** client timeout 10 s → host frees proxy, locks, unconfirmed claims. Host leaves →
   clients save profile, return to menu (no host migration). Reconnect by profileGuid.

## 4. DLL architecture

- C++17, CMake, x86, static CRT (`/MT`). `dinput8.dll` proxy forwarding to the system DLL.
- DllMain stays minimal (IAT patches only); an init thread waits for the engine, resolves signatures,
  installs hooks.

```
src/
  proxy/  core/ (log, config, exeinfo, crash dumps)
  hook/   sigscan, patterns (named, expected match count, build pin), hooks (MinHook), vmt
  ue/     types (FName/FString/TArray/FVector/FRotator), offsets, objects (GObjects/GNames, FindObject),
          script (ProcessEvent helpers), actors (transform/health/spawn/destroy), console, frame (tick hook)
  game/   player, puppet, proxy_pawn, ai, doors, pickups, loot, weapons, plasmids, hacking, physics_props,
          triggers, levels, saves, profile, timectl, vita, cheats
  net/    transport (ENet, Steam), bitstream, messages, session state machine, clock, bulk transfer
  sync/   netid, entity, snapshot, priority, interp, authority, replicators/*
  ui/     d3d11 Present hook, wndproc input capture, ImGui overlay (connect, players/ping, netgraph,
          entity inspector, log, signature status, cheats)
tools/    launch_two.ps1, sigcheck.py, dump_parse.py
```

**Threading:** all UObject access on the game thread inside the frame hook (pre-tick: drain inbound
queue, apply events, write interpolated transforms; post-tick: read local state, enqueue outbound).
Network thread only moves bytes. ImGui reads a double-buffered UI model and posts commands back.

**Hook preference** (to stay clear of integrity checks): data hooks first (`UFunction::Func`,
GNatives, vtables), inline MinHook only where needed. Every hook has a reentrancy guard and a
"replaying network event" thread-local flag. Missing signature → feature disabled + shown red, never crash.

**Performance logging** (`src/perf.cpp`, coop.ini `[Perf]`): the tick hook times every frame (mod work,
engine tick, time outside the tick); `PERF_SCOPE("name")` at each module's per-frame entry point counts
the mod's own cost per subsystem (self time, nested scopes subtracted; also names the crash-watch
section). Every 10 s: `perf: frames/mod/net/mem/counts` lines; frames over `HitchMs` are logged at once
("perf: HITCH") with the sections that ran and any level load/save. `!perf` logs the window now. The log
itself is flushed to disk by a background thread (1 s, or at once on warnings/errors), never per line.

**Object access:** FindClass/FindObject cached per map; property offsets resolved at runtime by walking
UClass property chains by name where possible.

## 5. Milestones

| M | Scope | Test criteria |
|---|---|---|
| **M0** Injection + log + two instances | proxy, logger, config, multi-instance testing aid | ✅ DONE (2026-12-20): two copies run side by side; per-process logs; mutex + window-scan handled. Remaining: 30-min stability with an inline hook (anti-tamper probe). |
| **M1** Object layer + local player | GNames/GObjects, FindClass, ProcessEvent, frame hook, read local player transform/health, ConsoleCommand, ImGui overlay with inspector + cheat panel | Overlay shows live pos/rot/health; class dump >5000 classes matching package metadata; God/GiveItem from overlay; no crash on map load. |
| **M2** Transport + remote puppet | ENet, handshake, session state, 20 Hz pos/rot, puppet spawn with AI suppressed | A hosts, B joins 127.0.0.1; each moves a puppet in the other; RTT shown; 10 connect/disconnect cycles clean; version mismatch rejected. |
| **M3** Movement + anim quality | snapshots/deltas, clock sync, interpolation, anim state, weapon attach, footsteps | Smooth at 100 ms / 5 % loss; crouch/jump/swim correct; <3 KB/s per direction. |
| **M4** Shared world objects | NetId registry, doors/switches/keypads, pickup/loot claims, containers, diaries | Door opened on A shows on B <200 ms; simultaneous grab → exactly one winner; looted item gone for both. |
| **M5** Host-authoritative AI + damage | client AI puppets, host proxy pawns AI can target, damage forwarding, proxy-replay melee/hitscan, pause/TimeDilation suppression | Splicer attacks client, client can die; client wrench kill dies on both; no AI moves on its own on client. |
| **M6** Weapons, plasmids, projectiles, physics, hacking, security, LS/BD | full combat sync | 8 weapons × ammo and 11 plasmids both directions; TK throw damages on host; hacked turret spares players; LS harvest only rewards harvester. |
| **M7** Session flow complete | save-transfer join, profiles, client save blocking, bathysphere travel, Vita sync, trigger replication, streaming union, disconnects | Mid-level join gets identical world; transition keeps per-player inventory; radio/objectives for client; distant client still fights awake AI. |
| **M8** PvP toggle | pvp/friendly_fire, validated PvP hits, kill feed, PvP respawn | Consistent health across all weapons/plasmids; no player damage when off; mid-session toggle. |
| **M9** Polish / NAT / 4 players | Steam networking + lobby invite, 4-player load test, desync detector, signature-update tooling | Two PCs connect via invite without port forwarding; 4 players 30 min <40 KB/s, no desync; game-update breakage reported without crashing. |

**Local testing:** both copies share `%APPDATA%\BioshockHD` (saves/config) — clients must never save
(and save-dir redirect per instance is planned for M7). Steam networking can't loop back on one account,
so localhost testing uses ENet; Steam transport is tested in M9 with a second PC/account.

## 6. Risks

| # | Risk | Mitigation |
|---|---|---|
| R1 | Anti-tamper/DRM (`dna::drm` export, possible .text integrity checks) | Probe at M0/M1 with an inline hook + long session; prefer data hooks; never patch files on disk. |
| R2 | Game updates move signatures | Wildcard patterns + xref resolvers, runtime property lookup by name, build pin banner, per-feature disable, offline `sigcheck.py`. |
| R3 | Havok non-determinism | Single authority per body, clients kinematic, ragdolls cosmetic. |
| R4 | AI assumes one player (targeting, perception, triggers, dormancy) | Host proxy pawns in AI lists / dummy PlayerControllers, nearest-player dormancy hooks, leash. Spike early. |
| R5 | Scripted / player-possessing sequences | Host-only TriggerEvent + replay guard, cutscene gather, per-map exception list. |
| R6 | Actor names not stable across save/load | Verify at M4; fallback key (class, rounded spawn location, tag) + sidecar file. |
| R7 | SP pause/time dilation (hacking, radial, menus) | `timectl` forces TimeDilation=1 / no Pauser on host. |
| R8 | Two instances share saves/config | Clients don't save; per-instance save-dir redirect. |
| R9 | Steam networking availability | ENet always supported (port forward / Tailscale). |
| R10 | Thread safety / engine reentrancy | All engine calls on game thread; no spawn/destroy during GC/load. |
| R11 | Scaleform HUD | Draw co-op HUD in ImGui. |
| R12 | 32-bit memory | Reuse loaded meshes; cap networked props; check LAA flag. |
| R13 | Hard-to-see desyncs | Entity inspector, periodic desync hash, merged per-instance trace logs. |

## RE work needed, in order
1. GNames/GObjects/FName + UObject/UClass/UProperty layout
2. ProcessEvent, game-tick hook point, Exec/ConsoleCommand
3. SpawnActor/DestroyActor, SetLocation (incl. Havok character proxy), Physics/collision fields
4. AI controller tick, target selection/perception, "is player" checks, dormancy/LOD
5. Anim API
6. TakeDamage/Died + DamageTypes
7. TriggerEvent native
8. Door/Mover, Pickup, containers, hacking, plasmid/weapon classes
9. Save/Load + save path + actor-name persistence
10. Travel/LoadMap + load-complete, streaming manager
11. Pause/TimeDilation
12. Havok rigid body motion type
13. Whether `dna::drm` integrity checks exist

## Next project: BioShock 2 Remastered

When co-op and multiplayer are done here, BioShock 2 Remastered gets the same treatment: campaign
co-op with story sync and the PvP and Horde modes. It runs on a later version of the same engine, so
much of this design should carry over, but the offsets and the reflection lookups need to be found
again for that game.
