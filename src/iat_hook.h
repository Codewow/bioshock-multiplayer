#pragma once
#include <windows.h>

namespace coop {
// Replaces module's import of dll!func with `replacement`. Returns the original pointer or nullptr.
void* HookIat(HMODULE module, const char* dll, const char* func, void* replacement);
}  // namespace coop
