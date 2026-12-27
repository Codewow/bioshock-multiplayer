#include "sigscan.h"

#include <windows.h>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace coop {
namespace {
struct Range {
    const uint8_t* begin = nullptr;
    size_t size = 0;
};

Range TextSection() {
    auto base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (memcmp(sec->Name, ".text", 5) == 0) return {base + sec->VirtualAddress, sec->Misc.VirtualSize};
    }
    return {};
}

// Parses "AA ?? BB" into bytes + mask (mask 0 = wildcard).
void Parse(const char* p, std::vector<uint8_t>& bytes, std::vector<uint8_t>& mask) {
    while (*p) {
        if (*p == ' ') { ++p; continue; }
        if (*p == '?') {
            bytes.push_back(0); mask.push_back(0);
            while (*p == '?') ++p;
            continue;
        }
        char hex[3] = {p[0], p[1], 0};
        bytes.push_back(static_cast<uint8_t>(strtoul(hex, nullptr, 16)));
        mask.push_back(1);
        p += 2;
    }
}
}  // namespace

uintptr_t FindPattern(const char* pattern, int* count) {
    static Range text = TextSection();
    std::vector<uint8_t> bytes, mask;
    Parse(pattern, bytes, mask);
    if (count) *count = 0;
    if (!text.begin || bytes.empty() || bytes.size() > text.size) return 0;

    uintptr_t first = 0;
    const size_t n = bytes.size();
    const size_t last = text.size - n;
    for (size_t i = 0; i <= last; ++i) {
        if (text.begin[i] != bytes[0]) continue;  // first byte is never a wildcard in our patterns
        size_t j = 1;
        for (; j < n; ++j) {
            if (mask[j] && text.begin[i + j] != bytes[j]) break;
        }
        if (j == n) {
            if (!first) first = reinterpret_cast<uintptr_t>(text.begin + i);
            if (!count) return first;
            ++*count;
        }
    }
    return first;
}

uintptr_t ResolveAbs32(const char* pattern, int offset) {
    uintptr_t m = FindPattern(pattern);
    return m ? *reinterpret_cast<uint32_t*>(m + offset) : 0;
}
}  // namespace coop
