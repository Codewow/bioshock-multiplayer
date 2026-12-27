#include "config.h"

#include <windows.h>
#include <shellapi.h>
#include "log.h"

#pragma comment(lib, "shell32.lib")

namespace coop {
namespace {
Config g_cfg;

std::string Narrow(const std::wstring& w) {
    char buf[512];
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, buf, sizeof(buf), nullptr, nullptr);
    return n > 0 ? std::string(buf) : std::string();
}

std::wstring IniString(const std::wstring& path, const wchar_t* sec, const wchar_t* key, const wchar_t* def) {
    wchar_t buf[256];
    GetPrivateProfileStringW(sec, key, def, buf, 256, path.c_str());
    return buf;
}

bool StartsWithI(const std::wstring& s, const wchar_t* prefix) { return _wcsnicmp(s.c_str(), prefix, wcslen(prefix)) == 0; }
}  // namespace

void LoadConfig() {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring path(exe);
    path = path.substr(0, path.find_last_of(L"\\/")) + L"\\coop.ini";

    g_cfg.allowMultipleInstances = GetPrivateProfileIntW(L"Testing", L"AllowMultipleInstances", 0, path.c_str()) != 0;
    g_cfg.blockAchievements = GetPrivateProfileIntW(L"Testing", L"BlockAchievements", 0, path.c_str()) != 0;
    g_cfg.backgroundInput = GetPrivateProfileIntW(L"Testing", L"BackgroundInput", 0, path.c_str()) != 0;
    g_cfg.disableGamepad = GetPrivateProfileIntW(L"Testing", L"DisableGamepad", 0, path.c_str()) != 0;
    g_cfg.separateProfile = GetPrivateProfileIntW(L"Testing", L"SeparateProfile", 0, path.c_str()) != 0;
    g_cfg.cheatHotkeys = GetPrivateProfileIntW(L"Testing", L"CheatHotkeys", 0, path.c_str()) != 0;
    g_cfg.commandFile = GetPrivateProfileIntW(L"Testing", L"CommandFile", 0, path.c_str()) != 0;
    g_cfg.autopilotIni = GetPrivateProfileIntW(L"Coop", L"Autopilot", 0, path.c_str()) != 0;
    g_cfg.tagWindowTitle = GetPrivateProfileIntW(L"Testing", L"TagWindowTitle", 1, path.c_str()) != 0;

    std::wstring mode = IniString(path, L"Net", L"Mode", L"off");
    g_cfg.netMode = _wcsicmp(mode.c_str(), L"host") == 0   ? NetMode::Host
                    : _wcsicmp(mode.c_str(), L"join") == 0 ? NetMode::Join
                                                          : NetMode::Off;
    g_cfg.address = Narrow(IniString(path, L"Net", L"Address", L"127.0.0.1"));
    g_cfg.port = GetPrivateProfileIntW(L"Net", L"Port", 27960, path.c_str());
    g_cfg.bindAddress = Narrow(IniString(path, L"Net", L"BindAddress", L"0.0.0.0"));
    g_cfg.playerName = Narrow(IniString(path, L"Net", L"Name", L""));
    {
        const std::string url = Narrow(IniString(path, L"General", L"RepoUrl", L""));
        if (url.rfind("https://", 0) == 0 && url.size() < 200) g_cfg.repoUrl = url;  // only a plain https link
    }
    g_cfg.transport = _wcsicmp(IniString(path, L"Net", L"Transport", L"enet").c_str(), L"steam") == 0
                          ? NetTransport::Steam
                          : NetTransport::Enet;
    g_cfg.steamHost = _wcstoui64(IniString(path, L"Net", L"SteamHost", L"0").c_str(), nullptr, 10);
    g_cfg.joinPassword = Narrow(IniString(path, L"Net", L"Password", L""));
    g_cfg.friendsOnly = GetPrivateProfileIntW(L"Net", L"FriendsOnly", 0, path.c_str()) != 0;
    g_cfg.pvp = GetPrivateProfileIntW(L"Net", L"PvP", 0, path.c_str()) != 0;
    g_cfg.pvpRandomRespawn = GetPrivateProfileIntW(L"Net", L"PvPRandomRespawn", 0, path.c_str()) != 0;
    g_cfg.server = GetPrivateProfileIntW(L"Net", L"Server", 0, path.c_str()) != 0;
    g_cfg.serverFps = GetPrivateProfileIntW(L"Server", L"FpsCap", 30, path.c_str());
    g_cfg.serverResolution = Narrow(IniString(path, L"Server", L"Resolution", L"640x360w"));
    g_cfg.serverMute = GetPrivateProfileIntW(L"Server", L"Mute", 1, path.c_str()) != 0;

    g_cfg.overlayEnabled = GetPrivateProfileIntW(L"Overlay", L"Enabled", 1, path.c_str()) != 0;
    g_cfg.loadBarrier = GetPrivateProfileIntW(L"Coop", L"LoadBarrier", 1, path.c_str()) != 0;
    g_cfg.travelSnapshot = _stricmp(Narrow(IniString(path, L"Coop", L"TravelSync", L"snapshot")).c_str(), "save") != 0;
    g_cfg.reuseLoadSave = GetPrivateProfileIntW(L"Coop", L"SyncReuseLoad", 1, path.c_str()) != 0;
    g_cfg.keepOwnState = GetPrivateProfileIntW(L"Coop", L"KeepOwnPlayerState", 1, path.c_str()) != 0;
    g_cfg.sharedIntro = GetPrivateProfileIntW(L"Coop", L"SharedIntro", 1, path.c_str()) != 0;
    g_cfg.runUnfocused = GetPrivateProfileIntW(L"Overlay", L"RunUnfocused", 1, path.c_str()) != 0;
    g_cfg.overlayStartVisible = GetPrivateProfileIntW(L"Overlay", L"StartVisible", 1, path.c_str()) != 0;

    // Command-line overrides (lets two local instances take different roles).
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; argv && i < argc; ++i) {
        std::wstring a = argv[i];
        if (_wcsicmp(a.c_str(), L"-coophost") == 0) {
            g_cfg.netMode = NetMode::Host;
        } else if (StartsWithI(a, L"-coopjoin=")) {
            g_cfg.netMode = NetMode::Join;
            g_cfg.address = Narrow(a.substr(10));
        } else if (StartsWithI(a, L"-coopjoinsteam=") || StartsWithI(a, L"+coopjoinsteam=")) {
            // From a Steam "Join Game"/invite launch: Steam appends our rich presence connect string.
            const uint64_t id = _wcstoui64(a.c_str() + 15, nullptr, 10);
            if (id) {
                g_cfg.netMode = NetMode::Join;
                g_cfg.transport = NetTransport::Steam;
                g_cfg.steamHost = id;
            }
        } else if (StartsWithI(a, L"-cooptransport=")) {
            g_cfg.transport = _wcsicmp(a.c_str() + 15, L"steam") == 0 ? NetTransport::Steam : NetTransport::Enet;
        } else if (StartsWithI(a, L"-cooppassword=")) {
            g_cfg.joinPassword = Narrow(a.substr(14));
        } else if (StartsWithI(a, L"-coopport=")) {
            g_cfg.port = _wtoi(a.c_str() + 10);
        } else if (StartsWithI(a, L"-coopbind=")) {
            g_cfg.bindAddress = Narrow(a.substr(10));
        } else if (StartsWithI(a, L"-coopname=")) {
            g_cfg.playerName = Narrow(a.substr(10));
        } else if (StartsWithI(a, L"-coopprofile=")) {
            g_cfg.profile = Narrow(a.substr(13));
        } else if (_wcsicmp(a.c_str(), L"-cooppvp") == 0) {
            g_cfg.pvp = true;
        } else if (_wcsicmp(a.c_str(), L"-coopserver") == 0) {
            g_cfg.server = true;
        } else if (_wcsicmp(a.c_str(), L"-coopbackground") == 0) {
            g_cfg.background = true;
        }
    }
    if (argv) LocalFree(argv);
    if (g_cfg.server) g_cfg.netMode = NetMode::Host;  // a server copy always hosts
    if (g_cfg.playerName.empty())
        g_cfg.playerName = (g_cfg.netMode == NetMode::Host ? "Host-" : "Player-") + std::to_string(GetCurrentProcessId());

    const char* modeName = g_cfg.netMode == NetMode::Host ? "host" : g_cfg.netMode == NetMode::Join ? "join" : "off";
    Log("BioShock Multiplayer - %s", g_cfg.repoUrl.c_str());
    // Log privacy: a host name typed as the join address is shown as local / lan / host (log.h LogAddress).
    LogAddAddressSecret(g_cfg.address);
    Log("config: AllowMultipleInstances=%d TagWindowTitle=%d net=%s address=%s bind=%s port=%d name=%s overlay=%d",
        g_cfg.allowMultipleInstances, g_cfg.tagWindowTitle, modeName, LogAddress(g_cfg.address).c_str(),
        LogAddress(g_cfg.bindAddress).c_str(), g_cfg.port, g_cfg.playerName.c_str(), g_cfg.overlayEnabled);
    Log("config: CheatHotkeys=%d CommandFile=%d (debug command file %s)", g_cfg.cheatHotkeys, g_cfg.commandFile,
        CommandFileAllowed() ? "read" : "off");
    Log("config: transport=%s%s", g_cfg.transport == NetTransport::Steam ? "steam" : "enet",
        g_cfg.transport == NetTransport::Steam && g_cfg.netMode == NetMode::Join ? (g_cfg.steamHost ? " (host SteamID set)" : " (no host SteamID!)") : "");
    Log("config: join password %s, friends only %d", g_cfg.joinPassword.empty() ? "none" : "set", g_cfg.friendsOnly);
    Log("config: PvP=%d PvPRandomRespawn=%d Server=%d (fps cap %d, resolution '%s', mute %d)", g_cfg.pvp,
        g_cfg.pvpRandomRespawn, g_cfg.server, g_cfg.serverFps, g_cfg.serverResolution.c_str(), g_cfg.serverMute);
}

const Config& Cfg() { return g_cfg; }
bool CommandFileAllowed() {
    return g_cfg.commandFile || g_cfg.allowMultipleInstances || g_cfg.backgroundInput || g_cfg.separateProfile ||
           g_cfg.autopilotIni;
}
Config& MutableCfg() { return g_cfg; }

std::wstring ConfigPath() {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring path(exe);
    return path.substr(0, path.find_last_of(L"\\/")) + L"\\coop.ini";
}
}  // namespace coop
