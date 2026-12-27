#pragma once
#include <cstdint>

namespace coop {
// IDA-style pattern ("55 8B EC ?? ..."). Searches the exe's .text section.
// Returns the address of the first match or 0; `count` (optional) receives the number of matches.
uintptr_t FindPattern(const char* pattern, int* count = nullptr);

// For abs32 signatures: reads the 32-bit absolute address stored at match + offset.
uintptr_t ResolveAbs32(const char* pattern, int offset);
}  // namespace coop
