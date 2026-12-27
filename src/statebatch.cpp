#include "statebatch.h"

#include <cmath>
#include <cstring>

namespace coop {
namespace {
template <typename T>
void Put(std::vector<uint8_t>& o, const T& v) {
    const size_t at = o.size();
    o.resize(at + sizeof(T));
    memcpy(o.data() + at, &v, sizeof(T));
}
template <typename T>
bool Get(const uint8_t* d, size_t len, size_t& at, T& v) {
    if (at > len || len - at < sizeof(T)) return false;
    memcpy(&v, d + at, sizeof(T));
    at += sizeof(T);
    return true;
}
void PutStr(std::vector<uint8_t>& o, const std::string& s, size_t max) {
    const size_t n = s.size() < max ? s.size() : max;
    o.push_back(static_cast<uint8_t>(n));
    o.insert(o.end(), s.begin(), s.begin() + static_cast<std::ptrdiff_t>(n));
}
bool GetStr(const uint8_t* d, size_t len, size_t& at, size_t max, std::string& s) {
    uint8_t n = 0;
    if (!Get(d, len, at, n) || n > max || len - at < n) return false;
    s.assign(reinterpret_cast<const char*>(d + at), n);
    at += n;
    return true;
}
}  // namespace

int16_t PackVelocity(float v) {
    if (!(v == v)) return 0;  // NaN
    const float r = roundf(v);
    return static_cast<int16_t>(r > 32767.f ? 32767.f : r < -32767.f ? -32767.f : r);
}

size_t StateEntrySize(const CompactState& e) {
    size_t n = kStateEntryBytes;
    if (e.hasInfo) {
        n += 2 + (e.name.size() < kStateNameMax ? e.name.size() : kStateNameMax);
        n += e.map.size() < kStateMapMax ? e.map.size() : kStateMapMax;
    }
    return n;
}

bool EncodeStateBatch(const std::vector<CompactState>& in, size_t* next, std::vector<uint8_t>& out, size_t maxBytes) {
    out.clear();
    if (*next >= in.size() || 2 + StateEntrySize(in[*next]) > maxBytes) return false;
    out.push_back(kStateBatchType);
    out.push_back(0);
    uint8_t count = 0;
    while (*next < in.size() && count < 255 && out.size() + StateEntrySize(in[*next]) <= maxBytes) {
        const CompactState& e = in[*next];
        out.push_back(e.id);
        out.push_back(e.hasInfo ? 1 : 0);
        Put(out, e.x), Put(out, e.y), Put(out, e.z);
        Put(out, e.pitch), Put(out, e.yaw), Put(out, e.roll);
        out.push_back(e.physics);
        Put(out, e.vx), Put(out, e.vy), Put(out, e.vz);
        out.push_back(e.flags);
        if (e.hasInfo) {
            PutStr(out, e.name, kStateNameMax);
            PutStr(out, e.map, kStateMapMax);
        }
        ++count;
        ++*next;
    }
    out[1] = count;
    return true;
}

bool DecodeStateBatch(const uint8_t* d, size_t len, std::vector<CompactState>& out) {
    out.clear();
    if (!d || len < 2 || d[0] != kStateBatchType) return false;
    const uint8_t count = d[1];
    size_t at = 2;
    for (uint8_t i = 0; i < count; ++i) {
        CompactState e;
        uint8_t bits = 0;
        if (!Get(d, len, at, e.id) || !Get(d, len, at, bits) || (bits & ~1u) || !Get(d, len, at, e.x) ||
            !Get(d, len, at, e.y) || !Get(d, len, at, e.z) || !Get(d, len, at, e.pitch) || !Get(d, len, at, e.yaw) ||
            !Get(d, len, at, e.roll) || !Get(d, len, at, e.physics) || !Get(d, len, at, e.vx) || !Get(d, len, at, e.vy) ||
            !Get(d, len, at, e.vz) || !Get(d, len, at, e.flags)) {
            out.clear();
            return false;
        }
        if (!std::isfinite(e.x) || !std::isfinite(e.y) || !std::isfinite(e.z) || e.id == 255) {
            out.clear();
            return false;
        }
        e.hasInfo = bits & 1;
        if (e.hasInfo && (!GetStr(d, len, at, kStateNameMax, e.name) || !GetStr(d, len, at, kStateMapMax, e.map))) {
            out.clear();
            return false;
        }
        out.push_back(std::move(e));
    }
    if (at != len) {
        out.clear();
        return false;
    }
    return true;
}

uint32_t StateMinIntervalMs(bool sameMap, float dist2) {
    if (!sameMap) return 245;
    if (dist2 > kStateFarDist * kStateFarDist) return 95;
    return 45;
}
}  // namespace coop
