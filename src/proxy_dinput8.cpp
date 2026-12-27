// Forwards the real dinput8.dll exports so the game keeps working with our proxy in place.
#include <windows.h>
#include <unknwn.h>
#include <string>
#include "input_isolation.h"
#include "log.h"

namespace {
HMODULE g_real = nullptr;

FARPROC Real(const char* name) {
    if (!g_real) {
        wchar_t sys[MAX_PATH];
        GetSystemDirectoryW(sys, MAX_PATH);  // 32-bit process -> SysWOW64 via redirection
        std::wstring path = std::wstring(sys) + L"\\dinput8.dll";
        g_real = LoadLibraryW(path.c_str());
        if (!g_real) {
            coop::Log("FATAL: could not load system dinput8.dll (err %lu)", GetLastError());
            return nullptr;
        }
    }
    return GetProcAddress(g_real, name);
}
}  // namespace

extern "C" {
HRESULT WINAPI DirectInput8Create(HINSTANCE hinst, DWORD ver, REFIID riid, LPVOID* out, IUnknown* outer) {
    using Fn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, IUnknown*);
    auto fn = reinterpret_cast<Fn>(Real("DirectInput8Create"));
    if (!fn) return E_FAIL;
    HRESULT hr = fn(hinst, ver, riid, out, outer);
    if (SUCCEEDED(hr) && out && *out) coop::OnDirectInputCreated(*out);
    return hr;
}
HRESULT WINAPI DllCanUnloadNow() {
    using Fn = HRESULT(WINAPI*)();
    auto fn = reinterpret_cast<Fn>(Real("DllCanUnloadNow"));
    return fn ? fn() : S_FALSE;
}
HRESULT WINAPI DllGetClassObject(REFCLSID a, REFIID b, LPVOID* c) {
    using Fn = HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*);
    auto fn = reinterpret_cast<Fn>(Real("DllGetClassObject"));
    return fn ? fn(a, b, c) : E_FAIL;
}
HRESULT WINAPI DllRegisterServer() {
    using Fn = HRESULT(WINAPI*)();
    auto fn = reinterpret_cast<Fn>(Real("DllRegisterServer"));
    return fn ? fn() : E_FAIL;
}
HRESULT WINAPI DllUnregisterServer() {
    using Fn = HRESULT(WINAPI*)();
    auto fn = reinterpret_cast<Fn>(Real("DllUnregisterServer"));
    return fn ? fn() : E_FAIL;
}
}
