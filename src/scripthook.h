#pragma once
// Shared hook on AActor::ProcessRemoteFunction (0x55D7C0): every script function that runs on an
// Actor passes through it with parameters already evaluated (re/m4_world_objects.md section 4).
// Modules register UFunction* filters; the callback can block the call.
namespace coop {
// Callback: self = the actor, func = UFunction*, parms = evaluated parameters (UProperty offsets).
// Return true to BLOCK the original function (its out-parms/return stay zero).
using ScriptHookFn = bool (*)(void* self, void* func, void* parms);

// Game thread. Installs the inline hook once a player exists (validated against vtable slot 6 of
// the player pawn and controller). Safe to call every frame; returns true once installed.
bool EnsureScriptHook();
bool ScriptHookInstalled();

// Game thread. Adds a callback for one UFunction (find it with FindFunctionObject on an instance,
// or FindFunctionByPath). Several callbacks per function are allowed; all run, any can block.
void HookScriptFunction(void* ufunction, ScriptHookFn fn);
// Same; with evenWhenSuppressed the callback also runs inside ScopedNoScriptHooks (story.cpp must
// see script starts caused by other modules' replays). Such a callback decides for itself.
void HookScriptFunctionEx(void* ufunction, ScriptHookFn fn, bool evenWhenSuppressed);
void UnhookScriptFunction(void* ufunction, ScriptHookFn fn);

// While alive, callbacks are not called (use it when replaying a remote event locally so the
// replay is not sent back out). Game thread only; nests.
struct ScopedNoScriptHooks {
    ScopedNoScriptHooks();
    ~ScopedNoScriptHooks();
};
bool ScriptHooksSuppressed();
}  // namespace coop
