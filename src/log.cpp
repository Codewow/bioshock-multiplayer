#include "steamstats.h"
#include <cstring>
#include "log.h"

#include <windows.h>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

#include "perf.h"

namespace coop {
namespace {
HANDLE g_file = INVALID_HANDLE_VALUE;
CRITICAL_SECTION g_lock;
bool g_ready = false;
// Disk flushes happen on a background thread (once a second when something was written, at once on
// warnings/errors), never on the game thread: FlushFileBuffers can take ~18 ms on a laptop disk.
// WriteFile alone already hands each line to the OS, so a game crash loses nothing; the flush only
// matters for a system crash or power loss. The crash watch and shutdown flush synchronously.
HANDLE g_flushEvent = nullptr;
volatile LONG g_dirty = 0;

DWORD WINAPI FlushThread(LPVOID) {
    for (;;) {
        WaitForSingleObject(g_flushEvent, 1000);
        if (InterlockedExchange(&g_dirty, 0) && g_file != INVALID_HANDLE_VALUE) FlushFileBuffers(g_file);
    }
}

// Lines worth having on disk at once.
bool Urgent(const char* msg) {
    return strstr(msg, "WARNING") || strstr(msg, "exception") || strstr(msg, "error") || strstr(msg, "ERROR") ||
           strstr(msg, "crash") || strstr(msg, "hang:") || strstr(msg, "HITCH");
}
}  // namespace

void LogInit() {
    InitializeCriticalSection(&g_lock);
    LogSanitizeInit();  // before the first line: every line is sanitized (log.h)
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir(exe);
    dir = dir.substr(0, dir.find_last_of(L"\\/")) + L"\\coop_logs";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring path = dir + L"\\coop_" + std::to_wstring(GetCurrentProcessId()) + L".log";
    g_file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
    g_flushEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (g_flushEvent)
        if (HANDLE t = CreateThread(nullptr, 0, FlushThread, nullptr, 0, nullptr)) CloseHandle(t);
    g_ready = true;
}

void Log(const char* fmt, ...) {
    if (!g_ready) return;
    PERF_SCOPE("log");
    // Format the whole line first: it is sanitized before it is cut, so a cut never leaves half of a path, name, IP
    // or SteamID that the sanitizer would no longer recognise.
    char small[1024];
    std::string msg;
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    const int need = vsnprintf(small, sizeof(small), fmt, ap);
    va_end(ap);
    if (need >= static_cast<int>(sizeof(small))) {
        msg.resize(static_cast<size_t>(need < (64 << 10) ? need : (64 << 10)) + 1);
        vsnprintf(msg.data(), msg.size(), fmt, ap2);
        msg.resize(msg.size() - 1);
    } else {
        msg = need > 0 ? small : "";
    }
    va_end(ap2);
    // Privacy: user folders, user/computer names, SteamIDs and IPs never reach the file (log.h).
    std::string clean = LogSanitize(msg);
    if (clean.size() > 1023) clean.resize(1023);
    // A cheat run never writes achievements. Only the mod's own format text counts: a peer's name or path containing
    // "CHEAT" in a logged line must not block this player's achievements (security, 2026-12-27).
    if (strstr(fmt, "CHEAT")) SteamStatsNoteTesting("logged CHEAT");

    SYSTEMTIME t;
    GetLocalTime(&t);
    char line[1200];
    int n = snprintf(line, sizeof(line), "[%02d:%02d:%02d.%03d][tid %lu] %s\r\n", t.wHour, t.wMinute,
                     t.wSecond, t.wMilliseconds, GetCurrentThreadId(), clean.c_str());
    if (n < 0) return;
    if (n > static_cast<int>(sizeof(line)) - 1) n = sizeof(line) - 1;

    EnterCriticalSection(&g_lock);
    if (g_file != INVALID_HANDLE_VALUE) {
        DWORD w;
        WriteFile(g_file, line, static_cast<DWORD>(n), &w, nullptr);
    }
    OutputDebugStringA(line);
    LeaveCriticalSection(&g_lock);
    InterlockedExchange(&g_dirty, 1);
    if (g_flushEvent && Urgent(clean.c_str())) SetEvent(g_flushEvent);
}

void LogFlush() {
    if (!g_ready) return;
    EnterCriticalSection(&g_lock);
    if (g_file != INVALID_HANDLE_VALUE) FlushFileBuffers(g_file);
    LeaveCriticalSection(&g_lock);
}

// Process exit: other threads are already gone and may have died holding g_lock, so no lock here.
void LogShutdown() {
    if (g_ready && g_file != INVALID_HANDLE_VALUE) FlushFileBuffers(g_file);
}

const char* volatile g_modSection = nullptr;
const char* volatile g_lastModSection = nullptr;
volatile double g_lastModSectionAt = 0;
void* volatile g_lastScriptSelf = nullptr;
void* volatile g_lastScriptFunc = nullptr;
void* volatile g_lastCallObj = nullptr;
void* volatile g_lastCallFunc = nullptr;

double PerfNowMs() {
    static LARGE_INTEGER freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

namespace {
volatile LONG g_crashLogs = 0;
HMODULE g_self = nullptr;

void ModuleOf(void* addr, char* out, size_t n, uintptr_t& rva) {
    HMODULE m = nullptr;
    rva = reinterpret_cast<uintptr_t>(addr);
    out[0] = 0;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCSTR>(addr), &m) ||
        !m) {
        snprintf(out, n, "?");
        return;
    }
    char path[MAX_PATH];
    const DWORD len = GetModuleFileNameA(m, path, MAX_PATH);
    const char* base = path;
    for (DWORD i = 0; i < len; ++i)
        if (path[i] == '\\' || path[i] == '/') base = path + i + 1;
    snprintf(out, n, "%s", len ? base : "?");
    rva -= reinterpret_cast<uintptr_t>(m);
}

LONG CALLBACK CrashWatch(PEXCEPTION_POINTERS ep) {
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_STACK_OVERFLOW && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_PRIV_INSTRUCTION && code != 0xC0000374 /*heap*/)
        return EXCEPTION_CONTINUE_SEARCH;
    void* at = ep->ExceptionRecord->ExceptionAddress;
    HMODULE m = nullptr;
    // Our own guarded reads (SafeRead/Rd) fault on purpose: not interesting.
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCSTR>(at), &m) &&
        m == g_self)
        return EXCEPTION_CONTINUE_SEARCH;
    if (InterlockedIncrement(&g_crashLogs) > 25) return EXCEPTION_CONTINUE_SEARCH;
    char mod[MAX_PATH];
    uintptr_t rva = 0;
    ModuleOf(at, mod, sizeof(mod), rva);
    const ULONG_PTR* info = ep->ExceptionRecord->ExceptionInformation;
    const char* section = g_modSection;
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2)
        Log("crash-watch: exception %08lx at %p (%s+0x%x) %s %p, mod section '%s' (may be caught later)", code, at,
            mod, static_cast<unsigned>(rva), info[0] == 0 ? "reading" : info[0] == 1 ? "writing" : "executing",
            reinterpret_cast<void*>(info[1]), section ? section : "-");
    else
        Log("crash-watch: exception %08lx at %p (%s+0x%x), mod section '%s' (may be caught later)", code, at, mod,
            static_cast<unsigned>(rva), section ? section : "-");
    LogFlush();
    return EXCEPTION_CONTINUE_SEARCH;
}
}  // namespace

void InstallCrashWatch() {
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCSTR>(&InstallCrashWatch), &g_self);
    if (AddVectoredExceptionHandler(0, &CrashWatch)) Log("crash-watch: on (fatal exceptions outside the mod are logged)");
}
}  // namespace coop
