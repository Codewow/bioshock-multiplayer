// Input isolation: when several copies run on one PC, only the copy whose window is in the
// foreground sees keyboard, mouse and gamepad input. The game reads input through DirectInput
// (our proxy creates it), raw input, GetAsyncKeyState/GetKeyState and XInput; each path is
// filtered while this process is in the background.
#include "input_isolation.h"

#include <windows.h>
#include <cstdio>
#include <cstring>
#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>
#include <Xinput.h>
#include <MinHook.h>
#include <deque>

#include "config.h"
#include "iat_hook.h"
#include "log.h"

namespace coop {
namespace {
bool g_enabled = false;
bool g_hooksWanted = false;          // isolation or UI capture needs the hooks
volatile LONG g_uiCapture = 0;        // multiplayer menu open: the game gets no input

bool InBackground() {
    if (!g_enabled) return false;
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    if (!fg) return true;
    GetWindowThreadProcessId(fg, &pid);
    return pid != GetCurrentProcessId();
}

// Mouse input seen while the UI has captured input (feeds the menu's cursor; the game's DirectInput
// mouse is usually exclusive, so Windows sends no WM_MOUSEMOVE).
CRITICAL_SECTION g_uiLock;
bool g_uiLockReady = false;
UiMouseInput g_uiMouse;
bool g_diMouseSeen = false;
const GUID kSysMouse = {0x6F1D2B60, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
void* g_mouseDev = nullptr;

void UiMouseAdd(long dx, long dy, long wheel, int button, int down) {
    if (!g_uiLockReady) return;
    EnterCriticalSection(&g_uiLock);
    g_uiMouse.dx += dx;
    g_uiMouse.dy += dy;
    g_uiMouse.wheel += wheel;
    if (button >= 0 && button < 3) {
        g_uiMouse.buttons[button] = down != 0;
        g_uiMouse.buttonsKnown = true;
    }
    g_uiMouse.valid = true;
    LeaveCriticalSection(&g_uiLock);
}

bool ShouldBlock() { return g_uiCapture != 0 || InBackground(); }

// --- user32 key state -----------------------------------------------------------------------------
using GetKeyState_t = SHORT(WINAPI*)(int);
GetKeyState_t g_origAsync = nullptr, g_origKey = nullptr;
SHORT WINAPI HookGetAsyncKeyState(int vk) {
    SHORT r = g_origAsync(vk);
    return ShouldBlock() ? 0 : r;
}
SHORT WINAPI HookGetKeyState(int vk) {
    SHORT r = g_origKey(vk);
    return ShouldBlock() ? 0 : r;
}

// --- raw input ------------------------------------------------------------------------------------
volatile LONG g_rawMouse = 0, g_rawMouseBtn = 0;
using GetRawInputData_t = UINT(WINAPI*)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
GetRawInputData_t g_origRaw = nullptr;
UINT WINAPI HookGetRawInputData(HRAWINPUT h, UINT cmd, LPVOID data, PUINT size, UINT header) {
    UINT r = g_origRaw(h, cmd, data, size, header);
    if (cmd == RID_INPUT && data && r != static_cast<UINT>(-1) && r >= sizeof(RAWINPUTHEADER) &&
        static_cast<RAWINPUT*>(data)->header.dwType == RIM_TYPEMOUSE) {
        InterlockedIncrement(&g_rawMouse);
        if (static_cast<RAWINPUT*>(data)->data.mouse.usButtonFlags & 0x3FF) InterlockedIncrement(&g_rawMouseBtn);
    }
    if (cmd == RID_INPUT && data && r != static_cast<UINT>(-1) && r >= sizeof(RAWINPUTHEADER) && ShouldBlock()) {
        auto* ri = static_cast<RAWINPUT*>(data);
        if (ri->header.dwType == RIM_TYPEMOUSE && g_uiCapture && !g_diMouseSeen) {
            const RAWMOUSE& m = ri->data.mouse;
            if (!(m.usFlags & MOUSE_MOVE_ABSOLUTE)) UiMouseAdd(m.lLastX, m.lLastY, 0, -1, 0);
            if (m.usButtonFlags & RI_MOUSE_WHEEL) UiMouseAdd(0, 0, static_cast<SHORT>(m.usButtonData), -1, 0);
            const USHORT f = m.usButtonFlags;
            if (f & RI_MOUSE_LEFT_BUTTON_DOWN) UiMouseAdd(0, 0, 0, 0, 1);
            if (f & RI_MOUSE_LEFT_BUTTON_UP) UiMouseAdd(0, 0, 0, 0, 0);
            if (f & RI_MOUSE_RIGHT_BUTTON_DOWN) UiMouseAdd(0, 0, 0, 1, 1);
            if (f & RI_MOUSE_RIGHT_BUTTON_UP) UiMouseAdd(0, 0, 0, 1, 0);
        }
        if (ri->header.dwType == RIM_TYPEMOUSE) {
            ri->data.mouse.lLastX = 0;
            ri->data.mouse.lLastY = 0;
            ri->data.mouse.usButtonFlags = 0;
            ri->data.mouse.usButtonData = 0;
        } else if (ri->header.dwType == RIM_TYPEKEYBOARD) {
            ri->data.keyboard.VKey = 0xFF;  // "no key": discarded by keyboard handlers
            ri->data.keyboard.MakeCode = 0;
        }
    }
    return r;
}

// --- cursor (diagnostics, 2026-12-24 hack UI clicks): does the engine confine/recentre the OS cursor? ---------------
using ClipCursor_t = BOOL(WINAPI*)(const RECT*);
using SetCursorPos_t = BOOL(WINAPI*)(int, int);
ClipCursor_t g_origClip = nullptr;
SetCursorPos_t g_origSetPos = nullptr;
volatile LONG g_clipCalls = 0, g_clipNull = 0, g_setPosCalls = 0;
RECT g_lastClip{};
BOOL WINAPI HookClipCursor(const RECT* r) {
    InterlockedIncrement(&g_clipCalls);
    if (!r) InterlockedIncrement(&g_clipNull);
    else g_lastClip = *r;
    static LONG said = 0;
    if (InterlockedIncrement(&said) <= 12)
        Log("input: engine ClipCursor(%s%ld,%ld-%ld,%ld)", r ? "" : "null ", r ? r->left : 0, r ? r->top : 0, r ? r->right : 0, r ? r->bottom : 0);
    return g_origClip(r);
}
BOOL WINAPI HookSetCursorPos(int x, int y) {
    InterlockedIncrement(&g_setPosCalls);
    return g_origSetPos(x, y);
}

// --- XInput (imported by ordinal, so hook the export itself) ---------------------------------------
using XInputGetState_t = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
XInputGetState_t g_origXState = nullptr;
DWORD WINAPI HookXInputGetState(DWORD user, XINPUT_STATE* st) {
    if (Cfg().disableGamepad) return ERROR_DEVICE_NOT_CONNECTED;
    DWORD r = g_origXState(user, st);
    if (r == ERROR_SUCCESS && st && ShouldBlock()) ZeroMemory(&st->Gamepad, sizeof(st->Gamepad));
    return r;
}

// --- DirectInput devices --------------------------------------------------------------------------
using GetDeviceState_t = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, DWORD, LPVOID);
using GetDeviceData_t = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);
using CreateDevice_t = HRESULT(STDMETHODCALLTYPE*)(IDirectInput8W*, REFGUID, LPDIRECTINPUTDEVICE8W*, LPUNKNOWN);
GetDeviceState_t g_origState = nullptr;
GetDeviceData_t g_origData = nullptr;
CreateDevice_t g_origCreate = nullptr;

// ---- test injection (InputDebugCommand) ----
void* g_kbdDev = nullptr;
volatile LONG g_injMouseBtn = -1, g_injMousePolls = 0, g_injKey = -1, g_injKeyPolls = 0;
volatile LONG g_injMousePhase = 0, g_injKeyPhase = 0;
volatile LONG g_injDx = 0, g_injDy = 0;  // one relative move, on the next mouse read (state reads)
struct InjEvent {
    int dev;  // 0 mouse, 1 keyboard
    DWORD ofs, data, due;
};
CRITICAL_SECTION g_injLock;
bool g_injLockReady = false;
std::deque<InjEvent> g_injQueue;
void QueueEvent(int devKind, DWORD ofs, DWORD data, DWORD delayMs) {
    if (!g_injLockReady) return;
    EnterCriticalSection(&g_injLock);
    g_injQueue.push_back({devKind, ofs, data, GetTickCount() + delayMs});
    LeaveCriticalSection(&g_injLock);
}
bool PopDueEvent(void* dev, InjEvent& out) {
    if (!g_injLockReady) return false;
    const int kind = dev == g_mouseDev ? 0 : dev == g_kbdDev ? 1 : -1;
    if (kind < 0) return false;
    bool got = false;
    EnterCriticalSection(&g_injLock);
    for (auto it = g_injQueue.begin(); it != g_injQueue.end(); ++it)
        if (it->dev == kind) {  // in order per device
            if (static_cast<LONG>(GetTickCount() - it->due) >= 0) {
                out = *it;
                g_injQueue.erase(it);
                got = true;
            }
            break;
        }
    LeaveCriticalSection(&g_injLock);
    return got;
}  // buffered: 0 idle, 1 press sent, 2 release due
volatile LONG g_stMouseState = 0, g_stMouseData = 0, g_stKbdState = 0, g_stKbdData = 0, g_stOtherState = 0, g_stOtherData = 0;
volatile LONG g_stMouseDataEvents = 0, g_stMouseBtnEvents = 0, g_stMouseStateBtn = 0;

void LearnDevice(IDirectInputDevice8W* dev);
HRESULT STDMETHODCALLTYPE HookGetDeviceState(IDirectInputDevice8W* dev, DWORD cb, LPVOID data) {
    if (dev != g_mouseDev && dev != g_kbdDev) LearnDevice(dev);
    HRESULT hr = g_origState(dev, cb, data);
    if (dev == g_mouseDev) {
        InterlockedIncrement(&g_stMouseState);
        if (SUCCEEDED(hr) && data && cb >= sizeof(DIMOUSESTATE) && (static_cast<const DIMOUSESTATE*>(data)->rgbButtons[0] & 0x80))
            InterlockedIncrement(&g_stMouseStateBtn);
    } else if (cb == 256) {
        g_kbdDev = dev;
        InterlockedIncrement(&g_stKbdState);
    } else {
        InterlockedIncrement(&g_stOtherState);
    }
    if (SUCCEEDED(hr) && data && g_uiCapture && dev == g_mouseDev &&
        (cb == sizeof(DIMOUSESTATE) || cb == sizeof(DIMOUSESTATE2))) {
        const auto* ms = static_cast<const DIMOUSESTATE*>(data);
        g_diMouseSeen = true;
        UiMouseAdd(ms->lX, ms->lY, ms->lZ, -1, 0);
        for (int b = 0; b < 3; ++b) UiMouseAdd(0, 0, 0, b, (ms->rgbButtons[b] & 0x80) != 0);
    }
    if (SUCCEEDED(hr) && data && ShouldBlock()) {
        ZeroMemory(data, cb);
        if (cb == sizeof(DIJOYSTATE) || cb == sizeof(DIJOYSTATE2)) {
            // Centre POV hats (-1 = centred); axes report 0 which games treat as a range edge only
            // if they use unsigned ranges, BioShock uses XInput for pads so this is a fallback.
            auto* js = static_cast<DIJOYSTATE*>(data);
            for (auto& pov : js->rgdwPOV) pov = static_cast<DWORD>(-1);
        }
    }
    if (SUCCEEDED(hr) && data) {  // test injection, after the blocking above
        if (dev == g_mouseDev && (g_injDx || g_injDy) && cb >= sizeof(DIMOUSESTATE)) {
            static_cast<DIMOUSESTATE*>(data)->lX += InterlockedExchange(&g_injDx, 0);
            static_cast<DIMOUSESTATE*>(data)->lY += InterlockedExchange(&g_injDy, 0);
        }
        if (dev == g_mouseDev && g_injMousePolls > 0 && g_injMouseBtn >= 0 && cb >= sizeof(DIMOUSESTATE)) {
            static_cast<DIMOUSESTATE*>(data)->rgbButtons[g_injMouseBtn] = 0x80;
            InterlockedDecrement(&g_injMousePolls);
        }
        if (dev == g_kbdDev && cb == 256 && g_injKeyPolls > 0 && g_injKey >= 0 && g_injKey < 256) {
            static_cast<BYTE*>(data)[g_injKey] = 0x80;
            InterlockedDecrement(&g_injKeyPolls);
        }
    }
    return hr;
}

// The game reads devices other than the ones CreateDevice handed out for GUID_SysMouse / GUID_SysKeyboard (they were
// never read, 2026-12-24): learn each read device's type once (GetDeviceInfo, DI8DEVTYPE_MOUSE 0x12 / KEYBOARD 0x13).
void LearnDevice(IDirectInputDevice8W* dev) {
    static void* known[8] = {};
    for (void* k : known)
        if (k == dev) return;
    for (auto& k : known)
        if (!k) {
            k = dev;
            break;
        }
    DIDEVICEINSTANCEW di{};
    di.dwSize = sizeof(di);
    if (FAILED(dev->GetDeviceInfo(&di))) return;
    const BYTE type = static_cast<BYTE>(di.dwDevType & 0xFF);
    if (type == DI8DEVTYPE_MOUSE && g_mouseDev != dev) {
        Log("input: the game reads mouse device %p (was %p)", dev, g_mouseDev);
        g_mouseDev = dev;
    } else if (type == DI8DEVTYPE_KEYBOARD && g_kbdDev != dev) {
        Log("input: the game reads keyboard device %p (was %p)", dev, g_kbdDev);
        g_kbdDev = dev;
    }
}

HRESULT STDMETHODCALLTYPE HookGetDeviceData(IDirectInputDevice8W* dev, DWORD cb, LPDIDEVICEOBJECTDATA buf,
                                            LPDWORD inOut, DWORD flags) {
    const DWORD cap = inOut ? *inOut : 0;
    if (dev != g_mouseDev && dev != g_kbdDev) LearnDevice(dev);
    HRESULT hr = g_origData(dev, cb, buf, inOut, flags);
    if (dev == g_mouseDev) {
        InterlockedIncrement(&g_stMouseData);
        if (SUCCEEDED(hr) && inOut && buf && cb >= 16)
            for (DWORD i = 0; i < *inOut; ++i) {
                const auto* e = reinterpret_cast<const DIDEVICEOBJECTDATA*>(reinterpret_cast<const BYTE*>(buf) + i * cb);
                InterlockedIncrement(&g_stMouseDataEvents);
                if (e->dwOfs >= 12 && e->dwOfs <= 15) InterlockedIncrement(&g_stMouseBtnEvents);
            }
    } else if (dev == g_kbdDev) {
        InterlockedIncrement(&g_stKbdData);
    } else {
        InterlockedIncrement(&g_stOtherData);
    }
    if (SUCCEEDED(hr) && inOut && buf && g_uiCapture && dev == g_mouseDev && cb >= 16) {
        // Buffered mouse events: dwOfs = DIMOFS_X/Y/Z/BUTTONn, dwData = delta or 0x80 when pressed.
        g_diMouseSeen = true;
        for (DWORD i = 0; i < *inOut; ++i) {
            const auto* e = reinterpret_cast<const DIDEVICEOBJECTDATA*>(reinterpret_cast<const BYTE*>(buf) + i * cb);
            const long v = static_cast<long>(e->dwData);
            switch (e->dwOfs) {
                case 0:  /* DIMOFS_X */ UiMouseAdd(v, 0, 0, -1, 0); break;
                case 4:  /* DIMOFS_Y */ UiMouseAdd(0, v, 0, -1, 0); break;
                case 8:  /* DIMOFS_Z */ UiMouseAdd(0, 0, v, -1, 0); break;
                case 12: /* DIMOFS_BUTTON0 */ UiMouseAdd(0, 0, 0, 0, (v & 0x80) != 0); break;
                case 13: /* DIMOFS_BUTTON1 */ UiMouseAdd(0, 0, 0, 1, (v & 0x80) != 0); break;
                case 14: /* DIMOFS_BUTTON2 */ UiMouseAdd(0, 0, 0, 2, (v & 0x80) != 0); break;
                default: break;
            }
        }
    }
    // Drain the buffer as usual but report no events while in the background / UI capture.
    if (SUCCEEDED(hr) && inOut && ShouldBlock() && !(flags & DIGDD_PEEK)) *inOut = 0;
    // Test injection into buffered reads (the game reads one event per call, in a loop): queued events, each
    // handed out once its time is due. In the background the device may not be acquired (the read fails): a due
    // injected event still gets through.
    if (inOut && buf && cb >= 16 && cap > 0 && !(flags & DIGDD_PEEK)) {
        InjEvent ev{};
        if (PopDueEvent(dev, ev)) {
            if (FAILED(hr)) {
                *inOut = 0;
                hr = DI_OK;
            }
            if (*inOut < cap) {
                auto* e = reinterpret_cast<DIDEVICEOBJECTDATA*>(reinterpret_cast<BYTE*>(buf) + (*inOut) * cb);
                ZeroMemory(e, cb);
                e->dwOfs = ev.ofs;
                e->dwData = ev.data;
                e->dwTimeStamp = GetTickCount();
                ++*inOut;
            }
        }
    }
    return hr;
}

// SetDataFormat tells the devices apart (the game reads devices other than the ones CreateDevice returned for
// GUID_SysMouse/GUID_SysKeyboard: 2026-12-24 "!input stats" counted every read as "other").
using SetDataFormat_t = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, LPCDIDATAFORMAT);
SetDataFormat_t g_origFormat = nullptr;
HRESULT STDMETHODCALLTYPE HookSetDataFormat(IDirectInputDevice8W* dev, LPCDIDATAFORMAT f) {
    HRESULT hr = g_origFormat(dev, f);
    if (SUCCEEDED(hr) && f) {
        if (f->dwDataSize == 256) {
            if (g_kbdDev != dev) Log("input: keyboard device %p (SetDataFormat 256 bytes)", dev);
            g_kbdDev = dev;
        } else if (f->dwDataSize == sizeof(DIMOUSESTATE) || f->dwDataSize == sizeof(DIMOUSESTATE2)) {
            if (g_mouseDev != dev) Log("input: mouse device %p (SetDataFormat %lu bytes)", dev, f->dwDataSize);
            g_mouseDev = dev;
        }
    }
    return hr;
}
bool g_deviceHooked = false;
HRESULT STDMETHODCALLTYPE HookCreateDevice(IDirectInput8W* di, REFGUID guid, LPDIRECTINPUTDEVICE8W* out,
                                           LPUNKNOWN outer) {
    HRESULT hr = g_origCreate(di, guid, out, outer);
    static const GUID kSysKeyboard = {0x6F1D2B61, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
    if (SUCCEEDED(hr) && out && *out && IsEqualGUID(guid, kSysKeyboard)) {
        g_kbdDev = *out;
        Log("input: system keyboard device %p", g_kbdDev);
    }
    if (SUCCEEDED(hr) && out && *out && IsEqualGUID(guid, kSysMouse)) {
        g_mouseDev = *out;
        Log("input: system mouse device %p", g_mouseDev);
    }
    if (SUCCEEDED(hr) && out && *out && !g_deviceHooked) {
        g_deviceHooked = true;
        void** vt = *reinterpret_cast<void***>(*out);
        // IDirectInputDevice8: 9 = GetDeviceState, 10 = GetDeviceData (shared by all devices).
        bool ok = MH_CreateHook(vt[9], reinterpret_cast<void*>(&HookGetDeviceState),
                                reinterpret_cast<void**>(&g_origState)) == MH_OK &&
                  MH_CreateHook(vt[10], reinterpret_cast<void*>(&HookGetDeviceData),
                                reinterpret_cast<void**>(&g_origData)) == MH_OK &&
                  MH_EnableHook(vt[9]) == MH_OK && MH_EnableHook(vt[10]) == MH_OK;
        if (MH_CreateHook(vt[11], reinterpret_cast<void*>(&HookSetDataFormat), reinterpret_cast<void**>(&g_origFormat)) == MH_OK)
            MH_EnableHook(vt[11]);
        Log("input: DirectInput device hooks %s", ok ? "installed" : "FAILED");
    }
    return hr;
}
}  // namespace

