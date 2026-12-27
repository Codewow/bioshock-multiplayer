// M8: server mode. The host copy runs as cheaply as a normal Steam copy can:
//  - frame-rate cap: sleeps in the engine tick (Server FpsCap, default 30)
//  - small window: console "SETRES <Resolution>" once the level is up (default 640x360w)
//  - muted: the process's own WASAPI audio sessions are muted (the game's volume settings and the
//    other copies on this PC are untouched)
//  - its own pawn: SetInvincible(true) and bChameleonBloodActivated (AI vision skips a still player,
//    EcologyFighter 0x2FA110), and no body on clients (PvP session message, puppets skip it).
#include "server.h"

#include <windows.h>
#include <mmsystem.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "config.h"
#include "engine.h"
#include "log.h"
#include "perf.h"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "winmm.lib")

namespace coop {
namespace {
bool g_active = false;
int g_fpsCap = 30;
bool g_ghost = true;  // invulnerable + AI ignores the pawn
LARGE_INTEGER g_freq{}, g_frameEnd{};
DWORD g_pawnSince = 0;
bool g_resolutionDone = false;
void* g_invPawn = nullptr;
DWORD g_invTick = 0;
volatile LONG g_muteOn = 1;
bool g_muteThread = false;

// Mutes/unmutes every audio session of this process on every active output device. Returns how many.
int MuteOwnSessions(bool mute) {
    int count = 0;
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(&en))))
        return 0;
    IMMDeviceCollection* devs = nullptr;
    if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devs))) {
        UINT nDev = 0;
        devs->GetCount(&nDev);
        for (UINT d = 0; d < nDev; ++d) {
            IMMDevice* dev = nullptr;
            if (FAILED(devs->Item(d, &dev))) continue;
            IAudioSessionManager2* mgr = nullptr;
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void**>(&mgr)))) {
                IAudioSessionEnumerator* se = nullptr;
                if (SUCCEEDED(mgr->GetSessionEnumerator(&se))) {
                    int n = 0;
                    se->GetCount(&n);
                    for (int i = 0; i < n; ++i) {
                        IAudioSessionControl* ctl = nullptr;
                        if (FAILED(se->GetSession(i, &ctl))) continue;
                        IAudioSessionControl2* ctl2 = nullptr;
                        DWORD pid = 0;
                        if (SUCCEEDED(ctl->QueryInterface(__uuidof(IAudioSessionControl2),
                                                          reinterpret_cast<void**>(&ctl2)))) {
                            ctl2->GetProcessId(&pid);
                            ctl2->Release();
                        }
                        if (pid == GetCurrentProcessId()) {
                            ISimpleAudioVolume* vol = nullptr;
                            if (SUCCEEDED(ctl->QueryInterface(__uuidof(ISimpleAudioVolume),
                                                              reinterpret_cast<void**>(&vol)))) {
                                BOOL cur = FALSE;
                                vol->GetMute(&cur);
                                if ((cur != FALSE) != mute) vol->SetMute(mute ? TRUE : FALSE, nullptr);
                                vol->Release();
                                ++count;
                            }
                        }
                        ctl->Release();
                    }
                    se->Release();
                }
                mgr->Release();
            }
            dev->Release();
        }
        devs->Release();
    }
    en->Release();
    return count;
}

// Background thread: sessions appear when the game first plays sound (and again after a device
// change), so re-apply every few seconds.
DWORD WINAPI MuteThread(LPVOID) {
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 0;
    int lastCount = -1;
    LONG lastState = -1;
    for (;;) {
        const LONG on = InterlockedCompareExchange(&g_muteOn, 0, 0);
        const int n = MuteOwnSessions(on != 0);
        if (n != lastCount || on != lastState) {
            Log("server: audio %s (%d session(s) of this process)", on ? "muted" : "unmuted", n);
            lastCount = n;
            lastState = on;
        }
        Sleep(3000);
    }
}

