#include "instance.h"

#include <windows.h>
#include <string>
#include "config.h"
#include "iat_hook.h"
#include "log.h"

namespace coop {
namespace {
constexpr wchar_t kMutexTagW[] = L"BioshockHD_Bioshock1_IsRunning";
constexpr char kMutexTagA[] = "BioshockHD_Bioshock1_IsRunning";

using CreateMutexW_t = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, BOOL, LPCWSTR);
using CreateMutexA_t = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, BOOL, LPCSTR);
CreateMutexW_t g_origW = nullptr;
CreateMutexA_t g_origA = nullptr;

HANDLE WINAPI HookCreateMutexW(LPSECURITY_ATTRIBUTES sa, BOOL owner, LPCWSTR name) {
    if (name && wcsstr(name, kMutexTagW)) {
        std::wstring unique = std::wstring(name) + L"_" + std::to_wstring(GetCurrentProcessId());
        Log("single-instance mutex renamed for testing (W)");
        return g_origW(sa, owner, unique.c_str());
    }
    return g_origW(sa, owner, name);
}

HANDLE WINAPI HookCreateMutexA(LPSECURITY_ATTRIBUTES sa, BOOL owner, LPCSTR name) {
    if (name && strstr(name, kMutexTagA)) {
        std::string unique = std::string(name) + "_" + std::to_string(GetCurrentProcessId());
        Log("single-instance mutex renamed for testing (A)");
        return g_origA(sa, owner, unique.c_str());
    }
    return g_origA(sa, owner, name);
}

// Unreal's startup scans for existing "<Game>Unreal<Window>" windows and quits if it finds
// another instance's window. Skip windows owned by other processes so each copy sees only its own.
using FindWindowExW_t = HWND(WINAPI*)(HWND, HWND, LPCWSTR, LPCWSTR);
using FindWindowExA_t = HWND(WINAPI*)(HWND, HWND, LPCSTR, LPCSTR);
FindWindowExW_t g_origFindW = nullptr;
FindWindowExA_t g_origFindA = nullptr;

bool IsForeign(HWND h) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    return pid != GetCurrentProcessId();
}

bool IsStringArg(const void* p) { return p && !IS_INTRESOURCE(p); }

HWND WINAPI HookFindWindowExW(HWND parent, HWND after, LPCWSTR cls, LPCWSTR title) {
    HWND h = g_origFindW(parent, after, cls, title);
    if (!IsStringArg(cls) || !wcsstr(cls, L"Unreal")) return h;
    while (h && IsForeign(h)) h = g_origFindW(parent, h, cls, title);
    return h;
}

HWND WINAPI HookFindWindowExA(HWND parent, HWND after, LPCSTR cls, LPCSTR title) {
    HWND h = g_origFindA(parent, after, cls, title);
    if (!IsStringArg(cls) || !strstr(cls, "Unreal")) return h;
    while (h && IsForeign(h)) h = g_origFindA(parent, h, cls, title);
    return h;
}

BOOL CALLBACK FindOurWindow(HWND hwnd, LPARAM out) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(hwnd) && !GetWindow(hwnd, GW_OWNER)) {
        *reinterpret_cast<HWND*>(out) = hwnd;
        return FALSE;
    }
    return TRUE;
}

// The game rewrites its title after startup, so keep re-applying the tag for the process lifetime.
DWORD WINAPI TaggerThread(LPVOID) {
    bool logged = false;
    for (;;) {
        HWND hwnd = nullptr;
        EnumWindows(FindOurWindow, reinterpret_cast<LPARAM>(&hwnd));
        if (hwnd) {
            wchar_t title[256] = {};
            GetWindowTextW(hwnd, title, 256);
            if (title[0] && !wcsstr(title, L"[coop")) {
                std::wstring t = std::wstring(title) + L" [coop pid " + std::to_wstring(GetCurrentProcessId()) + L"]";
                SetWindowTextW(hwnd, t.c_str());
                if (!logged) { Log("window tagged"); logged = true; }
            }
        }
        Sleep(1000);
    }
}

