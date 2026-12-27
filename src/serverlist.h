#pragma once
// Server list (server browser) core: game-agnostic, no engine, Steam or Windows dependencies, so the
// offline tests and later BioShock 2 / Infinite builds can use it as it is.
//
//   Listing        what a host advertises (in-mod server name, mode, map, counts, version, join data)
//   ServerEntry    one row of the browser: a Listing plus where it came from (steam / lan / master / friend)
//   ListingBackend the pluggable interface a listing service implements (register, heartbeat,
//                  unregister, query). Backends: serverlist_net.h (Steam lobbies, LAN broadcast,
//                  HTTP master server).
//
// Privacy: a listing carries only in-mod text (server/player name the player typed, mode, map,
// counts, version, rules) and the data a join needs: the host's SteamID for a Steam-relay host, a
// port for a direct (ENet) host. Never a Windows user or PC name, a path or an IP address: the LAN
// client takes the address from the reply packet, a master server from the register request.
// SafeServerName() / CleanText() enforce it at encode time and again at decode time.
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace coop {
namespace serverlist {
using KeyValues = std::vector<std::pair<std::string, std::string>>;

constexpr size_t kMaxNameChars = 40;
constexpr size_t kMaxMapChars = 40;
constexpr size_t kMaxVersionChars = 16;
constexpr int kMaxPlayersCap = 64;

enum class Visibility { Off, Friends, Public };
const char* VisibilityName(Visibility v);  // "off", "friends", "public"
bool ParseVisibility(const std::string& s, Visibility& v);

struct Listing {
    std::string game;     // game tag: "bs1", "bs2", "bsi" (only entries of the own game are shown)
    int proto = 0;        // wire protocol version (must match to join)
    std::string version;  // mod version text ("0.1.0")
    std::string name;     // server name (in-mod text)
    std::string mode;     // "coop", "ffa", "tdm", "horde"
    std::string map;      // map package or display name
    int players = 0;
    int maxPlayers = 0;
    bool pvp = false;           // players can damage each other
    bool friendlyFire = false;  // TDM
    int killLimit = 0;          // FFA/TDM, 0 = none
    int timeLimitMin = 0;       // FFA/TDM, 0 = none
    bool password = false;      // the host asks for a join password ([Net] Password=)
    // Join data.
    std::string transport;   // "steam" (relay, by SteamID) or "enet" (direct UDP)
    uint64_t steamHost = 0;  // steam: the host's SteamID (only what Steam needs to connect)
    int port = 0;            // enet: the host's UDP port (the address comes from the network)
    std::string instance;    // random per-session id (hex) to merge one host seen over several paths
    std::string pingLocation;  // steam: SteamNetworkPingLocation string (relay ping estimate), may be empty
};

struct ServerEntry {
    Listing info;
    std::string source;      // "steam", "lan", "master", "friend" (the row's data comes from this one)
    std::string via;         // every source that found this host, e.g. "lan+steam" (MergeEntries)
    std::string key;         // unique row key (dedupe)
    std::string address;     // enet join: address from the LAN reply / master list (never logged as is)
    int pingMs = -1;         // -1 = unknown
    std::string region;      // master server region label, may be empty
    bool friendsOnly = false;
    uint64_t lobby = 0;      // steam lobby id (only for Steam's own use)
};

// ---- text safety -----------------------------------------------------------------------------------
// Printable text only (control characters, quotes, backslashes and '=' dropped, whitespace runs folded),
// trimmed, cut to maxChars bytes on a UTF-8 boundary.
std::string CleanText(const std::string& s, size_t maxChars);
// True if text looks like private data: a path (drive letter, backslash, "/Users/"), an IPv4/IPv6
// address, an e-mail address, or contains one of `forbidden` (Windows user / PC name; case-insensitive,
// entries under 3 characters ignored).
bool LooksPrivate(const std::string& s, const std::vector<std::string>& forbidden);
// The server name to publish: CleanText(name), or `fallback` if that is empty or LooksPrivate.
std::string SafeServerName(const std::string& name, const std::vector<std::string>& forbidden,
                           const std::string& fallback);
// "coop"/"ffa"/"tdm"/"horde" (case-insensitive), else "".
std::string NormalizeMode(const std::string& m);
const char* ModeDisplay(const std::string& mode);  // "Co-op", "Free-for-all", ...

// ---- metadata (Steam lobby data, LAN replies, tests) ------------------------------------------------
// Short keys, all values text. EncodeListing cleans every field first. "bsmp" carries the game tag.
KeyValues EncodeListing(const Listing& l);
// Reads a listing back; false if it is not a valid listing of game `game` (bad tag, bad join data).
// Every text field is cleaned again (a listing from the network is untrusted).
bool DecodeListing(const KeyValues& kv, const std::string& game, Listing& out);
const std::string* FindKey(const KeyValues& kv, const char* key);
// The keys EncodeListing may write (Steam lobby data is read key by key).
const std::vector<const char*>& ListingKeys();
// Text form: "key=value\n" lines (values never contain '\n' after cleaning).
std::string KvToText(const KeyValues& kv);
KeyValues KvFromText(const std::string& text);

// ---- LAN discovery packets ---------------------------------------------------------------------------
// Query: "BSMP?1 <game> <nonce>\n". Reply: "BSMP!1 <nonce>\n" + KvToText(listing). <= 1200 bytes.
constexpr size_t kLanMaxPacket = 1200;
std::string LanQuery(const std::string& game, uint32_t nonce);
bool ParseLanQuery(const char* data, size_t len, std::string& game, uint32_t& nonce);
std::string LanReply(uint32_t nonce, const Listing& l);
bool ParseLanReply(const char* data, size_t len, const std::string& game, uint32_t& nonce, Listing& out);
// A discovery query is answered only from the local network: a sender in one of this PC's own subnets (`links`:
// {network, mask}, host byte order; VPN adapters such as Hamachi or ZeroTier count), loopback, or a private,
// link-local or carrier-grade NAT range. Internet senders get nothing (the reply is larger than the query).
bool LanSourceAllowed(uint32_t ip, const std::vector<std::pair<uint32_t, uint32_t>>& links);
// Replies per sender address: at most kLanRepliesPerSource a second.
constexpr int kLanRepliesPerSource = 4;
struct LanReplyLimiter {
    struct Slot {
        uint32_t ip = 0, windowStart = 0;
        int n = 0;
    };
    Slot slots[16];
    bool Allow(uint32_t ip, uint32_t nowMs);
};

// ---- filters and sorting -----------------------------------------------------------------------------
struct Filter {
    std::string mode;           // "" = any, else coop/ffa/tdm/horde
    bool notFull = false;       // players < maxPlayers (there is space)
    bool hasPlayers = false;    // someone is playing besides an empty dedicated server
    bool versionMatch = true;   // same protocol version as ours
    bool hidePassword = false;
    std::string search;         // case-insensitive substring of name or map
};
bool PassesFilter(const ServerEntry& e, const Filter& f, int ourProto);
enum class SortKey { Name, Mode, Map, Players, Ping, Version, Source };
void SortEntries(std::vector<ServerEntry>& v, SortKey key, bool ascending);
// Adds `add` to `into`, merging rows of one host (same key, or same instance id): the lower ping and
// the richer source (steam/lan/master over friend) win.
void MergeEntries(std::vector<ServerEntry>& into, const std::vector<ServerEntry>& add);
std::string EntryKey(const ServerEntry& e);
// One-line summary for a narrow menu row: "Co-op, 3-Arcadia, 2/4, 27 ms" (+ ", other version" when the protocol
// differs from ourProto), cut to maxChars (the map is shortened first, then the end is cut).
std::string CompactSummary(const ServerEntry& e, int ourProto, size_t maxChars);
// Paging: number of pages for n rows (at least 1) and the page clamped to it.
int PageCount(size_t n, size_t perPage);
int ClampPage(int page, size_t n, size_t perPage);

// ---- minimal JSON (master server protocol) -----------------------------------------------------------
struct Json {
    enum Type { kNull, kBool, kNumber, kString, kArray, kObject } type = kNull;
    bool b = false;
    double num = 0;
    std::string str;
    std::vector<Json> arr;
    std::vector<std::pair<std::string, Json>> obj;
    const Json* Get(const char* key) const;  // object member or nullptr
    std::string Str(const char* key, const std::string& def = std::string()) const;
    double Num(const char* key, double def = 0) const;
    bool Bool(const char* key, bool def = false) const;
};
// Parser: depth <= 16, input <= 1 MB. False on any error.
bool ParseJson(const std::string& text, Json& out);
std::string JsonEscape(const std::string& s);  // quoted JSON string

// ---- master server protocol v1 (docs/server-list.md) -------------------------------------------------
// The base URL must be https:// with a host (anything else = off).
bool MasterUrlValid(const std::string& url);
std::string MasterRegisterBody(const Listing& l, const std::string& region);
std::string MasterHeartbeatBody(const std::string& id, const std::string& token, const Listing& l);
std::string MasterUnregisterBody(const std::string& id, const std::string& token);
std::string MasterListPath(const std::string& game, int proto);  // "/v1/list?game=bs1&proto=2"
struct MasterRegistration {
    std::string id, token;
    int heartbeatSec = 30;
};
bool ParseMasterRegister(const std::string& body, MasterRegistration& out);
// Servers of `game` from a list response (invalid entries dropped).
bool ParseMasterList(const std::string& body, const std::string& game, std::vector<ServerEntry>& out);

// ---- the pluggable backend interface -----------------------------------------------------------------
// All calls come from ONE thread (the game thread in BS1) and never block: a backend that does I/O
// keeps its own worker. A backend that is not available ignores calls and says why.
struct Query {
    std::string game;
    int proto = 0;
};
class ListingBackend {
public:
    virtual ~ListingBackend() = default;
    virtual const char* Name() const = 0;  // "steam", "lan", "master"
    virtual bool Available(std::string* why) const = 0;
    // Host: list (or update) this listing at this visibility. Off = Unregister. Cheap when unchanged:
    // called every couple of seconds with the current listing.
    virtual void Register(const Listing& l, Visibility v) = 0;
    // Host: keep-alive now (backends with leases also send it on their own schedule from Tick).
    virtual void Heartbeat() {}
    virtual void Unregister() = 0;
    virtual bool Registered() const = 0;
    // Client: start a query (replaces a running one). Results arrive through Results().
    virtual void StartQuery(const Query& q) = 0;
    virtual bool QueryRunning() const = 0;
    virtual std::vector<ServerEntry> Results() const = 0;
    // Short state for the menu ("listed (friends)", "3 games found", "off: no URL").
    virtual std::string StatusText() const = 0;
    virtual void Tick(uint32_t nowMs) = 0;
};
}  // namespace serverlist
}  // namespace coop
