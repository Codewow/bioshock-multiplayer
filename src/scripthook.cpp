#include "scripthook.h"

#include <windows.h>
#include <MinHook.h>
#include <vector>

#include "engine.h"
#include "log.h"

namespace coop {
namespace {
constexpr uintptr_t kRvaProcessRemoteFunction = 0x55D7C0;
constexpr int kSlotProcessRemoteFunction = 6;

using PRF_t = int(__thiscall*)(void* self, void* func, void* parms, void* stack);
PRF_t g_orig = nullptr;
struct Entry {
    void* func;
    ScriptHookFn fn;
    bool always;  // also called while ScopedNoScriptHooks is alive
};
std::vector<Entry> g_entries;  // tiny; linear scan on the hot path
int g_suppress = 0;
DWORD g_gameThread = 0;

int __fastcall Hook(void* self, void* /*edx*/, void* func, void* parms, void* stack) {
    g_lastScriptSelf = self;
    g_lastScriptFunc = func;
    if (func && !g_entries.empty() && GetCurrentThreadId() == g_gameThread) {
        bool block = false;
        for (size_t i = 0; i < g_entries.size(); ++i) {
            if (g_entries[i].func != func) continue;
            if (g_suppress != 0 && !g_entries[i].always) continue;
            __try {
                block |= g_entries[i].fn(self, func, parms);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                Log("scripthook: exception in callback for %p", func);
            }
        }
        if (block) return 1;
    }
    return g_orig(self, func, parms, stack);
}
}  // namespace

bool ScriptHookInstalled() { return g_orig != nullptr; }
bool ScriptHooksSuppressed() { return g_suppress > 0; }
ScopedNoScriptHooks::ScopedNoScriptHooks() { ++g_suppress; }
ScopedNoScriptHooks::~ScopedNoScriptHooks() { --g_suppress; }

void HookScriptFunction(void* ufunction, ScriptHookFn fn) { HookScriptFunctionEx(ufunction, fn, false); }

void HookScriptFunctionEx(void* ufunction, ScriptHookFn fn, bool evenWhenSuppressed) {
    if (!ufunction || !fn) return;
    for (auto& e : g_entries)
        if (e.func == ufunction && e.fn == fn) return;
    g_entries.push_back({ufunction, fn, evenWhenSuppressed});
}

void UnhookScriptFunction(void* ufunction, ScriptHookFn fn) {
    for (size_t i = 0; i < g_entries.size(); ++i) {
        if (g_entries[i].func == ufunction && g_entries[i].fn == fn) {
            g_entries.erase(g_entries.begin() + i);
            return;
        }
    }
}

bool EnsureScriptHook() {
    if (g_orig) return true;
    static bool failed = false;
    if (failed) return false;
    LocalPlayer p = ReadLocalPlayer();
    if (!p.controller || !p.pawn) return false;
    g_gameThread = GetCurrentThreadId();
    void* expected = reinterpret_cast<void*>(ExeBase() + kRvaProcessRemoteFunction);
    void* slotPawn = (*reinterpret_cast<void***>(p.pawn))[kSlotProcessRemoteFunction];
    void* slotPc = (*reinterpret_cast<void***>(p.controller))[kSlotProcessRemoteFunction];
    failed = true;
    if (slotPawn != expected || slotPc != expected) {
        Log("scripthook: not hooking (pawn slot6=%p, pc slot6=%p, expected %p)", slotPawn, slotPc, expected);
        return false;
    }
    MH_STATUS st = MH_Initialize();
    if ((st == MH_OK || st == MH_ERROR_ALREADY_INITIALIZED) &&
        MH_CreateHook(expected, reinterpret_cast<void*>(&Hook), reinterpret_cast<void**>(&g_orig)) == MH_OK &&
        MH_EnableHook(expected) == MH_OK) {
        Log("scripthook: installed on ProcessRemoteFunction %p", expected);
        failed = false;
        return true;
    }
    g_orig = nullptr;
    Log("scripthook: could not install");
    return false;
}
}  // namespace coop