// -coopbackground: test copies run behind the user's windows and never take the foreground.
using CreateWindowExW_t = HWND(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
using CreateWindowExA_t = HWND(WINAPI*)(DWORD, LPCSTR, LPCSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
using ShowWindow_t = BOOL(WINAPI*)(HWND, int);
using SetWindowPos_t = BOOL(WINAPI*)(HWND, HWND, int, int, int, int, UINT);
CreateWindowExW_t g_origCwW = nullptr;
CreateWindowExA_t g_origCwA = nullptr;
ShowWindow_t g_origShow = nullptr;
SetWindowPos_t g_origSwp = nullptr;
int g_bgBlocked = 0;
int NoActivateCmd(int cmd) {
    switch (cmd) {
        case SW_SHOWNORMAL: case SW_SHOWDEFAULT: case SW_RESTORE: return SW_SHOWNOACTIVATE;
        case SW_SHOW: return SW_SHOWNA;
        case SW_SHOWMAXIMIZED: return SW_SHOWNOACTIVATE;
        case SW_SHOWMINIMIZED: return SW_SHOWMINNOACTIVE;
        default: return cmd;
    }
}
void ShowNoActivate(HWND h, DWORD style) {
    if (h && (style & WS_VISIBLE) && g_origShow) g_origShow(h, SW_SHOWNOACTIVATE);
}
// The engine stops ticking for good when it hears it lost the focus before the overlay's own filter (RunUnfocused,
// overlay.cpp) is in place: a host whose launch foreground was handed back at 0.3 s stayed on the "Saving..." screen
// of the join sync with its level time stopped (2026-12-24, twice). Each top-level window gets the same filter at once.
struct EarlySub {
    HWND h;
    WNDPROC orig;
};
EarlySub g_early[8] = {};
LRESULT CALLBACK EarlyFilterProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    WNDPROC orig = nullptr;
    for (auto& e : g_early)
        if (e.h == h) orig = e.orig;
    const bool deactivate = (msg == WM_ACTIVATEAPP && !wp) || (msg == WM_ACTIVATE && LOWORD(wp) == WA_INACTIVE) ||
                            msg == WM_KILLFOCUS || (msg == WM_NCACTIVATE && !wp);
    if (deactivate && Cfg().runUnfocused) {
        if (msg == WM_NCACTIVATE) return DefWindowProcW(h, msg, wp, lp);
        return 0;
    }
    return orig ? CallWindowProcW(orig, h, msg, wp, lp) : DefWindowProcW(h, msg, wp, lp);
}
void SubclassEarly(HWND h, DWORD style) {
    if (!h || (style & WS_CHILD)) return;
    for (auto& e : g_early)
        if (!e.h) {
            e.h = h;
            e.orig = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(h, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&EarlyFilterProc)));
            Log("background: window %p: focus-loss filter from creation", h);
            return;
        }
}
HWND WINAPI HookCreateWindowExW(DWORD ex, LPCWSTR cls, LPCWSTR name, DWORD style, int x, int y, int w, int hgt, HWND parent, HMENU menu,
                                HINSTANCE inst, LPVOID param) {
    const bool top = !(style & WS_CHILD);
    HWND h = g_origCwW(ex, cls, name, top ? style & ~WS_VISIBLE : style, x, y, w, hgt, parent, menu, inst, param);
    if (top) SubclassEarly(h, style);
    if (top) ShowNoActivate(h, style);
    return h;
}
HWND WINAPI HookCreateWindowExA(DWORD ex, LPCSTR cls, LPCSTR name, DWORD style, int x, int y, int w, int hgt, HWND parent, HMENU menu,
                                HINSTANCE inst, LPVOID param) {
    const bool top = !(style & WS_CHILD);
    HWND h = g_origCwA(ex, cls, name, top ? style & ~WS_VISIBLE : style, x, y, w, hgt, parent, menu, inst, param);
    if (top) SubclassEarly(h, style);
    if (top) ShowNoActivate(h, style);
    return h;
}
BOOL WINAPI HookShowWindow(HWND h, int cmd) { return g_origShow(h, NoActivateCmd(cmd)); }
BOOL WINAPI HookSetForegroundWindow(HWND) {
    if (g_bgBlocked++ < 3) Log("background: SetForegroundWindow ignored (-coopbackground)");
    return TRUE;
}
HWND WINAPI HookSetActiveWindow(HWND) { return GetActiveWindow(); }
// SetFocus on a window whose top-level window is not active activates that window (the 2026-12-24 launch still took
// the foreground with only the calls above hooked): only allowed while this copy already has the foreground.
using SetFocus_t = HWND(WINAPI*)(HWND);
SetFocus_t g_origFocus = nullptr;
HWND WINAPI HookSetFocus(HWND h) {
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
    if (pid == GetCurrentProcessId()) return g_origFocus(h);
    static int said = 0;
    if (said++ < 3) Log("background: SetFocus ignored while in the background (-coopbackground)");
    return GetFocus();
}
using SetWindowPlacement_t = BOOL(WINAPI*)(HWND, const WINDOWPLACEMENT*);
SetWindowPlacement_t g_origPlace = nullptr;
BOOL WINAPI HookSetWindowPlacement(HWND h, const WINDOWPLACEMENT* wp) {
    if (!wp) return g_origPlace(h, wp);
    WINDOWPLACEMENT c = *wp;
    c.showCmd = static_cast<UINT>(NoActivateCmd(static_cast<int>(c.showCmd)));
    return g_origPlace(h, &c);
}
BOOL WINAPI HookBringWindowToTop(HWND) { return TRUE; }
BOOL WINAPI HookSetWindowPos(HWND h, HWND after, int x, int y, int cx, int cy, UINT f) {
    if (after == HWND_TOP || after == HWND_TOPMOST) f |= SWP_NOZORDER;  // stay where the test scripts put it
    return g_origSwp(h, after == HWND_TOPMOST ? HWND_NOTOPMOST : after, x, y, cx, cy, f | SWP_NOACTIVATE);
}
// The hooks above did not stop every launch from taking the foreground (2026-12-24: a guest still became the
// foreground window, through a call outside the exe's imports). For the first 3 minutes after the start, a copy that
// finds itself in front hands the foreground back to the window that had it when this copy started (allowed: the
// foreground process may set the foreground). Its own windows are never brought forward.
HWND g_userFg = nullptr;
bool OwnWindow(HWND h) {
    DWORD pid = 0;
    if (h) GetWindowThreadProcessId(h, &pid);
    return pid == GetCurrentProcessId();
}
DWORD WINAPI ForegroundGuardThread(LPVOID) {
    const ULONGLONG start = GetTickCount64();
    int handed = 0;
    while (GetTickCount64() - start < 180000) {
        Sleep(100);
        HWND fg = GetForegroundWindow();
        if (!g_userFg || OwnWindow(g_userFg) || !IsWindow(g_userFg)) {  // learn the user's window while it is in front
            if (fg && !OwnWindow(fg)) g_userFg = fg;
            continue;
        }
        if (fg && !OwnWindow(fg)) {
            g_userFg = fg;
            continue;
        }
        if (fg && OwnWindow(fg)) {
            const BOOL ok = SetForegroundWindow(g_userFg);  // the real one (the IAT hook is the exe's only)
            if (handed++ < 5) Log("background: this copy took the foreground at %.1f s: handed back to the previous window -> %d",
                                  (GetTickCount64() - start) / 1000.0, ok);
            Sleep(500);
        }
    }
    return 0;
}
}  // namespace

