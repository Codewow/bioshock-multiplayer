#pragma once
#include <cstdint>
#include <string>

namespace coop {
enum class NetMode { Off, Host, Join };
// How players reach each other: ENet over UDP (IP address + port; LAN or port forwarding) or Steam
// networking (SteamID, through Steam's relay network; no port forwarding; see steamnet.h).
enum class NetTransport { Enet, Steam };

// The public project page (README, releases, issues). One constant; coop.ini [General] RepoUrl may override it.
constexpr const char* kRepoUrl = "https://github.com/Codewow/bioshock-multiplayer";
// Mod version shown in server listings (README "early release (v0.1.0)").
constexpr const char* kModVersion = "0.1.3";

struct Config {
    std::string repoUrl = kRepoUrl;
    // [Testing] AllowMultipleInstances=1 renames the game's single-instance mutex per process,
    // so two copies can run side by side on one PC for local multiplayer testing.
    bool allowMultipleInstances = false;
    // [Testing] BlockAchievements=1 blocks every achievement and stat write to Steam for this copy (see steamstats.cpp;
    // testing runs block them anyway once the autopilot, a debug command or a cheat is used).
    bool blockAchievements = false;
    // [Testing] TagWindowTitle=1 appends " [coop pid N]" to the window title.
    bool tagWindowTitle = true;
    // [Testing] BackgroundInput=1 lets copies that are not in the foreground still read input
    // (default 0: only the focused copy gets keyboard/mouse/gamepad when several copies run).
    bool backgroundInput = false;
    // [Testing] DisableGamepad=1 hides all gamepads from the game (e.g. a drifting controller).
    bool disableGamepad = false;
    // [Testing] SeparateProfile=1 gives this copy its own saves/settings folder even when not
    // joining (joining copies always get one).
    bool separateProfile = false;
    // [Testing] CheatHotkeys=1 turns on Ctrl+F1..F4 (fly, ghost, walk, god). Default 0. Using one marks the run as a
    // test run (achievements blocked); they never work while PvP or a Horde/FFA/TDM mode is on.
    bool cheatHotkeys = false;
    // [Testing] CommandFile=1 reads coop_cmd.txt / coop_cmd_<pid>.txt from the game folder (testing aid). Default 0;
    // also on when any other test flag is (see CommandFileAllowed).
    bool commandFile = false;
    // [Coop] Autopilot=1 (read here only for CommandFileAllowed; autopilot.cpp reads its own settings).
    bool autopilotIni = false;

    // [Net] Mode=off|host|join, Address=127.0.0.1, Port=27960, Name=...
    // Command line overrides: -coophost  -coopjoin=ADDR  -coopport=N  -coopname=NAME  -coopbind=ADDR
    NetMode netMode = NetMode::Off;
    std::string address = "127.0.0.1";
    int port = 27960;
    // Host only: interface to listen on. "0.0.0.0" = all (LAN/internet; Windows Firewall may ask),
    // "127.0.0.1" = this PC only (local two-instance testing). Override: -coopbind=ADDR
    std::string bindAddress = "0.0.0.0";
    std::string playerName;
    std::string profile;  // -coopprofile=<name>: saves under %LOCALAPPDATA%\BioShockCoop\profiles\<name> (test copies)
    // [Net] Transport=enet|steam (default enet). Command line: -cooptransport=enet|steam
    NetTransport transport = NetTransport::Enet;
    // [Net] SteamHost=<64-bit SteamID>: the host to join with Transport=steam. Command line:
    // -coopjoinsteam=<id> (sets Mode=join + Transport=steam; Steam appends it when a friend uses
    // "Join Game", see the rich presence "connect" value in steamnet.cpp).
    uint64_t steamHost = 0;
    // [Net] Password=... or -cooppassword=...: a host with one accepts only players who give the same password; a
    // player joining uses it for the host. Empty = no password. Sent as a hash, not as text.
    std::string joinPassword;
    // [Net] FriendsOnly=1 (host, Steam transport): only the host's Steam friends may connect.
    bool friendsOnly = false;

    // [Net] PvP=1 or -cooppvp: players can damage each other (the host decides; sent to clients).
    bool pvp = false;
    // [Net] PvPRandomRespawn=1: after a PvP death, once the Vita-Chamber has revived you, move to a
    // random activated Vita-Chamber instead (experimental).
    bool pvpRandomRespawn = false;
    // [Net] Server=1 or -coopserver: this copy is a low-overhead server (implies Mode=host). Its
    // own pawn is invulnerable, hidden from AI and has no body on clients.
    bool server = false;
    // -coopbackground (test copies): the game window never activates itself (shown with SW_SHOWNOACTIVATE,
    // SetForegroundWindow/SetActiveWindow/BringWindowToTop ignored), so a launch does not take the user's focus.
    bool background = false;
    // [Server] FpsCap=30 (0 = off), Resolution=640x360w (SETRES argument, empty = leave), Mute=1
    int serverFps = 30;
    std::string serverResolution = "640x360w";
    bool serverMute = true;

    // [Overlay] Enabled=1, StartVisible=1
    bool overlayEnabled = true;
    bool overlayStartVisible = true;
    bool runUnfocused = true;
    bool sharedIntro = true;   // [Coop] SharedIntro: guests start their own New Game with the host and see the intro
    bool reuseLoadSave = true;   // [Coop] SyncReuseLoad=1: right after a host load, the loaded file is the sync save
    bool travelSnapshot = true;  // [Coop] TravelSync=snapshot|save: save-free level changes (2026-12-23)
    // [Coop] KeepOwnPlayerState=1 (2026-12-24, per-player tonics/ADAM): a client keeps its own weapons, items,
    // plasmids, tonics, money, ADAM and EVE across a save-free travel and a host save reload (not a first join).
    bool keepOwnState = true;
    bool loadBarrier = true;   // [Coop] LoadBarrier: host waits for everyone to load after a level change  // [Overlay] RunUnfocused: keep rendering and simulating without focus
};

// The debug command file is read only on test setups: [Testing] CommandFile=1, AllowMultipleInstances=1,
// BackgroundInput=1, SeparateProfile=1 or [Coop] Autopilot=1.
bool CommandFileAllowed();

// Reads <game dir>\coop.ini, then command-line overrides. Missing file/keys keep defaults.
void LoadConfig();
const Config& Cfg();

// Runtime changes (multiplayer menu). Game thread only, and only while the network thread is
// stopped (net.cpp's StartNetRuntime does this); other threads read Cfg() without a lock.
Config& MutableCfg();
// Full path of <game dir>\coop.ini (for modules that persist their own keys).
std::wstring ConfigPath();
}  // namespace coop
