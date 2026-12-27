# Building BioShock Multiplayer

The mod is one 32-bit DLL, `dinput8.dll`, that the game loads from its own folder.

## Requirements

- Windows 10 or 11.
- Visual Studio 2022 or newer, or the Visual Studio Build Tools, with the **Desktop development with C++**
  workload. CMake and Ninja come with it.
- BioShock Remastered on Steam, to test the build.

The third-party libraries (MinHook, Dear ImGui, ENet) are included in `third_party/`. Their versions are
listed in `third_party/VERSIONS.md`, and each folder keeps its own license.

## Build

From PowerShell in the repository folder:

```powershell
.\build.ps1                     # Release build into .\build
.\build.ps1 -BuildDir C:\tmp\b  # or into another folder
```

The result is `build\dinput8.dll`. The project must be built as 32-bit (x86): `build.ps1` sets up the x86
compiler for you.

## Install your build

```powershell
.\build.ps1 -Install -GameDir "<game folder>\Build\Final"
```

This copies `dinput8.dll` and `arena_maps.ini` into the game folder, plus `coop.ini` if there is none yet
(your settings are kept).

## Layout

- `src/` the DLL: proxy, engine access, networking, overlay and menus, co-op sync, PvP and Horde modes
- `src/generated/` generated main-menu patch data (do not edit)
- `third_party/` MinHook, Dear ImGui, ENet
- `docs/architecture.md` network model and design
- `tools/launch_two.ps1` starts a host and a guest copy on one PC (needs `[Testing] AllowMultipleInstances=1`
  in `coop.ini`)

## Developer options

These are for development only and are off in the shipped `coop.ini`. Turning any of them on, using the
debug command file or the autopilot marks the run as a test run, and the mod then blocks Steam achievement
and stat writes for that run.

- `[Testing] AllowMultipleInstances=1`: several copies of the game on one PC.
- `coop_cmd.txt` next to `BioshockHD.exe`: each line is run as a console command (lines starting with `!`
  are mod commands, for example `!steamnet status`).
- `[Coop] Autopilot=1`: a test aid that plays the campaign by itself.
