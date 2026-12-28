#include "wire_policy.h"

namespace coop {
namespace {
constexpr uint8_t kToAll = 255, kToHost = 0;

struct Table {
    MsgOrigin o[256];
    Table() {
        for (auto& x : o) x = MsgOrigin::Any;
        // Host -> clients (see each module's message comments).
        for (int t : {19, 22,                                  // lease reply, loot policy
                          32, 35,                                  // ai: hit for a player, authority mode
                          65, 66, 69, 71, 73, 75,                  // save begin/chunk, host clock, New Game intro, travel, snapshot
                          80, 83, 87, 90, 91, 92, 93,              // PvP session, scores, spawn set, round, table, horde
                          112, 113, 114, 115, 116, 118, 119, 120, 121,  // enemy replication
                          128,                                     // scaling parameters
                          162, 163, 164, 165,                      // story replay, policy, note, quest
                          178, 184})                               // pull-in, sister open
            o[t] = MsgOrigin::HostOnly;
        // Clients -> host.
        for (int t : {18, 21,                    // lease request / release
                          64, 67, 68, 70, 72, 74,    // sync request, save ack, travel request, loaded, intro done, snap request
                          85, 86, 89,                // arena trail, spawn request, bad spawn
                          117, 122,                  // rep request, plasmid spawn
                          160, 161})                 // story trigger / forward
            o[t] = MsgOrigin::ClientToHost;
    }
};
const Table& T() {
    static const Table t;
    return t;
}

// Bytes of the UTF-8 sequence at s[i] that must not be shown: U+2028/2029 (line/paragraph separators), U+200E/200F,
// U+202A..202E and U+2066..2069 (bidi controls that reorder a line), U+0080..009F (C1 controls). 0 = keep.
size_t BadUtf8At(const std::string& s, size_t i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c == 0xC2 && i + 1 < s.size()) {
        const unsigned char d = static_cast<unsigned char>(s[i + 1]);
        if (d >= 0x80 && d <= 0x9F) return 2;
    }
    if (c == 0xE2 && i + 2 < s.size()) {
        const unsigned char d = static_cast<unsigned char>(s[i + 1]), e = static_cast<unsigned char>(s[i + 2]);
        if (d == 0x80 && (e == 0x8E || e == 0x8F || (e >= 0xA8 && e <= 0xAE))) return 3;
        if (d == 0x81 && e >= 0xA6 && e <= 0xA9) return 3;
    }
    return 0;
}
}  // namespace

MsgOrigin MsgOriginOf(uint8_t type) { return T().o[type]; }

RelayAction HostRouteClientMsg(uint8_t type, uint8_t to, size_t len) {
    if (len < 3 || len > 3 + kMaxModuleWirePayload) return RelayAction::Drop;
    switch (MsgOriginOf(type)) {
        case MsgOrigin::HostOnly: return RelayAction::Drop;
        case MsgOrigin::ClientToHost: return RelayAction::HostOnly;
        default: return to == kToHost ? RelayAction::HostOnly : RelayAction::Relay;
    }
}

bool ClientAcceptMsg(uint8_t type, uint8_t from, size_t len) {
    if (len < 3 || len > 3 + kMaxModuleWirePayload) return false;
    switch (MsgOriginOf(type)) {
        case MsgOrigin::HostOnly: return from == 0;
        case MsgOrigin::ClientToHost: return false;
        default: return from != kToAll;
    }
}

BudgetVerdict ChargeBudget(PeerBudget& b, uint32_t nowMs, size_t len) {
    if (nowMs - b.windowStart >= 1000) {
        const bool hard = b.msgs > kHardMsgs || b.bytes > kHardBytes;
        b.badWindows = hard ? b.badWindows + 1 : 0;
        b.windowStart = nowMs;
        b.msgs = b.bytes = b.dropped = 0;
    }
    ++b.msgs;
    b.bytes += static_cast<uint32_t>(len);
    if (b.badWindows >= kHardWindows) return BudgetVerdict::Kick;
    if (b.msgs > kBudgetMsgs || b.bytes > kBudgetBytes) {
        ++b.dropped;
        return BudgetVerdict::Drop;
    }
    return BudgetVerdict::Ok;
}

std::string CleanPeerText(const std::string& s, size_t maxBytes) {
    std::string r;
    r.reserve(s.size() < maxBytes ? s.size() : maxBytes);
    bool space = false;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        size_t bad = (c < 0x20 || c == 0x7F) ? 1 : BadUtf8At(s, i);
        if (bad || c == ' ') {
            space = !r.empty();
            i += bad ? bad : 1;
            continue;
        }
        if (space) r += ' ', space = false;
        r += static_cast<char>(c);
        ++i;
    }
    if (r.size() > maxBytes) {
        size_t cut = maxBytes;
        while (cut > 0 && (static_cast<unsigned char>(r[cut]) & 0xC0) == 0x80) --cut;
        r.resize(cut);
    }
    while (!r.empty() && r.back() == ' ') r.pop_back();
    return r;
}

