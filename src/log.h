#pragma once
#include <windows.h>
#include <string>

namespace coop {
// Opens <game dir>\coop_logs\coop_<pid>.log. Safe to call once from DllMain.
void LogInit();
// Appends one line. Written straight to the OS (survives a game crash) but not forced to disk per
// line: a per-line FlushFileBuffers cost ~18 ms on a laptop disk and stalled the game thread.
void Log(const char* fmt, ...);
// Privacy: every line goes through one sanitizer before it is written, so logs can be shared as they
// are. Folder roots (user profile, Documents, OneDrive, AppData, the game folder) become <home>, <docs>,
// <onedrive>, <appdata>, <game>; the Windows user and computer names become <user> / <pc>; SteamIDs
// become <steamid> (SteamID64, [U:1:n], STEAM_0:x:n, and the own / the host's 32-bit account ID once known); IPv4
// addresses become local / lan / x.x.x.x and IPv6 ones local / lan / x:x::x (ports are kept); a typed join host
// name becomes lan / host (LogAddAddressSecret). Lines are sanitized before they are cut to 1023 characters. In-mod display names
// (coop.ini [Net] Name) are logged on purpose.
// Registers one more value to hide (e.g. the local SteamID once Steam is up). Thread-safe.
void LogAddSecret(const char* value, const char* replacement);
// A network address for a log line: IPs as LogSanitize shows them (local / lan / x.x.x.x / x:x::x), "localhost" as
// local, a host name as lan (no dots, .local/.lan/...) or host. 0.0.0.0 and :: are kept.
std::string LogAddress(const std::string& addr);
// Registers a typed host name (join address) as a secret shown as lan / host wherever it appears later. IPs and
// localhost are ignored (patterns cover them).
void LogAddAddressSecret(const std::string& addr);
// Resolves the folders and names to hide (called by LogInit).
void LogSanitizeInit();
// The sanitizer itself (exposed for tests): returns `in` with personal details replaced.
std::string LogSanitize(const std::string& in);
// Forces the log to disk (crash watch, rare events).
void LogFlush();
// Process exit (DLL_PROCESS_DETACH): flush without taking the log lock.
void LogShutdown();

// ---- Cost measurement and crash breadcrumbs ---------------------------------------------------------
// The mod section the game thread is in ("bots: hunt", "open-all", ...), for the crash watch.
extern const char* volatile g_modSection;
// Hang breadcrumbs (2026-12-24, 3-Arcadia guest hang at game+0x866638): the last mod section entered (with the time,
// PerfNowMs), the last script function the game dispatched through ProcessRemoteFunction, and the last function the
// mod called (CallFunction). Plain stores on the game thread; read by the hang sampler.
extern const char* volatile g_lastModSection;
extern volatile double g_lastModSectionAt;
extern void* volatile g_lastScriptSelf;
extern void* volatile g_lastScriptFunc;
extern void* volatile g_lastCallObj;
extern void* volatile g_lastCallFunc;
// Installs a vectored handler that logs (rate-limited, flushed) access violations and other fatal
// exceptions raised outside this DLL, with module+RVA and the current mod section. It only logs.
void InstallCrashWatch();

struct PerfStat {
    double totalMs = 0, maxMs = 0;
    unsigned calls = 0;
    void Add(double ms) {
        totalMs += ms;
        if (ms > maxMs) maxMs = ms;
        ++calls;
    }
    void Reset() { *this = PerfStat{}; }
};
double PerfNowMs();
// Times a scope into `s` and names the mod section for the crash watch.
class PerfScope {
public:
    PerfScope(PerfStat& s, const char* section) : s_(s), prev_(g_modSection), t0_(PerfNowMs()) {
        g_modSection = section;
        g_lastModSection = section;
        g_lastModSectionAt = t0_;
    }
    ~PerfScope() {
        s_.Add(PerfNowMs() - t0_);
        g_modSection = prev_;
    }
    PerfScope(const PerfScope&) = delete;
    PerfScope& operator=(const PerfScope&) = delete;

private:
    PerfStat& s_;
    const char* prev_;
    double t0_;
};
}  // namespace coop