void InstallBackgroundHooks() {
    if (!Cfg().background) return;
    HMODULE exe = GetModuleHandleW(nullptr);
    g_origCwW = reinterpret_cast<CreateWindowExW_t>(HookIat(exe, "USER32.dll", "CreateWindowExW", reinterpret_cast<void*>(&HookCreateWindowExW)));
    g_origCwA = reinterpret_cast<CreateWindowExA_t>(HookIat(exe, "USER32.dll", "CreateWindowExA", reinterpret_cast<void*>(&HookCreateWindowExA)));
    g_origShow = reinterpret_cast<ShowWindow_t>(HookIat(exe, "USER32.dll", "ShowWindow", reinterpret_cast<void*>(&HookShowWindow)));
    g_origSwp = reinterpret_cast<SetWindowPos_t>(HookIat(exe, "USER32.dll", "SetWindowPos", reinterpret_cast<void*>(&HookSetWindowPos)));
    const bool fg = HookIat(exe, "USER32.dll", "SetForegroundWindow", reinterpret_cast<void*>(&HookSetForegroundWindow)) != nullptr;
    const bool act = HookIat(exe, "USER32.dll", "SetActiveWindow", reinterpret_cast<void*>(&HookSetActiveWindow)) != nullptr;
    const bool btt = HookIat(exe, "USER32.dll", "BringWindowToTop", reinterpret_cast<void*>(&HookBringWindowToTop)) != nullptr;
    g_origFocus = reinterpret_cast<SetFocus_t>(HookIat(exe, "USER32.dll", "SetFocus", reinterpret_cast<void*>(&HookSetFocus)));
    g_origPlace = reinterpret_cast<SetWindowPlacement_t>(
        HookIat(exe, "USER32.dll", "SetWindowPlacement", reinterpret_cast<void*>(&HookSetWindowPlacement)));
    Log("background: -coopbackground: window hooks CreateWindowEx %d/%d ShowWindow %d SetWindowPos %d SetForegroundWindow %d "
        "SetActiveWindow %d BringWindowToTop %d SetFocus %d SetWindowPlacement %d", g_origCwW != nullptr, g_origCwA != nullptr,
        g_origShow != nullptr, g_origSwp != nullptr, fg, act, btt, g_origFocus != nullptr, g_origPlace != nullptr);
    if (!g_origCwW) g_origCwW = &CreateWindowExW;
    if (!g_origCwA) g_origCwA = &CreateWindowExA;
    if (!g_origShow) g_origShow = &ShowWindow;
    if (!g_origSwp) g_origSwp = &SetWindowPos;
    if (!g_origFocus) g_origFocus = &SetFocus;
    if (!g_origPlace) g_origPlace = &SetWindowPlacement;
    g_userFg = GetForegroundWindow();
    if (HANDLE t = CreateThread(nullptr, 0, ForegroundGuardThread, nullptr, 0, nullptr)) CloseHandle(t);
}