void InstallInputIsolation() {
    InitializeCriticalSection(&g_uiLock);
    g_uiLockReady = true;
    g_enabled = Cfg().allowMultipleInstances && !Cfg().backgroundInput;
    // The overlay's multiplayer menu also needs the hooks (to keep input away from the game while
    // it is open); they pass everything through otherwise.
    g_hooksWanted = g_enabled || Cfg().overlayEnabled;
    if (!g_hooksWanted) return;
    MH_STATUS s = MH_Initialize();
    if (s != MH_OK && s != MH_ERROR_ALREADY_INITIALIZED) {
        Log("input: MH_Initialize failed (%d)", s);
        g_enabled = false;
        g_hooksWanted = false;
        return;
    }
    HMODULE exe = GetModuleHandleW(nullptr);
    g_origAsync = reinterpret_cast<GetKeyState_t>(
        HookIat(exe, "USER32.dll", "GetAsyncKeyState", reinterpret_cast<void*>(&HookGetAsyncKeyState)));
    g_origKey = reinterpret_cast<GetKeyState_t>(
        HookIat(exe, "USER32.dll", "GetKeyState", reinterpret_cast<void*>(&HookGetKeyState)));
    g_origRaw = reinterpret_cast<GetRawInputData_t>(
        HookIat(exe, "USER32.dll", "GetRawInputData", reinterpret_cast<void*>(&HookGetRawInputData)));
    g_origClip = reinterpret_cast<ClipCursor_t>(HookIat(exe, "USER32.dll", "ClipCursor", reinterpret_cast<void*>(&HookClipCursor)));
    g_origSetPos = reinterpret_cast<SetCursorPos_t>(HookIat(exe, "USER32.dll", "SetCursorPos", reinterpret_cast<void*>(&HookSetCursorPos)));
    Log("input: hooks on, isolation=%d (async=%d key=%d raw=%d)", g_enabled, g_origAsync != nullptr, g_origKey != nullptr,
        g_origRaw != nullptr);
}

