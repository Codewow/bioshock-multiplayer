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