void InstallMultiInstanceHooks() {
    if (!Cfg().allowMultipleInstances) return;
    HMODULE exe = GetModuleHandleW(nullptr);
    g_origW = reinterpret_cast<CreateMutexW_t>(
        HookIat(exe, "KERNEL32.dll", "CreateMutexW", reinterpret_cast<void*>(&HookCreateMutexW)));
    g_origA = reinterpret_cast<CreateMutexA_t>(
        HookIat(exe, "KERNEL32.dll", "CreateMutexA", reinterpret_cast<void*>(&HookCreateMutexA)));
    if (!g_origW) g_origW = &CreateMutexW;
    if (!g_origA) g_origA = &CreateMutexA;
    g_origFindW = reinterpret_cast<FindWindowExW_t>(
        HookIat(exe, "USER32.dll", "FindWindowExW", reinterpret_cast<void*>(&HookFindWindowExW)));
    g_origFindA = reinterpret_cast<FindWindowExA_t>(
        HookIat(exe, "USER32.dll", "FindWindowExA", reinterpret_cast<void*>(&HookFindWindowExA)));
    if (!g_origFindW) g_origFindW = &FindWindowExW;
    if (!g_origFindA) g_origFindA = &FindWindowExA;
}

void StartWindowTagger() {
    if (!Cfg().tagWindowTitle) return;
    HANDLE t = CreateThread(nullptr, 0, TaggerThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}
}  // namespace coop
