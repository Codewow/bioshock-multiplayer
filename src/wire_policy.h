#pragma once
// Who may send which module message, per-peer receive budgets and peer text cleaning (security, 2026-12-27).
// Pure code (no engine, no network): unit-tested in tests/coop_tests.cpp.
//
// The host relays client messages (net.cpp). Without a policy a guest could send a host-only message (a travel order,
// a save, a story replay, a loadout snapshot) to kToAll and every other guest would run it as if the host had sent it.
#include <cstddef>
#include <cstdint>
#include <string>

namespace coop {
enum class MsgOrigin : uint8_t {
    Any,           // any player to any player (world events, combat, PvP claims checked by their handlers)
    HostOnly,      // only player 0 sends it; the host never relays one that a client sent
    ClientToHost,  // clients send it to the host only; the host never relays it
};
MsgOrigin MsgOriginOf(uint8_t type);

// Largest packet either side accepts (the biggest real one is a module message: 3 + 1000 bytes).
constexpr size_t kMaxWirePacket = 4096;
constexpr size_t kMaxModuleWirePayload = 1000;

// Host: what to do with a module message a client sent ([type][from][to][payload]).
enum class RelayAction : uint8_t { Drop, HostOnly, Relay };
RelayAction HostRouteClientMsg(uint8_t type, uint8_t to, size_t len);
// Client: a module message that came from the host connection, with the sender id the host stamped into it.
bool ClientAcceptMsg(uint8_t type, uint8_t from, size_t len);

// Per-peer receive budget on the host (one-second window). Cheap: two compares and two adds per packet.
struct PeerBudget {
    uint32_t windowStart = 0, msgs = 0, bytes = 0;
    uint32_t dropped = 0;  // in this window
    uint32_t badWindows = 0;  // windows in a row over the hard limit
};
constexpr uint32_t kBudgetMsgs = 600, kBudgetBytes = 384u << 10;  // per second; normal play is < 150 msgs/s
constexpr uint32_t kHardMsgs = 2400, kHardBytes = 1536u << 10;   // over this for kHardWindows windows: disconnect
constexpr uint32_t kHardWindows = 3;
enum class BudgetVerdict : uint8_t { Ok, Drop, Kick };
BudgetVerdict ChargeBudget(PeerBudget& b, uint32_t nowMs, size_t len);

// Peer-supplied text for display and logs: control characters (C0, DEL, C1, U+2028/2029, bidi overrides) become
// spaces, runs of spaces collapse, cut at maxBytes on a UTF-8 boundary. Never empty unless the input is.
std::string CleanPeerText(const std::string& s, size_t maxBytes);
// A player name from the wire (HelloMsg/StateMsg name[24]): CleanPeerText, then `<>&` removed (menu markup).
std::string CleanPlayerName(const char* name, size_t n);
// Text for a row of the game's own (Flash) menu: `<`, `>` and `&` removed, control characters become spaces;
// spacing is kept (rows indent with spaces).
std::string PlainMenuText(const std::string& s);

// A level change URL from the wire: "Map[#StartLabel][?TRAVEL][?quiet]" only (map and label: letters, digits, - _),
// never Entry, None or an empty map. Other URL options are refused.
bool SaneTravelUrl(const std::string& url);

// Maps keyed by peer-sent strings stay bounded: past `cap` entries the map is emptied (they are only caches or
// de-duplication stamps, rebuilt on demand).
template <typename Map>
inline void CapMap(Map& m, size_t cap) {
    if (m.size() >= cap) m.clear();
}

// The part of a save-slot path after the slot folder (as the game builds it from names inside a received save):
// relative, no drive or stream (':'), no '.'/'..' style parts, no characters Windows forbids except the wildcards
// a folder listing uses.
bool SafeSlotTail(const wchar_t* tail);

// Object lookups by a path a peer sent that find nothing (each one searches the level's objects): a budget per peer.
// net.cpp sets g_lookupPeer while a message handler runs (0xFF = none, 0 = the host, which is not budgeted); over the
// budget, that peer's further lookups in the same second return nothing without a search.
extern uint8_t g_lookupPeer;
constexpr uint32_t kLookupMissesPerSec = 400;  // a level change burst is < 100
struct MissBudget {
    uint32_t windowStart[256] = {};
    uint32_t misses[256] = {};
    bool Over(uint8_t peer, uint32_t nowMs) const;      // this peer's lookups are skipped now
    void Charge(uint8_t peer, uint32_t nowMs);          // a lookup for this peer found nothing
};
MissBudget& LookupMissBudget();

// Join password: the Hello carries this tag, never the text (0 = no password). Not a strong secret: it keeps
// strangers out of a listed game, it does not protect anything valuable.
uint64_t JoinPasswordTag(const std::string& password);
// A received save file: the game's save container header ("RGMH") and a size a save can have.
constexpr uint32_t kMinSaveFile = 64;
bool LooksLikeSaveFile(const uint8_t* data, size_t size, size_t maxSize);

// Rejected claims are logged once per peer every few seconds with a count, never per message.
struct RejectLog {
    uint32_t lastMs[256] = {};
    uint32_t count[256] = {};
    // True when this rejection should be logged now; `pending` = rejections since the last logged one (incl. this).
    bool Note(uint8_t peer, uint32_t nowMs, uint32_t& pending, uint32_t everyMs = 5000);
};

// ---- PvP hit checks (host, before a hit goes to its victim) ----
constexpr int kWireStimTypes = 38;            // Engine DamageStimulusType values (re/m5_ai_damage.md)
constexpr float kMaxStimAmount = 5000.f;  // per stimulus (crossbow bolts: ~560 seen)
constexpr float kMaxHitTotal = 8000.f;    // all stimuli of one hit
constexpr float kMeleeReach = 700.f;      // attacker to victim (uu), with lag and lunges
constexpr float kMaxHitRange = 25000.f;   // any hit (uu)
constexpr uint32_t kDeadGraceMs = 5000;   // projectiles still landing after the shooter died
constexpr uint32_t kMaxHitsPerSec = 40;   // one attacker on one victim (shotgun pellets, thrower ticks)
constexpr uint32_t kMaxBigHitsPerSec = 4; // hits over kBigHit
constexpr float kBigHit = 300.f;
struct HitFacts {
    bool melee = false;
    bool attackerKnown = false;  // the host has a position for the attacker
    bool sameMap = true;
    float distance = 0.f;        // attacker to victim
    uint32_t attackerDeadMs = 0; // how long the attacker has been dead (0 = alive)
    int nStim = 0;
    const uint8_t* stimType = nullptr;
    const float* stimAmount = nullptr;
    const float* stimChance = nullptr;
    float simpleAmount = 0.f, simpleChance = 1.f;
    uint8_t simpleType = 0;
    bool simple = false;
    float crit = 0.f, atten = 1.f;
};
// nullptr = plausible, else why not.
const char* CheckPvpHit(const HitFacts& f);
// Fire-rate window for one attacker -> victim pair.
struct HitRate {
    uint32_t windowStart = 0, hits = 0, bigHits = 0;
};
bool ChargeHitRate(HitRate& r, uint32_t nowMs, float total);  // false = over the cap
// Total damage of a hit (for ChargeHitRate), 0 for bad numbers.
float HitTotal(const HitFacts& f);

// ---- co-op damage claims (cheap clamps; the user accepts co-op cheating, only impossible values go) ----
constexpr float kMaxCoopDelta = 20000.f;    // health one damage message may take (bosses have a few thousand)
constexpr float kCoopClaimRange = 30000.f;  // claimant to the enemy it damaged or killed (uu)
constexpr float kCoopMeleeRange = 1500.f;  // melee lunges and position lag
bool PlausibleCoopDamage(float delta, float crit, float atten, int hits);

// ---- co-op world loot (world.cpp) ----
// Shared loot: a pickup another player took is put away on every other copy (Destroy, or when the level refuses it:
// hidden with collision off). Such a copy is gone for this player too: a use of it gives nothing. Personal loot keeps
// every copy (nothing is put away), so nothing is refused there.
inline bool LootUseRefused(bool isPickup, bool hidden, bool collides, bool personalLoot) {
    return isPickup && !personalLoot && hidden && !collides;
}
// A pickup that is no longer there to use, in any loot mode: deleted or about to be, or without its LootSlot (the
// game's GetLoot reads through it; a use of one already taken here faulted in the engine).
inline bool PickupUseGone(bool isPickup, bool deleteMe, bool pendingDelete, bool hasLootSlot) {
    return isPickup && (deleteMe || pendingDelete || !hasLootSlot);
}
// Partial pickups (stock: a pickup that does not fit the inventory stays with what is left). The picker's copy sends
// world event PickupLeft "<path>|<count>"; the other copies lower their own stack to it (never raise it).
constexpr int kMaxPickupStack = 100000;
// After the picker's use: the count to announce (>= 1), 0 = nothing to announce, -1 = everything was taken (a full
// pick). tookAll: the game took the pickup (bShowHudElements off). Counts < 0 = unknown. The inventory count covers a
// take that did not lower the pickup's own stack.
int PartialTakeLeft(bool tookAll, int stackBefore, int stackNow, int invBefore, int invNow);
// "<path>|<left>", or "" when the path is empty or has a '|', left is out of range, or it is longer than maxLen
// (the wire field would cut it, and a cut number reads as a different count).
std::string PickupLeftWire(const std::string& path, int left, size_t maxLen);
bool ParsePickupLeft(const std::string& wire, std::string& path, int& left);
// The receiver's new stack for an announced count: only ever lower (-1 = leave it).
inline int PickupLeftApply(int localStack, int left) { return left >= 1 && left < localStack ? left : -1; }
// A local pickup waiting to be confirmed (world.cpp ConfirmPickups; same rule as BS2). A first-of-its-kind pickup (a
// new tonic or plasmid) opens a box that pauses the game, and the actor goes only once the box is closed.
// Held: the game paused within 2 s of the use, so the others put it away now, restorable. Final: the actor is gone,
// the others remove it. Undo: it was held but is still here once the game runs again and the wait is over (the pick
// failed): the others get it back. Refused: never held and still here after the wait.
enum class PickupStep { Wait, Held, Final, Undo, Refused };
constexpr uint64_t kPickupBoxPauseMs = 2000;
PickupStep JudgeLocalPickup(bool heldSent, bool paused, uint64_t pausedSince, uint64_t used, bool gone, bool waitOver);

}  // namespace coop
