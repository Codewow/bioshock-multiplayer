#pragma once
// Runtime patch of the front-end movie (pausePC.swf), see src/generated/pause_patch.inc and re/swf/coop_patch.py.
// No game or engine dependencies (built into the offline test program too).
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace coop {
// Builds the patched movie from the player's own original `in`. The repo ships no game bytes: every new or changed
// tag is rebuilt from copies of the original's tags (each source tag length + CRC32 checked first) and our own
// literal bytes. Returns false (and the reason in *why) if `in` is not the analysed version; `out` is then unusable
// and the caller serves the original movie.
bool ApplyPausePatch(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, std::string* why);
// Identifies this version of the patch (cache key, failure counter).
uint32_t PausePatchHash();
uint32_t SwfCrc32(const uint8_t* p, size_t n);
}  // namespace coop