void StartMuteThread() {
    if (g_muteThread) return;
    g_muteThread = true;
    HANDLE t = CreateThread(nullptr, 0, MuteThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

void OrBits(uintptr_t addr, uint32_t bits) {
    __try {
        *reinterpret_cast<volatile uint32_t*>(addr) |= bits;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void ApplyGhost(const LocalPlayer& lp) {
    if (!g_ghost || !lp.pawn) return;
    const DWORD now = GetTickCount();
    if (lp.pawn != g_invPawn || now - g_invTick > 3000) {
        const bool first = lp.pawn != g_invPawn;
        g_invPawn = lp.pawn;
        g_invTick = now;
        int32_t on = 1;
        bool ok = FunctionParmsSize(lp.pawn, L"SetInvincible") == 4 &&
                  CallFunction(lp.pawn, L"SetInvincible", &on, sizeof(on));
        if (first) Log("server: own pawn %p SetInvincible(true) -> %d", lp.pawn, ok);
    }
    // ShockPlayer.bChameleonBloodActivated: dword 0x9C8 bit 0x2 (set by 0x1EC1AE, cleared by
    // 0x1EC6B6; read by AI vision 0x2FA11F). Only touched if reflection agrees on the offset.
    static int offCham = -2;
    if (offCham == -2) {
        offCham = FindPropertyOffset(lp.pawn, "bChameleonBloodActivated");
        Log("server: bChameleonBloodActivated at %#x (%s)", offCham,
            offCham == 0x9C8 ? "using it" : "unexpected, not used");
        if (offCham != 0x9C8) offCham = -1;
    }
    if (offCham > 0) OrBits(reinterpret_cast<uintptr_t>(lp.pawn) + offCham, 0x2);
}

void CapFrameRate() {
    if (g_fpsCap <= 0) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (g_frameEnd.QuadPart) {
        const double target = 1.0 / g_fpsCap;
        const double spent = static_cast<double>(now.QuadPart - g_frameEnd.QuadPart) / g_freq.QuadPart;
        if (spent < target) {
            const DWORD ms = static_cast<DWORD>((target - spent) * 1000.0);
            if (ms > 0) Sleep(ms > 200 ? 200 : ms);
        }
        QueryPerformanceCounter(&now);
    }
    g_frameEnd = now;
}

void ServerFrame(float /*dt*/) {
    PERF_SCOPE("server");
    LocalPlayer lp = ReadLocalPlayer();
    if (lp.pawn) {
        if (!g_pawnSince) g_pawnSince = GetTickCount();
        ApplyGhost(lp);
        if (!g_resolutionDone && GetTickCount() - g_pawnSince > 3000) {
            g_resolutionDone = true;
            const std::string& r = Cfg().serverResolution;
            if (!r.empty() && r.size() < 32) {
                wchar_t cmd[64];
                swprintf_s(cmd, L"SETRES %hs", r.c_str());
                bool ok = ExecConsole(cmd);
                Log("server: %ls -> %d", cmd, ok);
            }
        }
    } else {
        g_pawnSince = 0;
    }
    CapFrameRate();
}
}  // namespace

bool ServerModeActive() { return g_active; }

void StartServerMode() {
    if (!Cfg().server) return;
    g_active = true;
    g_fpsCap = Cfg().serverFps;
    QueryPerformanceFrequency(&g_freq);
    timeBeginPeriod(1);  // 1 ms Sleep granularity for the frame cap
    AddFrameCallback(&ServerFrame);
    g_muteOn = Cfg().serverMute ? 1 : 0;
    if (Cfg().serverMute) StartMuteThread();
    Log("server: server mode on (fps cap %d, resolution '%s', mute %d)", g_fpsCap, Cfg().serverResolution.c_str(),
        Cfg().serverMute);
}

bool ServerCommand(const char* line) {
    if (strncmp(line, "server", 6) != 0) return false;
    const char* a = line + 6;
    while (*a == ' ') ++a;
    if (!g_active) {
        Log("server: not in server mode (start with -coopserver or [Net] Server=1)");
        return true;
    }
    if (strncmp(a, "fps ", 4) == 0) {
        g_fpsCap = atoi(a + 4);
        Log("server: fps cap %d", g_fpsCap);
    } else if (strncmp(a, "mute ", 5) == 0) {
        const bool on = strcmp(a + 5, "on") == 0;
        InterlockedExchange(&g_muteOn, on ? 1 : 0);
        StartMuteThread();
        Log("server: mute %s (applies within 3 s)", on ? "on" : "off");
    } else if (strncmp(a, "ghost ", 6) == 0) {
        g_ghost = strcmp(a + 6, "on") == 0;
        if (!g_ghost) {
            LocalPlayer lp = ReadLocalPlayer();
            int32_t off = 0;
            if (lp.pawn) CallFunction(lp.pawn, L"SetInvincible", &off, sizeof(off));
        }
        g_invPawn = nullptr;
        Log("server: ghost (invincible, ignored by AI) %s", g_ghost ? "on" : "off");
    } else if (strncmp(a, "res ", 4) == 0) {
        wchar_t cmd[64];
        swprintf_s(cmd, L"SETRES %hs", a + 4);
        Log("server: %ls -> %d", cmd, ExecConsole(cmd));
    } else {
        Log("server: status: fps cap %d, ghost %d, mute %ld; commands: !server fps N | mute on|off | "
            "ghost on|off | res WxH[w]",
            g_fpsCap, g_ghost, g_muteOn);
    }
    return true;
}
}  // namespace coop
