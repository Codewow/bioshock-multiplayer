# BioShock Multiplayer

A fan-made multiplayer mod for **BioShock Remastered** on PC (Steam).

**Status: early release (v0.1.4).**

**v0.1.4 fixes co-op loot: an item one player takes can no longer be taken again by another.** v0.1.3 and v0.1.4 can play together, but update everyone to v0.1.4 for the fixes. Versions before v0.1.3 can't join (v0.1.3 changed the network protocol).

## What it does

- **Co-op campaign** for 2-4 players: shared enemies, story scenes, doors, pickups and level changes.
- **PvP**: Free-for-all and Team Deathmatch on campaign maps for up to 16 players, with optional bots.
- **Horde**: waves that ramp from melee splicers up to Big Daddies, with an ADAM shop between waves.
- **Server list**: find games on Steam (friends' and public games) and on your local network, from the game's own **MULTIPLAYER** menu or the **F10** window, and join with one click.
- **Private games**: a host can set a join password, and a Steam host can accept friends only.

## Supported game versions

| Game | Store | Status |
|---|---|---|
| **BioShock Remastered** (2016) | Steam (app 409710), build 27327739, updated 2026-12-12 | **Supported.** Every test on this page ran on this build. |
| BioShock Remastered | GOG, Epic or other stores | Not tested. |
| BioShock (2007 original, "Classic") | any | Not supported. |
| BioShock 2, BioShock 2 Remastered, BioShock Infinite | any | Not supported. |

The mod relies on details of the game's executable (`Build\Final\BioshockHD.exe`, 26,464,024 bytes in the tested build). If a game update breaks it, please [open an issue](https://github.com/Codewow/bioshock-multiplayer/issues) with your build ID: the `buildid` line in the `appmanifest_409710.acf` file in your Steam library.

## Test coverage

Last updated: 2026-12-27.

The co-op campaign has been played from Welcome to Rapture to the final fight with Fontaine twice, with the ending playing on every player's screen at the same time.

Coverage is measured as **level × action** checks: one action (for example "doors", "Electro Bolt" or "pickup ADAM") on one level, done by one player and checked on the other players' screens. Some results are decided by the host, such as story scenes and enemy deaths; those are confirmed when they reach every other player. Actions that belong to one player by design (the Gene Bank, U-Invent, vending machines, the Research Camera, your own Vita-Chamber respawn, spectating and your own HUD) count as confirmed when they work for that player.

| | Checks | Share |
|---|---:|---:|
| Confirmed working | 534 | 100% |
| ...in both directions, or one-way by design (for example, story scripts that only the host runs) | 534 | 100% |
| ...in one direction so far | 0 | 0% |
| Partly confirmed (the action reached the other players, but the result wasn't cross-checked) | 0 | 0% |
| Open failures | 0 | 0% |
| **Total** | **534** | |

Every failure found so far has been fixed. Among them:
- keypad codes typed by a guest;
- hacks by a guest that a story step was waiting on;
- plasmids cast by a guest;
- the Lighthouse bathysphere when a guest leads;
- Little Sister choices made by a guest (and Little Sister scenes that never finished in Olympus Heights);
- the Proving Grounds escort when a guest leads (the Little Sister now survives to the end);
- a guest's drain on Fontaine in the final fight;
- Telekinesis catches by a guest, including rockets fired straight at that guest, thrown back for real damage on every screen.

### By level

| Level | Confirmed |
|---|---:|
| Lighthouse | 100% |
| Welcome to Rapture | 100% |
| Medical Pavilion | 100% |
| Neptune's Bounty | 100% |
| Smuggler's Hideout | 100% |
| Arcadia | 100% |
| Farmer's Market | 100% |
| Fort Frolic | 100% |
| Hephaestus | 100% |
| Rapture Central Control | 100% |
| Olympus Heights | 100% |
| Apollo Square | 100% |
| Proving Grounds | 100% |
| Point Prometheus | 100% |
| Fontaine (final fight) | 100% |

### Objectives a guest can complete

These are objectives completed by a guest (not the host), where the result was confirmed for the host and every other player:

| Level | Completed by a guest |
|---|---|
| Lighthouse | bathysphere lever (from a new game) |
| Welcome to Rapture | quest pickup, using an object, switch, breakable object |
| Medical Pavilion | keypad code, switch, melting ice, quest pickup, hack |
| Neptune's Bounty | keypad code, quest pickup |
| Smuggler's Hideout | quest pickup, padlock, switch |
| Farmer's Market | switch, quest pickup, using an object, Little Sister rescue |
| Arcadia | switch, quest pickup, using an object, Little Sister harvest |
| Fort Frolic | switch, lift button, breakable object, quest pickup, boss kill |
| Hephaestus | switch, quest pickup, using an object, boss kill |
| Rapture Central Control | card reader, security alarm from a failed hack |
| Olympus Heights | switch, breakable object, Little Sister rescue and harvest |
| Apollo Square | switch, quest pickup, using an object, Little Sister rescue |
| Point Prometheus | switch, melting ice, quest pickup |
| Proving Grounds | switch, boss kill, Little Sister vent, leading the escort |
| Fontaine (final fight) | quest pickup, ADAM drains on Fontaine |

### By action

**Working for every player:**
- Doors, lifts, switches and level changes
- Story events and scripted scenes, started by any player
- Enemy deaths and Big Daddy fights
- Weapons, and the standard, armor-piercing, special and elemental ammo types
- Electro Bolt, including in water, and Incinerate
- Hacking turrets, security bots, cameras, health stations and safes, through the game's own hacking screen
- Gatherer's Garden, Power to the People and Gene Bank, kept per player
- Special ammo for every weapon, including incendiary crossbow bolts
- Pickups: loot goes to the player who picks it up and disappears for everyone else. Keys, quest items, story weapons and plasmids are given to every player, so nobody gets stuck.
- Audio diaries
- Little Sisters: rescue and harvest rewards go to the player who chose, and Tenenbaum's gifts go to the rescuer. A guest can summon an escort Little Sister, who follows whoever summoned her.
- Telekinesis catches of frag grenades, Molotovs, rockets and Ceiling Crawler hooks, seen on every player's screen (the first player to catch wins) and thrown back by any player
- Plasmids cast by any player, including Electro Bolt, Incinerate, Winter Blast, Insect Swarm, Cyclone Trap, Sonic Boom, Target Dummy, Security Bullseye and Hypnotize Big Daddy
- Vending machines, the Gene Bank, U-Invent and the Research Camera, each kept per player
- Deaths:
  - you respawn at the Vita-Chamber nearest the host;
  - on levels with no Vita-Chamber, you watch a teammate until the next level change;
  - if everyone dies, the last save is loaded.
- Joining partway through a level, with each player's weapons, plasmids, tonics, ADAM and money kept across level changes
- The final fight can be finished by a guest alone while the host is down

**Not tested in co-op yet:**
- Most tonics (tonic pickups and equipping at a Gene Bank are tested)

### Four players, spread out

Four players spread across Apollo Square (up to about 14,600 units apart), each fighting their own group of splicers for 12 minutes, then travelling together to Point Prometheus:
- 40 enemies alive on average, 55 at the peak, with no crashes;
- the host's frame stayed at about 3 ms on average, with the mod's share about 2 ms;
- about 35 KB/s from the host to each guest, and about 2 KB/s from each guest;
- buttons pressed, items picked up and deaths far from the host all behaved the same as up close.

### Multiplayer modes

- Free-for-all, Team Deathmatch and Horde: 67 of 70 map and mode combinations passed.
- A 16-player Free-for-all (2 players and 14 test clients) ran with every hit and kill counted on every screen, and the host's frame stayed at about 2 ms.
- Rapture Central Control has no bots or Horde yet.
- Results matched on every player's screen in these games:
  - Team Deathmatch with 4 players and 2 bots, including a player who joined mid-match;
  - Free-for-all with 3 players and 4 bots;
  - Horde with 3 players: kills, scores, per-wave ADAM, shop purchases (kept per player) and revives on wave clear;
  - Horde with players spread 4,000+ units apart: enemies went after every player;
  - a 4th player joining Horde mid-wave, and a late player joining Free-for-all.

### Server list

- Local network games show up on any copy on the same network, and joining from the list works.
- Steam games show up in the list. Joining a Steam game from the list has so far been confirmed only with two copies on the same Steam account; Steam friends' games still join from the Steam friends list or an invite as before.

## How it works

The mod is a single `dinput8.dll` placed next to the game's executable, plus a settings file. It doesn't modify any game files: delete those files to uninstall. Every player needs their own copy of the game.

## Install

You need **BioShock Remastered on Steam**. Every player needs their own copy of the game. The mod doesn't change the game's DRM, its executable or any of its files.

1. Download the latest release zip and unpack it.
2. Open the game folder: in Steam, right-click **BioShock Remastered** > **Manage** > **Browse local files**, then open `Build\Final` (the folder with `BioshockHD.exe`).
3. Copy `dinput8.dll`, `coop.ini` and `arena_maps.ini` into that folder.
4. Start the game from Steam as usual. Choose **MULTIPLAYER** on the main menu, or press **F10**.

To play together, one player hosts and the others join:
- **Over Steam**: set the connection to Steam on the Host page. Friends can join from your Steam friends list or an invite, with no port forwarding.
- **Direct IP**: the host shares their address (the Host page shows the LAN address). For internet play the host forwards UDP port 27960, or picks another port in Settings.

A joining copy plays on its own profile, so it never writes to your own saves.

## Uninstall

1. In `Build\Final`, delete `dinput8.dll`, `coop.ini`, `arena_maps.ini` and the `coop_logs` folder.
2. Optional: delete `%LOCALAPPDATA%\BioShockCoop`. It holds the patched menu cache, co-op sync saves and the profile a joining copy plays on (including that copy's saves).

The game is back to normal after step 1. Your own saves are never touched.

## Reporting bugs

Open an issue and include:
- what happened and what you expected;
- the level, whether you were the host or a guest, the number of players and the mode (co-op, Free-for-all, Team Deathmatch or Horde);
- the log from `Build\Final\coop_logs` (`coop_<number>.log`, the newest one). Logs from the other players help too.

Logs are privacy-safe, so you can attach them as they are. Before anything is written, the mod replaces folder paths that contain your user name, your Windows user and computer names, Steam IDs and IP addresses with placeholders such as `<home>`, `<user>`, `<pc>`, `<steamid>` and `lan`. The only name left in a log is the player name you chose in the mod.

## Building from source

See [BUILDING.md](BUILDING.md).

## Disclaimer

This is an unofficial fan project. It isn't affiliated with or endorsed by 2K, Irrational Games or Take-Two Interactive. BioShock is a trademark of Take-Two Interactive Software, Inc. No game files are included or distributed. Use at your own risk.

## License

[MIT](LICENSE)