std::string CleanPlayerName(const char* name, size_t n) {
    size_t len = 0;
    while (len < n && name[len]) ++len;
    std::string s;
    for (size_t i = 0; i < len; ++i)
        if (name[i] != '<' && name[i] != '>' && name[i] != '&') s += name[i];
    return CleanPeerText(s, 23);
}
}  // namespace coop

namespace coop {
std::string PlainMenuText(const std::string& s) {
    std::string r;
    r.reserve(s.size());
    for (char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c == '<' || c == '>' || c == '&') continue;
        r += (c < 0x20 || c == 0x7F) ? ' ' : ch;
    }
    return r;
}
}  // namespace coop

#include <cctype>
#include <cmath>

namespace coop {
namespace {
bool IdentChar(char c) { return isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_'; }
bool Finite(float v) { return std::isfinite(v) != 0; }
}  // namespace

bool SaneTravelUrl(const std::string& url) {
    if (url.empty() || url.size() > 200) return false;
    size_t i = 0;
    while (i < url.size() && IdentChar(url[i])) ++i;
    std::string map = url.substr(0, i);
    for (auto& c : map) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    if (map.empty() || map == "none" || map.rfind("entry", 0) == 0) return false;
    if (i < url.size() && url[i] == '#') {
        const size_t s = ++i;
        while (i < url.size() && IdentChar(url[i])) ++i;
        if (i == s) return false;
    }
    while (i < url.size()) {
        if (url[i] != '?') return false;
        const size_t s = ++i;
        while (i < url.size() && IdentChar(url[i])) ++i;
        std::string opt = url.substr(s, i - s);
        for (auto& c : opt) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        if (opt != "travel" && opt != "quiet") return false;
    }
    return true;
}

bool RejectLog::Note(uint8_t peer, uint32_t nowMs, uint32_t& pending, uint32_t everyMs) {
    ++count[peer];
    if (lastMs[peer] && nowMs - lastMs[peer] < everyMs) return false;
    lastMs[peer] = nowMs ? nowMs : 1;
    pending = count[peer];
    count[peer] = 0;
    return true;
}

float HitTotal(const HitFacts& f) {
    if (f.simple) return Finite(f.simpleAmount) && f.simpleAmount > 0.f ? f.simpleAmount : 0.f;
    float t = 0.f;
    for (int i = 0; i < f.nStim; ++i)
        if (Finite(f.stimAmount[i]) && f.stimAmount[i] > 0.f) t += f.stimAmount[i];
    return t;
}

const char* CheckPvpHit(const HitFacts& f) {
    if (!Finite(f.crit) || f.crit < 0.f || f.crit > 10.f) return "crit out of range";
    if (!Finite(f.atten) || f.atten < 0.f || f.atten > 10.f) return "attenuation out of range";
    if (f.simple) {
        if (f.simpleType >= kWireStimTypes) return "stimulus type out of range";
        if (!Finite(f.simpleAmount) || f.simpleAmount < 0.f || f.simpleAmount > kMaxStimAmount) return "damage over the cap";
        if (!Finite(f.simpleChance) || f.simpleChance < 0.f || f.simpleChance > 100.f) return "chance out of range";
    } else {
        if (f.nStim < 0 || f.nStim > 8) return "too many stimuli";
        float total = 0.f;
        for (int i = 0; i < f.nStim; ++i) {
            if (f.stimType[i] >= kWireStimTypes) return "stimulus type out of range";
            const float a = f.stimAmount[i], c = f.stimChance[i];
            if (!Finite(a) || a < 0.f || a > kMaxStimAmount) return "damage over the cap";
            if (!Finite(c) || c < 0.f || c > 100.f) return "chance out of range";
            total += a;
        }
        if (total > kMaxHitTotal) return "damage over the cap";
    }
    if (!f.sameMap) return "attacker on another map";
    if (f.attackerDeadMs > kDeadGraceMs) return "attacker dead";
    if (f.attackerKnown) {
        if (!Finite(f.distance) || f.distance > kMaxHitRange) return "out of range";
        if (f.melee && f.distance > kMeleeReach) return "melee out of reach";
    }
    return nullptr;
}

bool ChargeHitRate(HitRate& r, uint32_t nowMs, float total) {
    if (nowMs - r.windowStart >= 1000) {
        r.windowStart = nowMs;
        r.hits = r.bigHits = 0;
    }
    ++r.hits;
    if (total > kBigHit) ++r.bigHits;
    return r.hits <= kMaxHitsPerSec && r.bigHits <= kMaxBigHitsPerSec;
}

bool PlausibleCoopDamage(float delta, float crit, float atten, int hits) {
    return Finite(delta) && delta >= 0.f && delta <= kMaxCoopDelta && Finite(crit) && crit >= 0.f && crit <= 10.f &&
           Finite(atten) && atten >= 0.f && atten <= 10.f && hits >= 0 && hits <= 64;
}
}  // namespace coop

namespace coop {
bool SafeSlotTail(const wchar_t* tail) {
    if (!tail) return false;
    size_t segStart = 0, i = 0;
    bool onlyDots = true;
    for (;; ++i) {
        const wchar_t c = tail[i];
        if (i > 1024) return false;
        if (c == 0 || c == L'\\' || c == L'/') {
            const size_t len = i - segStart;
            if (len && onlyDots) return false;  // ".", "..", ". ." resolve to a parent or the same folder
            if (c == 0) return true;
            if (i == 0) return false;           // starts at a root
            segStart = i + 1;
            onlyDots = true;
            continue;
        }
        if (c < 0x20 || c == L':' || c == L'<' || c == L'>' || c == L'|' || c == L'"') return false;
        if (c != L'.' && c != L' ') onlyDots = false;
    }
}

bool LooksLikeSaveFile(const uint8_t* data, size_t size, size_t maxSize) {
    return data && size >= kMinSaveFile && size <= maxSize && data[0] == 'R' && data[1] == 'G' && data[2] == 'M' && data[3] == 'H';
}
}  // namespace coop

namespace coop {
uint8_t g_lookupPeer = 0xFF;

bool MissBudget::Over(uint8_t peer, uint32_t nowMs) const {
    if (peer == 0 || peer == 0xFF) return false;
    return nowMs - windowStart[peer] < 1000 && misses[peer] >= kLookupMissesPerSec;
}
void MissBudget::Charge(uint8_t peer, uint32_t nowMs) {
    if (peer == 0 || peer == 0xFF) return;
    if (nowMs - windowStart[peer] >= 1000) {
        windowStart[peer] = nowMs;
        misses[peer] = 0;
    }
    ++misses[peer];
}
MissBudget& LookupMissBudget() {
    static MissBudget b;
    return b;
}
}  // namespace coop

namespace coop {
uint64_t JoinPasswordTag(const std::string& password) {
    if (password.empty()) return 0;
    uint64_t h = 1469598103934665603ull;
    const std::string s = "BSMP-join-v1:" + password;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h ? h : 1;
}


int PartialTakeLeft(bool tookAll, int stackBefore, int stackNow, int invBefore, int invNow) {
    if (tookAll || stackBefore < 1 || stackBefore > kMaxPickupStack) return 0;
    if (stackNow >= 1 && stackNow < stackBefore) return stackNow;  // the game lowered the pickup's stack
    if (invBefore >= 0 && invNow > invBefore) {                      // items came in, the stack stayed as it was
        const long long left = static_cast<long long>(stackBefore) - (static_cast<long long>(invNow) - invBefore);
        return left >= 1 ? static_cast<int>(left) : -1;
    }
    return 0;
}

PickupStep JudgeLocalPickup(bool heldSent, bool paused, uint64_t pausedSince, uint64_t used, bool gone, bool waitOver) {
    if (gone) return PickupStep::Final;
    if (!heldSent && paused && pausedSince >= used && pausedSince - used < kPickupBoxPauseMs) return PickupStep::Held;
    if (waitOver && !paused) return heldSent ? PickupStep::Undo : PickupStep::Refused;
    return PickupStep::Wait;
}

std::string PickupLeftWire(const std::string& path, int left, size_t maxLen) {
    if (path.empty() || path.find('|') != std::string::npos || left < 1 || left > kMaxPickupStack) return std::string();
    std::string w = path + "|" + std::to_string(left);
    return w.size() <= maxLen ? w : std::string();
}

bool ParsePickupLeft(const std::string& wire, std::string& path, int& left) {
    const size_t bar = wire.find('|');
    if (bar == std::string::npos || bar == 0 || wire.find('|', bar + 1) != std::string::npos) return false;
    const size_t nd = wire.size() - bar - 1;
    if (nd < 1 || nd > 6) return false;
    int v = 0;
    for (size_t i = bar + 1; i < wire.size(); ++i) {
        const char c = wire[i];
        if (c < '0' || c > '9') return false;
        v = v * 10 + (c - '0');
    }
    if (v < 1 || v > kMaxPickupStack) return false;
    path = wire.substr(0, bar);
    left = v;
    return true;
}

}  // namespace coop