void InstallXInputIsolation() {
    static bool done = false;
    if (done || (!g_hooksWanted && !Cfg().disableGamepad)) return;
    done = true;
    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) return;
    // Not in DllMain: loading a DLL under the loader lock can deadlock.
    HMODULE x = GetModuleHandleW(L"xinput1_3.dll");
    if (!x) x = LoadLibraryW(L"xinput1_3.dll");
    void* fn = x ? reinterpret_cast<void*>(GetProcAddress(x, "XInputGetState")) : nullptr;
    bool ok = fn && MH_CreateHook(fn, reinterpret_cast<void*>(&HookXInputGetState),
                                  reinterpret_cast<void**>(&g_origXState)) == MH_OK &&
              MH_EnableHook(fn) == MH_OK;
    Log("input: XInput isolation %s", ok ? "on" : "FAILED");
}

void OnDirectInputCreated(void* directInput8) {
    if (!g_hooksWanted || !directInput8 || g_origCreate) return;
    void** vt = *reinterpret_cast<void***>(directInput8);
    // IDirectInput8: 3 = CreateDevice.
    if (MH_CreateHook(vt[3], reinterpret_cast<void*>(&HookCreateDevice), reinterpret_cast<void**>(&g_origCreate)) ==
            MH_OK &&
        MH_EnableHook(vt[3]) == MH_OK)
        Log("input: hooked IDirectInput8::CreateDevice");
    else
        Log("input: could not hook CreateDevice");
}

