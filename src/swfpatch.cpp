// Runtime pausePC.swf patch (see swfpatch.h). The recipe in pause_patch.inc says, per operation, which original tag it
// replaces or follows and how to build its bytes: segments that copy part of an original tag, or our own literal bytes.
#include "swfpatch.h"

#include <cstdio>
#include <cstring>

#include "generated/pause_patch.inc"

namespace coop {
namespace {
struct TagPos {
    size_t start, end;  // full tag: header + body
};

void Why(std::string* why, const char* fmt, unsigned a = 0, unsigned b = 0) {
    if (!why) return;
    char buf[200];
    snprintf(buf, sizeof(buf), fmt, a, b);
    *why = buf;
}
}  // namespace

uint32_t SwfCrc32(const uint8_t* p, size_t n) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = true;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

uint32_t PausePatchHash() {
    using namespace pausepatch;
    uint32_t h = 0x9E3779B9u;
    h = h * 31 + SwfCrc32(kLiteralBytes, sizeof(kLiteralBytes));
    h = h * 31 + SwfCrc32(reinterpret_cast<const uint8_t*>(kSegs), sizeof(kSegs));
    for (const Op& op : kOps) h = h * 31 + op.tagIndex * 2 + (op.replace ? 1 : 0) + op.firstSeg * 7 + op.segCount;
    return h;
}

bool ApplyPausePatch(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, std::string* why) {
    using namespace pausepatch;
    out.clear();
    if (in.size() != kOrigFileLength || in.size() < 32 || memcmp(in.data(), "FWS", 3) != 0) {
        Why(why, "pausePC.swf is %u bytes / not uncompressed (expected %u)", static_cast<unsigned>(in.size()), kOrigFileLength);
        return false;
    }
    const size_t rectBytes = (5 + (in[8] >> 3) * 4 + 7) / 8;
    size_t p = 8 + rectBytes + 4;
    std::vector<TagPos> tags;
    tags.reserve(kOrigTagCount);
    while (p + 2 <= in.size()) {
        const uint16_t cl = static_cast<uint16_t>(in[p] | (in[p + 1] << 8));
        size_t q = p + 2, len = cl & 0x3F;
        if (len == 0x3F) {
            if (q + 4 > in.size()) return Why(why, "pausePC.swf: truncated tag header"), false;
            len = in[q] | (in[q + 1] << 8) | (in[q + 2] << 16) | (static_cast<size_t>(in[q + 3]) << 24);
            q += 4;
        }
        if (q + len > in.size()) return Why(why, "pausePC.swf: truncated tag"), false;
        tags.push_back({p, q + len});
        p = q + len;
        if ((cl >> 6) == 0) break;
    }
    if (tags.size() != kOrigTagCount) {
        Why(why, "pausePC.swf has %u tags (expected %u)", static_cast<unsigned>(tags.size()), kOrigTagCount);
        return false;
    }
    // Every tag the patch copies from or is anchored to must be exactly the analysed one.
    for (const Guard& g : kGuards) {
        if (g.tagIndex >= tags.size()) return Why(why, "pause patch: guard tag %u out of range", g.tagIndex), false;
        const TagPos& t = tags[g.tagIndex];
        if (t.end - t.start != g.len || SwfCrc32(in.data() + t.start, t.end - t.start) != g.crc) {
            Why(why, "pausePC.swf tag %u differs from the analysed version", g.tagIndex);
            return false;
        }
    }
    // Validate the whole recipe before building anything.
    const size_t nSegs = sizeof(kSegs) / sizeof(kSegs[0]);
    for (const Op& op : kOps) {
        if (op.tagIndex >= tags.size() || op.firstSeg + op.segCount > nSegs)
            return Why(why, "pause patch: bad operation at tag %u", op.tagIndex), false;
        for (uint32_t k = 0; k < op.segCount; ++k) {
            const Seg& s = kSegs[op.firstSeg + k];
            if (s.src == kLiteral) {
                if (s.off + s.len > sizeof(kLiteralBytes)) return Why(why, "pause patch: bad literal segment"), false;
                continue;
            }
            bool guarded = false;
            for (const Guard& g : kGuards) guarded |= g.tagIndex == s.src;
            if (!guarded || s.src >= tags.size() || s.off + s.len > tags[s.src].end - tags[s.src].start)
                return Why(why, "pause patch: bad copy segment from tag %u", s.src), false;
        }
    }
    auto emit = [&](const Op& op) {
        for (uint32_t k = 0; k < op.segCount; ++k) {
            const Seg& s = kSegs[op.firstSeg + k];
            const uint8_t* from = s.src == kLiteral ? kLiteralBytes + s.off : in.data() + tags[s.src].start + s.off;
            out.insert(out.end(), from, from + s.len);
        }
    };
    out.reserve(in.size() + 64 * 1024);
    out.assign(in.begin(), in.begin() + tags[0].start);
    for (uint32_t i = 0; i < tags.size(); ++i) {
        bool replaced = false;
        for (const Op& op : kOps)
            if (op.tagIndex == i && op.replace && !replaced) {
                emit(op);
                replaced = true;
            }
        if (!replaced) out.insert(out.end(), in.begin() + tags[i].start, in.begin() + tags[i].end);
        for (const Op& op : kOps)
            if (op.tagIndex == i && !op.replace) emit(op);
    }
    const uint32_t total = static_cast<uint32_t>(out.size());
    memcpy(out.data() + 4, &total, 4);
    return true;
}
}  // namespace coop
