// BioShockCoop proxy DLL entry point (loaded by BioshockHD.exe as dinput8.dll).
#include "steamstats.h"
#include <windows.h>
#include "config.h"
#include "engine.h"
#include "frontend.h"
#include "instance.h"
#include "input_isolation.h"
#include "log.h"
#include "perf.h"
#include "profile.h"
#include "session.h"

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        coop::LogInit();
        HMODULE exe = GetModuleHandleW(nullptr);
        coop::Log("BioShockCoop loaded. pid=%lu exe base=%p", GetCurrentProcessId(), exe);
        coop::InstallCrashWatch();
        coop::LoadConfig();
        coop::perf::Init();  // [Perf]: frame times, hitches, mod cost, net, memory
        // The exe's imports are bound before our DllMain runs and before the exe's
        // entry point, so IAT patches here take effect before the game creates its mutex.
        coop::InstallMultiInstanceHooks();
        coop::InstallBackgroundHooks();
        coop::InstallSteamStatsGuard();
        coop::InstallInputIsolation();
        coop::InstallProfileRedirect();
        coop::InstallFrontEndRedirect();
        coop::StartWindowTagger();
        coop::StartEngineBootstrap();
        coop::StartSession();
    }
    if (reason == DLL_PROCESS_DETACH) coop::LogShutdown();  // shutdown: last lines to disk
    return TRUE;
}