void SetUiInputCapture(bool on) {
    if ((g_uiCapture != 0) == on) return;
    InterlockedExchange(&g_uiCapture, on ? 1 : 0);
    if (g_uiLockReady) {
        EnterCriticalSection(&g_uiLock);
        g_uiMouse = UiMouseInput{};
        LeaveCriticalSection(&g_uiLock);
    }
    Log("input: UI capture %s (hooks %s)", on ? "on" : "off", g_hooksWanted ? "installed" : "NOT installed");
}

bool UiInputCaptured() { return g_uiCapture != 0; }

void InjectMouseEdge(int button, bool down) {
    if (!g_injLockReady) {
        InitializeCriticalSection(&g_injLock);
        g_injLockReady = true;
    }
    QueueEvent(0, 12 + (button & 3), down ? 0x80 : 0, 0);
}

void InjectMouseClick(int button, unsigned holdMs) {
    if (!g_injLockReady) {
        InitializeCriticalSection(&g_injLock);
        g_injLockReady = true;
    }
    QueueEvent(0, 12 + (button & 3), 0x80, 0);
    QueueEvent(0, 12 + (button & 3), 0, holdMs);  // real milliseconds: game time runs faster during a guest catch-up
}

void InputDebugCommand(const char* a) {
    while (*a == ' ') ++a;
    if (!g_injLockReady) {
        InitializeCriticalSection(&g_injLock);
        g_injLockReady = true;
    }
    if (!strncmp(a, "inject ", 7)) {
        // inject mouse<0-2> [holdMs] | move dx dy | key <scancodeHex> [holdMs]: queued DirectInput events (each
        // delivered on the game's next read of that device; moves split into steps of at most 40 counts, 10 ms apart)
        const char* w = a + 7;
        int hold = 120;
        if (!strncmp(w, "mouse", 5)) {
            const int b = w[5] >= '0' && w[5] <= '2' ? w[5] - '0' : 0;
            sscanf_s(w + 6, "%d", &hold);
            QueueEvent(0, 12 + b, 0x80, 0);
            QueueEvent(0, 12 + b, 0, static_cast<DWORD>(hold));
            Log("input: TEST inject mouse button %d, held %d ms (mouse device %p)", b, hold, g_mouseDev);
        } else if (!strncmp(w, "move ", 5)) {
            long dx = 0, dy = 0;
            sscanf_s(w + 5, "%ld %ld", &dx, &dy);
            DWORD t = 0;
            while (dx || dy) {
                const long sx = dx > 40 ? 40 : dx < -40 ? -40 : dx, sy = dy > 40 ? 40 : dy < -40 ? -40 : dy;
                if (sx) QueueEvent(0, 0, static_cast<DWORD>(sx), t);
                if (sy) QueueEvent(0, 4, static_cast<DWORD>(sy), t);
                dx -= sx, dy -= sy, t += 10;
            }
            Log("input: TEST inject mouse move (mouse device %p)", g_mouseDev);
        } else if (!strncmp(w, "key ", 4)) {
            unsigned sc = 0;
            sscanf_s(w + 4, "%x %d", &sc, &hold);
            QueueEvent(1, sc & 0xFF, 0x80, 0);
            QueueEvent(1, sc & 0xFF, 0, static_cast<DWORD>(hold));
            Log("input: TEST inject key scancode 0x%02x, held %d ms (keyboard device %p)", sc & 0xFF, hold, g_kbdDev);
        }
    } else {
        Log("input: stats: mouse %p state reads %ld (button 0 down in %ld), buffered reads %ld (%ld events, %ld button events); "
            "keyboard %p state %ld buffered %ld; other state %ld buffered %ld; isolation %d, background %d, UI capture %ld",
            g_mouseDev, g_stMouseState, g_stMouseStateBtn, g_stMouseData, g_stMouseDataEvents, g_stMouseBtnEvents, g_kbdDev, g_stKbdState,
            g_stKbdData, g_stOtherState, g_stOtherData, g_enabled, InBackground(), g_uiCapture);
        RECT c{};
        GetClipCursor(&c);
        POINT pt{};
        GetCursorPos(&pt);
        Log("input: cursor: engine ClipCursor calls %ld (%ld null, last %ld,%ld-%ld,%ld), SetCursorPos calls %ld; clip now %ld,%ld-%ld,%ld; "
            "OS cursor %ld,%ld; raw mouse packets %ld (%ld with buttons)", g_clipCalls, g_clipNull, g_lastClip.left, g_lastClip.top,
            g_lastClip.right, g_lastClip.bottom, g_setPosCalls, c.left, c.top, c.right, c.bottom, pt.x, pt.y, g_rawMouse, g_rawMouseBtn);
    }
}

UiMouseInput TakeUiMouseInput() {
    UiMouseInput r;
    if (!g_uiLockReady) return r;
    EnterCriticalSection(&g_uiLock);
    r = g_uiMouse;
    g_uiMouse.dx = g_uiMouse.dy = g_uiMouse.wheel = 0;
    g_uiMouse.valid = false;  // buttons keep their last state
    LeaveCriticalSection(&g_uiLock);
    return r;
}
}  // namespace coop
