// Steam networking for co-op. See steamnet.h.
//
// The game's steam_api.dll is SDK ~1.48 (new flat API): SteamAPI_SteamNetworkingSockets_v008,
// SteamAPI_SteamNetworkingUtils_v003, SteamAPI_SteamFriends_v017, SteamAPI_SteamUser_v020,
// SteamAPI_SteamUtils_v009. ISteamNetworkingSockets008 has no RunCallbacks(): connection status
// changes are posted as ordinary Steam callbacks (SteamNetConnectionStatusChangedCallback_t, id 1221)
// that the game's own SteamAPI_RunCallbacks dispatches. We register a callback object with
// SteamAPI_RegisterCallback and only read the connection handle from it (offset 0). Connection
// states/pings come from GetQuickConnectionStatus (state and ping are its first two ints), so we
// depend on as few struct layouts of this SDK as possible. Clients work by polling alone; the host
// needs the callback to learn about incoming connections.
//
// Flat functions are cdecl (S_API = extern "C"): the caller pops the arguments, so passing a
// trailing nOptions=0/pOptions=nullptr that an older build might not take is harmless.
#include "steamnet.h"

#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>

#include "engine.h"
#include "log.h"
#include "perf.h"
#include "net.h"

namespace coop {
namespace steamnet {
namespace {
// ---- Steamworks types used (only what we touch) --------------------------------------------------
using HSteamNetConnection = uint32_t;
using HSteamListenSocket = uint32_t;
using HSteamNetPollGroup = uint32_t;
constexpr int kCbConnStatusChanged = 1221;      // k_iSteamNetworkingSocketsCallbacks + 1
constexpr int kCbRichPresenceJoinReq = 337;     // k_iSteamFriendsCallbacks + 37 (GameRichPresenceJoinRequested_t)
constexpr int kSendUnreliableNoNagle = 1;       // k_nSteamNetworkingSend_UnreliableNoNagle
constexpr int kSendReliableNoNagle = 8 | 1;     // k_nSteamNetworkingSend_ReliableNoNagle
constexpr int kStateConnecting = 1, kStateFindingRoute = 2, kStateConnected = 3, kStateClosedByPeer = 4,
              kStateProblemLocal = 5;
constexpr int kEResultOK = 1;
constexpr int kFriendFlagImmediate = 0x04;
constexpr uint32_t kOurAppId = 409710;  // BioShock Remastered (only compared, never set)

#pragma pack(push, 1)
struct Identity {  // SteamNetworkingIdentity (packed, 136 bytes)
    int32_t type = 0;  // k_ESteamNetworkingIdentityType_SteamID = 16
    int32_t cbSize = 0;
    union {
        uint64_t steamId64;
        uint8_t raw[128];
    };
    Identity() { memset(raw, 0, sizeof(raw)); }
};
#pragma pack(pop)
static_assert(sizeof(Identity) == 136, "SteamNetworkingIdentity is 136 bytes");

struct QuickStatus {  // SteamNetworkingQuickConnectionStatus: we read the first two fields only
    int32_t state;
    int32_t ping;
    uint8_t rest[248];
};

struct Message {  // SteamNetworkingMessage_t: first three fields only (32-bit)
    void* data;
    int32_t size;
    HSteamNetConnection conn;
};

// Valve's CCallbackBase (ccallback.h). Declared exactly like the SDK so MSVC gives the same vtable
// (MSVC orders overloaded virtuals in reverse; matching the declaration matches the layout).
class CCallbackBase {
public:
    CCallbackBase() : m_nCallbackFlags(0), m_iCallback(0) {}
    virtual void Run(void* pvParam) = 0;
    virtual void Run(void* pvParam, bool bIOFailure, uint64_t hSteamAPICall) = 0;
    virtual int GetCallbackSizeBytes() = 0;

protected:
    uint8_t m_nCallbackFlags;
    int m_iCallback;
};

using CallbackFn = void (*)(const uint8_t* param);
class Callback : public CCallbackBase {
public:
    Callback(int id, int size, CallbackFn fn) : size_(size), fn_(fn) { m_iCallback = id; }
    void Run(void* p) override {
        if (p) fn_(static_cast<const uint8_t*>(p));
    }
    void Run(void* p, bool, uint64_t) override {
        if (p) fn_(static_cast<const uint8_t*>(p));
    }
    int GetCallbackSizeBytes() override { return size_; }

private:
    int size_;
    CallbackFn fn_;
};

// ---- flat API -------------------------------------------------------------------------------------
struct Api {
    // core
    int32_t(__cdecl* GetHSteamUser)() = nullptr;
    void(__cdecl* RegisterCallback)(CCallbackBase*, int) = nullptr;
    // accessors
    void*(__cdecl* SteamUser)() = nullptr;
    void*(__cdecl* SteamFriends)() = nullptr;
    void*(__cdecl* SteamUtils)() = nullptr;
    void*(__cdecl* Sockets)() = nullptr;
    void*(__cdecl* NetUtils)() = nullptr;
    // ISteamUser / ISteamUtils
    uint64_t(__cdecl* GetSteamID)(void*) = nullptr;
    bool(__cdecl* BLoggedOn)(void*) = nullptr;
    uint32_t(__cdecl* GetAppID)(void*) = nullptr;
    // ISteamFriends
    bool(__cdecl* SetRichPresence)(void*, const char*, const char*) = nullptr;
    int(__cdecl* GetFriendCount)(void*, int) = nullptr;
    uint64_t(__cdecl* GetFriendByIndex)(void*, int, int) = nullptr;
    bool(__cdecl* GetFriendGamePlayed)(void*, uint64_t, void*) = nullptr;
    const char*(__cdecl* GetFriendRichPresence)(void*, uint64_t, const char*) = nullptr;
    const char*(__cdecl* GetFriendPersonaName)(void*, uint64_t) = nullptr;
    void(__cdecl* RequestFriendRichPresence)(void*, uint64_t) = nullptr;
    void(__cdecl* ActivateGameOverlay)(void*, const char*) = nullptr;
    // ISteamNetworkingSockets
    HSteamListenSocket(__cdecl* CreateListenSocketP2P)(void*, int, int, const void*) = nullptr;
    HSteamNetConnection(__cdecl* ConnectP2P)(void*, const Identity*, int, int, const void*) = nullptr;
    int(__cdecl* AcceptConnection)(void*, HSteamNetConnection) = nullptr;
    bool(__cdecl* CloseConnection)(void*, HSteamNetConnection, int, const char*, bool) = nullptr;
    bool(__cdecl* CloseListenSocket)(void*, HSteamListenSocket) = nullptr;
    int(__cdecl* SendMessageToConnection)(void*, HSteamNetConnection, const void*, uint32_t, int, int64_t*) = nullptr;
    int(__cdecl* ReceiveMessagesOnPollGroup)(void*, HSteamNetPollGroup, Message**, int) = nullptr;
    HSteamNetPollGroup(__cdecl* CreatePollGroup)(void*) = nullptr;
    bool(__cdecl* DestroyPollGroup)(void*, HSteamNetPollGroup) = nullptr;
    bool(__cdecl* SetConnectionPollGroup)(void*, HSteamNetConnection, HSteamNetPollGroup) = nullptr;
    bool(__cdecl* GetQuickConnectionStatus)(void*, HSteamNetConnection, QuickStatus*) = nullptr;
    bool(__cdecl* CreateSocketPair)(void*, HSteamNetConnection*, HSteamNetConnection*, bool, const Identity*,
                                    const Identity*) = nullptr;
    int(__cdecl* GetAuthenticationStatus)(void*, void*) = nullptr;
    void(__cdecl* MessageRelease)(Message*) = nullptr;
    uint64_t(__cdecl* IdentityGetSteamID64)(const Identity*) = nullptr;
    // Optional (FriendsOnly=1): the remote identity of a connection, and the friends check.
    bool(__cdecl* GetConnectionInfo)(void*, HSteamNetConnection, void*) = nullptr;
    bool(__cdecl* HasFriend)(void*, uint64_t, int) = nullptr;
    // ISteamNetworkingUtils
    void(__cdecl* InitRelayNetworkAccess)(void*) = nullptr;
    int(__cdecl* GetRelayNetworkStatus)(void*, void*) = nullptr;
};

Api g_api;
void* g_user = nullptr;
void* g_friends = nullptr;
void* g_utils = nullptr;
void* g_sockets = nullptr;
void* g_netUtils = nullptr;
volatile LONG g_ready = 0;
bool g_resolved = false;       // exports looked up (game thread)
bool g_exportsOk = false;
std::string g_missing;         // first missing export (for the status text)
uint64_t g_localId = 0;
uint32_t g_appId = 0;

std::mutex g_mu;  // guards everything below
std::string g_why = "not initialised yet";
std::vector<HSteamNetConnection> g_cbConns;  // connections named by status callbacks
uint64_t g_joinRequest = 0;
uint64_t g_advHost = 0;
bool g_advHosting = false;
uint32_t g_advPlayers = 0;
std::vector<FriendHost> g_friendHosts;
DWORD g_friendsWanted = 0;  // tick of the last FriendsHosting() call
bool g_openOverlay = false;
bool g_callbacksSeen = false;
std::string g_statusText = "Steam: not initialised yet";  // refreshed by Frame() (no Steam calls elsewhere)

// Transport state (transport thread only).
struct ConnState {
    bool incoming = false;
    bool announced = false;  // Connected event sent
};
std::map<HSteamNetConnection, ConnState> g_conns;
HSteamListenSocket g_listen = 0;
HSteamNetPollGroup g_group = 0;
int g_maxPeers = 8;
bool g_friendsOnly = false;
// The SteamID that opened connection c (0 = unknown). SteamNetConnectionInfo_t starts with the remote identity.
uint64_t RemoteSteamId(HSteamNetConnection c) {
    if (!g_api.GetConnectionInfo || !g_api.IdentityGetSteamID64) return 0;
    alignas(8) uint8_t info[1024] = {};  // the struct is < 1 KB in every SDK
    if (!g_api.GetConnectionInfo(g_sockets, c, info)) return 0;
    return g_api.IdentityGetSteamID64(reinterpret_cast<const Identity*>(info));
}
DWORD g_lastStatusPoll = 0;

template <typename T>
bool Resolve(HMODULE dll, T& fn, const char* name) {
    fn = reinterpret_cast<T>(GetProcAddress(dll, name));
    if (!fn) {
        Log("steamnet: export %s not found in steam_api.dll", name);
        if (g_missing.empty()) g_missing = name;
    }
    return fn != nullptr;
}

bool ResolveExports() {
    HMODULE dll = GetModuleHandleW(L"steam_api.dll");
    if (!dll) {
        g_missing = "steam_api.dll not loaded";
        Log("steamnet: steam_api.dll is not loaded in this process");
        return false;
    }
    bool ok = true;
    ok &= Resolve(dll, g_api.GetHSteamUser, "SteamAPI_GetHSteamUser");
    ok &= Resolve(dll, g_api.RegisterCallback, "SteamAPI_RegisterCallback");
    ok &= Resolve(dll, g_api.SteamUser, "SteamAPI_SteamUser_v020");
    ok &= Resolve(dll, g_api.SteamFriends, "SteamAPI_SteamFriends_v017");
    ok &= Resolve(dll, g_api.SteamUtils, "SteamAPI_SteamUtils_v009");
    ok &= Resolve(dll, g_api.Sockets, "SteamAPI_SteamNetworkingSockets_v008");
    ok &= Resolve(dll, g_api.NetUtils, "SteamAPI_SteamNetworkingUtils_v003");
    ok &= Resolve(dll, g_api.GetSteamID, "SteamAPI_ISteamUser_GetSteamID");
    ok &= Resolve(dll, g_api.BLoggedOn, "SteamAPI_ISteamUser_BLoggedOn");
    ok &= Resolve(dll, g_api.GetAppID, "SteamAPI_ISteamUtils_GetAppID");
    ok &= Resolve(dll, g_api.SetRichPresence, "SteamAPI_ISteamFriends_SetRichPresence");
    ok &= Resolve(dll, g_api.GetFriendCount, "SteamAPI_ISteamFriends_GetFriendCount");
    ok &= Resolve(dll, g_api.GetFriendByIndex, "SteamAPI_ISteamFriends_GetFriendByIndex");
    ok &= Resolve(dll, g_api.GetFriendGamePlayed, "SteamAPI_ISteamFriends_GetFriendGamePlayed");
    ok &= Resolve(dll, g_api.GetFriendRichPresence, "SteamAPI_ISteamFriends_GetFriendRichPresence");
    ok &= Resolve(dll, g_api.GetFriendPersonaName, "SteamAPI_ISteamFriends_GetFriendPersonaName");
    ok &= Resolve(dll, g_api.RequestFriendRichPresence, "SteamAPI_ISteamFriends_RequestFriendRichPresence");
    ok &= Resolve(dll, g_api.ActivateGameOverlay, "SteamAPI_ISteamFriends_ActivateGameOverlay");
    ok &= Resolve(dll, g_api.CreateListenSocketP2P, "SteamAPI_ISteamNetworkingSockets_CreateListenSocketP2P");
    ok &= Resolve(dll, g_api.ConnectP2P, "SteamAPI_ISteamNetworkingSockets_ConnectP2P");
    ok &= Resolve(dll, g_api.AcceptConnection, "SteamAPI_ISteamNetworkingSockets_AcceptConnection");
    ok &= Resolve(dll, g_api.CloseConnection, "SteamAPI_ISteamNetworkingSockets_CloseConnection");
    ok &= Resolve(dll, g_api.CloseListenSocket, "SteamAPI_ISteamNetworkingSockets_CloseListenSocket");
    ok &= Resolve(dll, g_api.SendMessageToConnection, "SteamAPI_ISteamNetworkingSockets_SendMessageToConnection");
    ok &= Resolve(dll, g_api.ReceiveMessagesOnPollGroup, "SteamAPI_ISteamNetworkingSockets_ReceiveMessagesOnPollGroup");
    ok &= Resolve(dll, g_api.CreatePollGroup, "SteamAPI_ISteamNetworkingSockets_CreatePollGroup");
    ok &= Resolve(dll, g_api.DestroyPollGroup, "SteamAPI_ISteamNetworkingSockets_DestroyPollGroup");
    ok &= Resolve(dll, g_api.SetConnectionPollGroup, "SteamAPI_ISteamNetworkingSockets_SetConnectionPollGroup");
    ok &= Resolve(dll, g_api.GetQuickConnectionStatus, "SteamAPI_ISteamNetworkingSockets_GetQuickConnectionStatus");
    ok &= Resolve(dll, g_api.MessageRelease, "SteamAPI_SteamNetworkingMessage_t_Release");
    ok &= Resolve(dll, g_api.IdentityGetSteamID64, "SteamAPI_SteamNetworkingIdentity_GetSteamID64");
    ok &= Resolve(dll, g_api.InitRelayNetworkAccess, "SteamAPI_ISteamNetworkingUtils_InitRelayNetworkAccess");
    // FriendsOnly only (optional).
    Resolve(dll, g_api.GetConnectionInfo, "SteamAPI_ISteamNetworkingSockets_GetConnectionInfo");
    Resolve(dll, g_api.HasFriend, "SteamAPI_ISteamFriends_HasFriend");
    // Diagnostics only (optional).
    Resolve(dll, g_api.CreateSocketPair, "SteamAPI_ISteamNetworkingSockets_CreateSocketPair");
    Resolve(dll, g_api.GetAuthenticationStatus, "SteamAPI_ISteamNetworkingSockets_GetAuthenticationStatus");
    Resolve(dll, g_api.GetRelayNetworkStatus, "SteamAPI_ISteamNetworkingUtils_GetRelayNetworkStatus");
    return ok;
}

void SetWhy(const std::string& s) {
    std::lock_guard<std::mutex> l(g_mu);
    if (g_why != s) Log("steamnet: %s", s.c_str());
    g_why = s;
}

Identity SteamIdentity(uint64_t id) {
    Identity i;
    i.type = 16;  // k_ESteamNetworkingIdentityType_SteamID
    i.cbSize = 8;
    i.steamId64 = id;
    return i;
}

const char* AvailName(int a) {
    switch (a) {
        case -102: return "cannot try";
        case -101: return "failed";
        case -100: return "previously worked, now failed";
        case -10: return "retrying";
        case 1: return "not tried yet";
        case 2: return "waiting";
        case 3: return "connecting";
        case 100: return "ready";
        default: return "unknown";
    }
}

int RelayAvail() {
    if (!g_api.GetRelayNetworkStatus || !g_netUtils) return 0;
    alignas(8) uint8_t buf[1024] = {};  // SteamRelayNetworkStatus_t is ~272 bytes
    return g_api.GetRelayNetworkStatus(g_netUtils, buf);
}

int AuthAvail() {
    if (!g_api.GetAuthenticationStatus || !g_sockets) return 0;
    alignas(8) uint8_t buf[1024] = {};  // SteamNetAuthenticationStatus_t is ~260 bytes
    return g_api.GetAuthenticationStatus(g_sockets, buf);
}

// ---- callbacks (whatever thread runs SteamAPI_RunCallbacks; the game thread) ----------------------
void OnConnStatusChanged(const uint8_t* p) {
    HSteamNetConnection c;
    memcpy(&c, p, sizeof(c));  // m_hConn, offset 0
    std::lock_guard<std::mutex> l(g_mu);
    g_callbacksSeen = true;
    if (g_cbConns.size() < 256) g_cbConns.push_back(c);
}

void OnJoinRequested(const uint8_t* p) {
    char connect[257];
    memcpy(connect, p + 8, 256);  // GameRichPresenceJoinRequested_t: CSteamID friend, char[256] connect
    connect[256] = 0;
    uint64_t host = 0;
    if (!ParseConnectString(connect, host)) {
        Log("steamnet: Steam join request with an unrecognised connect string (ignored)");
        return;
    }
    Log("steamnet: Steam join request received (friends list / invite)");
    std::lock_guard<std::mutex> l(g_mu);
    g_joinRequest = host;
}

Callback g_cbStatus(kCbConnStatusChanged, 712, &OnConnStatusChanged);
Callback g_cbJoin(kCbRichPresenceJoinReq, 264, &OnJoinRequested);

// ---- game thread ---------------------------------------------------------------------------------
void TryInit() {
    if (g_ready) return;
    if (!g_resolved) {
        g_resolved = true;
        g_exportsOk = ResolveExports();
        if (!g_exportsOk) {
            SetWhy("steam_api.dll is missing " + g_missing + " (Steam networking off; ENet only)");
            return;
        }
    }
    if (!g_exportsOk) return;
    if (g_api.GetHSteamUser() == 0) {
        SetWhy("waiting for the game to initialise Steam");
        return;
    }
    g_user = g_api.SteamUser();
    g_friends = g_api.SteamFriends();
    g_utils = g_api.SteamUtils();
    g_sockets = g_api.Sockets();
    g_netUtils = g_api.NetUtils();
    if (!g_user || !g_friends || !g_utils || !g_sockets || !g_netUtils) {
        SetWhy(std::string("Steam interface missing: ") + (!g_user ? "SteamUser020 " : "") +
               (!g_friends ? "SteamFriends017 " : "") + (!g_utils ? "SteamUtils009 " : "") +
               (!g_sockets ? "SteamNetworkingSockets008 " : "") + (!g_netUtils ? "SteamNetworkingUtils003" : ""));
        return;
    }
    if (!g_api.BLoggedOn(g_user)) {
        SetWhy("Steam is not logged on (offline mode?)");
        return;
    }
    g_localId = g_api.GetSteamID(g_user);
    if (g_localId) {  // log privacy: this account's SteamID64 and account ID never reach the log (log.h)
        LogAddSecret(std::to_string(g_localId).c_str(), "<steamid>");
        LogAddSecret(std::to_string(g_localId & 0xFFFFFFFFull).c_str(), "<steamid>");
    }
    g_appId = g_api.GetAppID(g_utils);
    // Our SteamNetworkingIdentity layout must match the dll's: round-trip it through the dll.
    const Identity probe = SteamIdentity(g_localId);
    if (!g_localId || g_api.IdentityGetSteamID64(&probe) != g_localId) {
        SetWhy("SteamNetworkingIdentity layout check failed (Steam networking off)");
        g_exportsOk = false;
        return;
    }
    g_api.RegisterCallback(&g_cbStatus, kCbConnStatusChanged);
    g_api.RegisterCallback(&g_cbJoin, kCbRichPresenceJoinReq);
    g_api.InitRelayNetworkAccess(g_netUtils);
    Log("steamnet: ready (AppID %u, SteamNetworkingSockets008, relay network access requested)", g_appId);
    SetWhy("ready");
    InterlockedExchange(&g_ready, 1);
}

std::string g_rpConnect, g_rpStatus, g_rpGroup, g_rpGroupSize;  // last values set (game thread)
bool g_rpTouched = false;

void SetRp(const char* key, const std::string& value, std::string& last) {
    if (value == last) return;
    last = value;
    g_api.SetRichPresence(g_friends, key, value.c_str());  // empty value removes the key
}

void UpdatePresence() {
    uint64_t host;
    bool hosting;
    uint32_t players;
    {
        std::lock_guard<std::mutex> l(g_mu);
        host = g_advHost;
        hosting = g_advHosting;
        players = g_advPlayers;
    }
    if (!host && !g_rpTouched) return;  // never touch rich presence unless we advertised something
    g_rpTouched = host != 0;
    const std::string id = host ? SteamIdString(host) : std::string();
    SetRp("connect", host ? ConnectStringFor(host) : std::string(), g_rpConnect);
    SetRp("status", host ? (hosting ? "Hosting BioShock co-op" : "Playing BioShock co-op") +
                               std::string(" (") + std::to_string(players) + " players)"
                         : std::string(),
          g_rpStatus);
    // Groups players of one session together in the friends list.
    SetRp("steam_player_group", id, g_rpGroup);
    SetRp("steam_player_group_size", host ? std::to_string(players) : std::string(), g_rpGroupSize);
}

void RefreshFriends() {
    static DWORD last = 0, lastRequest = 0;
    DWORD now = GetTickCount();
    {
        std::lock_guard<std::mutex> l(g_mu);
        if (now - g_friendsWanted > 5000) return;  // nobody is looking
    }
    if (now - last < 2000) return;
    last = now;
    const bool request = now - lastRequest > 10000;
    if (request) lastRequest = now;
    const uint32_t app = g_appId ? g_appId : kOurAppId;
    std::vector<FriendHost> found;
    const int n = g_api.GetFriendCount(g_friends, kFriendFlagImmediate);
    for (int i = 0; i < n && i < 2000; ++i) {
        const uint64_t f = g_api.GetFriendByIndex(g_friends, i, kFriendFlagImmediate);
        alignas(8) uint8_t game[64] = {};  // FriendGameInfo_t: CGameID (AppID in the low 24 bits) first
        if (!f || !g_api.GetFriendGamePlayed(g_friends, f, game)) continue;
        uint64_t gameId;
        memcpy(&gameId, game, sizeof(gameId));
        if ((gameId & 0xFFFFFF) != app) continue;
        if (request) g_api.RequestFriendRichPresence(g_friends, f);
        const char* connect = g_api.GetFriendRichPresence(g_friends, f, "connect");
        FriendHost h;
        if (!connect || !ParseConnectString(connect, h.hostId)) continue;
        const char* name = g_api.GetFriendPersonaName(g_friends, f);
        const char* status = g_api.GetFriendRichPresence(g_friends, f, "status");
        h.name = name ? name : "?";
        h.status = status ? status : "";
        found.push_back(h);
    }
    std::lock_guard<std::mutex> l(g_mu);
    g_friendHosts.swap(found);
}

void Frame(float) {
    PERF_SCOPE("steamnet");
    static DWORD lastTry = 0;
    if (!g_ready) {
        DWORD now = GetTickCount();
        if (now - lastTry < 1000) return;
        lastTry = now;
        TryInit();
        if (!g_ready) return;
    }
    static DWORD lastStatus = 0;
    if (GetTickCount() - lastStatus >= 1000) {
        lastStatus = GetTickCount();
        const std::string s = std::string("Steam: ready, relay network ") + AvailName(RelayAvail());
        std::lock_guard<std::mutex> l(g_mu);
        g_statusText = s;
    }
    UpdatePresence();
    RefreshFriends();
    bool overlay;
    {
        std::lock_guard<std::mutex> l(g_mu);
        overlay = g_openOverlay;
        g_openOverlay = false;
    }
    if (overlay) g_api.ActivateGameOverlay(g_friends, "Friends");
}

// ---- self tests (own thread, only while networking is off) ---------------------------------------
volatile LONG g_testRunning = 0;

bool PumpFor(DWORD ms, std::vector<Event>& got) {
    DWORD end = GetTickCount() + ms;
    while (static_cast<LONG>(GetTickCount() - end) < 0) {
        Poll(got);
        Sleep(10);
    }
    return !got.empty();
}

DWORD WINAPI SelfTestThread(LPVOID arg) {
    const bool p2p = arg != nullptr;
    std::vector<Event> ev;
    if (!p2p) {
        // 1) Socket pair over the real UDP loopback: checks send/receive, reliability flags, struct
        //    layouts and message release, without the relay network or a second account.
        HSteamNetConnection a = 0, b = 0;
        if (!g_api.CreateSocketPair) {
            Log("steamnet: selftest: CreateSocketPair export missing");
        } else if (!g_api.CreateSocketPair(g_sockets, &a, &b, true, nullptr, nullptr) || !a || !b) {
            Log("steamnet: selftest: CreateSocketPair failed");
        } else {
            if (!g_group) g_group = g_api.CreatePollGroup(g_sockets);
            g_api.SetConnectionPollGroup(g_sockets, a, g_group);
            g_api.SetConnectionPollGroup(g_sockets, b, g_group);
            g_conns[a] = ConnState{};
            g_conns[b] = ConnState{};
            const char rel[] = "reliable-hello", unrel[] = "unreliable-hello";
            for (int i = 0; i < 20; ++i) Send(a, rel, sizeof(rel), true);
            Send(b, unrel, sizeof(unrel), false);
            PumpFor(1500, ev);
            int relGot = 0, unrelGot = 0, connected = 0;
            for (auto& e : ev) {
                if (e.kind == Event::Connected) ++connected;
                if (e.kind != Event::Received) continue;
                if (e.conn == b && e.data.size() == sizeof(rel) && memcmp(e.data.data(), rel, sizeof(rel)) == 0) ++relGot;
                if (e.conn == a && e.data.size() == sizeof(unrel) && memcmp(e.data.data(), unrel, sizeof(unrel)) == 0)
                    ++unrelGot;
            }
            Log("steamnet: selftest socket pair: connected %d/2, reliable %d/20, unreliable %d/1 -> %s", connected,
                relGot, unrelGot, connected == 2 && relGot == 20 ? "PASS" : "FAIL");
        }
        Shutdown();
    } else {
        // 2) P2P to our own SteamID through the relay network (may be refused: one account).
        std::string err;
        if (!Listen(2, err)) {
            Log("steamnet: p2pself: listen failed: %s", err.c_str());
        } else {
            Conn c = Connect(g_localId, err);
            if (!c) {
                Log("steamnet: p2pself: ConnectP2P to self refused: %s", err.c_str());
            } else {
                const char hello[] = "p2p-self";
                bool sent = false, received = false;
                DWORD end = GetTickCount() + 20000;
                while (static_cast<LONG>(GetTickCount() - end) < 0 && !received) {
                    ev.clear();
                    Poll(ev);
                    for (auto& e : ev) {
                        if (e.kind == Event::Connected) Log("steamnet: p2pself: connection %u connected", e.conn);
                        if (e.kind == Event::Disconnected) Log("steamnet: p2pself: connection %u closed", e.conn);
                        if (e.kind == Event::Received && e.data.size() == sizeof(hello)) received = true;
                    }
                    if (!sent && IsConnected(c)) sent = Send(c, hello, sizeof(hello), true);
                    Sleep(20);
                }
                Log("steamnet: p2pself: %s (relay %s)", received ? "PASS (message looped through Steam)"
                                                                 : "no loopback within 20 s (expected on one account; test with a friend)",
                    AvailName(RelayAvail()));
            }
        }
        Shutdown();
    }
    InterlockedExchange(&g_testRunning, 0);
    return 0;
}
}  // namespace

// ---- public ---------------------------------------------------------------------------------------
void Start() { AddFrameCallback(&Frame); }

bool Ready() { return g_ready != 0; }

std::string StatusText() {
    std::lock_guard<std::mutex> l(g_mu);
    return g_ready ? g_statusText : "Steam: " + g_why;
}

uint64_t LocalSteamId() { return g_ready ? g_localId : 0; }

std::string SteamIdString(uint64_t id) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(id));
    return buf;
}

bool ParseSteamId(const char* s, uint64_t& id) {
    if (!s) return false;
    while (*s == ' ') ++s;
    char* end = nullptr;
    const unsigned long long v = strtoull(s, &end, 10);
    if (end == s) return false;
    while (end && *end == ' ') ++end;
    if (end && *end) return false;
    // Public universe (1), individual account (type 1), desktop instance (1): 0x011000010xxxxxxx.
    if ((v >> 56) != 1 || ((v >> 52) & 0xF) != 1 || (v & 0xFFFFFFFFull) == 0) return false;
    id = v;
    return true;
}

std::string ConnectStringFor(uint64_t hostId) { return "-coopjoinsteam=" + SteamIdString(hostId); }

bool ParseConnectString(const char* s, uint64_t& hostId) {
    if (!s) return false;
    const char* k = strstr(s, "coopjoinsteam=");
    if (!k) return false;
    char num[32] = {};
    k += 14;
    for (size_t i = 0; i + 1 < sizeof(num) && k[i] >= '0' && k[i] <= '9'; ++i) num[i] = k[i];
    return ParseSteamId(num, hostId);
}

bool TakeJoinRequest(uint64_t& hostId) {
    std::lock_guard<std::mutex> l(g_mu);
    if (!g_joinRequest) return false;
    hostId = g_joinRequest;
    g_joinRequest = 0;
    return true;
}

void SetAdvertisedHost(uint64_t hostId, bool hosting, uint32_t players) {
    std::lock_guard<std::mutex> l(g_mu);
    g_advHost = hostId;
    g_advHosting = hosting;
    g_advPlayers = players;
}

std::vector<FriendHost> FriendsHosting() {
    std::lock_guard<std::mutex> l(g_mu);
    g_friendsWanted = GetTickCount();
    return g_friendHosts;
}

void OpenInviteOverlay() {
    std::lock_guard<std::mutex> l(g_mu);
    g_openOverlay = true;
}

bool WaitReady(const volatile long* stop, uint32_t timeoutMs, std::string& why) {
    const DWORD start = GetTickCount();
    // Also waits for a running self test to finish: it uses the transport state.
    while (!g_ready || g_testRunning) {
        if ((stop && *stop) || GetTickCount() - start > timeoutMs) {
            std::lock_guard<std::mutex> l(g_mu);
            why = g_testRunning ? std::string("a !steamnet self test is still running") : g_why;
            return false;
        }
        Sleep(50);
    }
    return true;
}

bool Listen(int maxPeers, std::string& err, bool friendsOnly) {
    if (!g_ready) {
        err = "Steam not ready";
        return false;
    }
    g_maxPeers = maxPeers;
    g_friendsOnly = friendsOnly;
    if (friendsOnly && (!g_api.GetConnectionInfo || !g_api.HasFriend)) {
        err = "FriendsOnly=1 needs a newer steam_api.dll";
        return false;
    }
    if (!g_group) g_group = g_api.CreatePollGroup(g_sockets);
    if (!g_group) {
        err = "CreatePollGroup failed";
        return false;
    }
    if (!g_listen) g_listen = g_api.CreateListenSocketP2P(g_sockets, 0, 0, nullptr);
    if (!g_listen) {
        err = "CreateListenSocketP2P failed";
        return false;
    }
    Log("steamnet: listening for P2P connections (virtual port 0, up to %d peers)", maxPeers);
    return true;
}

Conn Connect(uint64_t hostId, std::string& err) {
    if (!g_ready) {
        err = "Steam not ready";
        return 0;
    }
    if (!g_group) g_group = g_api.CreatePollGroup(g_sockets);
    // Log privacy: the host's SteamID64 and 32-bit account ID never reach the log (log.h).
    LogAddSecret(std::to_string(hostId).c_str(), "<steamid>");
    if (hostId & 0xFFFFFFFFull) LogAddSecret(std::to_string(hostId & 0xFFFFFFFFull).c_str(), "<steamid>");
    const Identity id = SteamIdentity(hostId);
    const HSteamNetConnection c = g_api.ConnectP2P(g_sockets, &id, 0, 0, nullptr);
    if (!c) {
        err = "ConnectP2P failed";
        return 0;
    }
    if (g_group) g_api.SetConnectionPollGroup(g_sockets, c, g_group);
    g_conns[c] = ConnState{};
    Log("steamnet: connecting to host via Steam (connection %u)", c);
    return c;
}

void Poll(std::vector<Event>& out) {
    if (!g_ready) return;
    std::vector<HSteamNetConnection> named;
    {
        std::lock_guard<std::mutex> l(g_mu);
        named.swap(g_cbConns);
    }
    // New incoming connections (host).
    for (HSteamNetConnection c : named) {
        if (g_conns.count(c)) continue;
        QuickStatus qs{};
        if (!g_api.GetQuickConnectionStatus(g_sockets, c, &qs) || qs.state != kStateConnecting) continue;
        if (!g_listen) continue;  // not ours to accept
        int incoming = 0;
        for (auto& kv : g_conns) incoming += kv.second.incoming ? 1 : 0;
        if (incoming >= g_maxPeers) {
            Log("steamnet: refusing a connection (server full)");
            g_api.CloseConnection(g_sockets, c, 0, "server full", false);
            continue;
        }
        if (g_friendsOnly) {
            const uint64_t who = RemoteSteamId(c);
            if (!who || !g_api.HasFriend || !g_api.HasFriend(g_friends, who, kFriendFlagImmediate)) {
                static DWORD saidAt = 0;
                if (GetTickCount() - saidAt > 5000) {
                    saidAt = GetTickCount();
                    Log("steamnet: refusing a connection: not on the friends list (FriendsOnly=1)");
                }
                g_api.CloseConnection(g_sockets, c, 0, "friends only", false);
                continue;
            }
        }
        const int r = g_api.AcceptConnection(g_sockets, c);
        if (r != kEResultOK) {
            Log("steamnet: AcceptConnection(%u) failed (EResult %d)", c, r);
            continue;
        }
        g_api.SetConnectionPollGroup(g_sockets, c, g_group);
        ConnState st;
        st.incoming = true;
        g_conns[c] = st;
        Log("steamnet: accepted incoming connection %u", c);
    }
    // State changes: every 50 ms, or at once when a callback named a connection.
    const DWORD now = GetTickCount();
    if (!named.empty() || now - g_lastStatusPoll >= 50) {
        g_lastStatusPoll = now;
        for (auto it = g_conns.begin(); it != g_conns.end();) {
            QuickStatus qs{};
            const bool ok = g_api.GetQuickConnectionStatus(g_sockets, it->first, &qs);
            const int st = ok ? qs.state : 0;
            if (st == kStateConnected && !it->second.announced) {
                it->second.announced = true;
                Event e;
                e.kind = Event::Connected;
                e.conn = it->first;
                out.push_back(std::move(e));
            } else if (st != kStateConnecting && st != kStateFindingRoute && st != kStateConnected) {
                // Closed by the peer, problem detected locally, or gone. Report it unless it was an
                // incoming connection that never finished connecting.
                Log("steamnet: connection %u ended (state %d)", it->first, st);
                if (it->second.announced || !it->second.incoming) {
                    Event e;
                    e.kind = Event::Disconnected;
                    e.conn = it->first;
                    out.push_back(std::move(e));
                }
                g_api.CloseConnection(g_sockets, it->first, 0, nullptr, false);
                it = g_conns.erase(it);
                continue;
            }
            ++it;
        }
    }
    // Messages.
    if (!g_group) return;
    for (int round = 0; round < 16; ++round) {
        Message* msgs[64];
        const int n = g_api.ReceiveMessagesOnPollGroup(g_sockets, g_group, msgs, 64);
        if (n <= 0) break;
        for (int i = 0; i < n; ++i) {
            Message* m = msgs[i];
            if (!m) continue;
            auto it = g_conns.find(m->conn);
            if (it != g_conns.end() && m->size > 0 && m->data) {
                if (!it->second.announced) {  // data implies connected
                    it->second.announced = true;
                    Event c;
                    c.kind = Event::Connected;
                    c.conn = m->conn;
                    out.push_back(std::move(c));
                }
                Event e;
                e.kind = Event::Received;
                e.conn = m->conn;
                e.data.assign(static_cast<const uint8_t*>(m->data), static_cast<const uint8_t*>(m->data) + m->size);
                out.push_back(std::move(e));
            }
            g_api.MessageRelease(m);
        }
        if (n < 64) break;
    }
}

bool Send(Conn c, const void* data, size_t len, bool reliable) {
    if (!g_ready || !c) return false;
    const int r = g_api.SendMessageToConnection(g_sockets, c, data, static_cast<uint32_t>(len),
                                                reliable ? kSendReliableNoNagle : kSendUnreliableNoNagle, nullptr);
    return r == kEResultOK;
}

bool IsConnected(Conn c) {
    auto it = g_conns.find(c);
    return it != g_conns.end() && it->second.announced;
}

uint32_t PingMs(Conn c) {
    if (!g_ready || !c) return 0;
    QuickStatus qs{};
    if (!g_api.GetQuickConnectionStatus(g_sockets, c, &qs) || qs.ping < 0) return 0;
    return static_cast<uint32_t>(qs.ping);
}

void Close(Conn c, bool linger) {
    if (!g_ready || !c) return;
    g_api.CloseConnection(g_sockets, c, 0, "closed", linger);
    g_conns.erase(c);
}

void Shutdown() {
    if (!g_ready) return;
    for (auto& kv : g_conns) g_api.CloseConnection(g_sockets, kv.first, 0, "leaving", true);
    g_conns.clear();
    if (g_listen) g_api.CloseListenSocket(g_sockets, g_listen);
    g_listen = 0;
    if (g_group) g_api.DestroyPollGroup(g_sockets, g_group);
    g_group = 0;
    std::lock_guard<std::mutex> l(g_mu);
    g_cbConns.clear();
}

bool HandleCommand(const char* line) {
    if (strncmp(line, "steamnet", 8) != 0) return false;
    const char* arg = line + 8;
    while (*arg == ' ') ++arg;
    if (*arg == 0 || strcmp(arg, "status") == 0) {
        Log("steamnet: %s", StatusText().c_str());
        if (g_ready) {
            bool cbs;
            {
                std::lock_guard<std::mutex> l(g_mu);
                cbs = g_callbacksSeen;
            }
            Log("steamnet: relay network %s, authentication %s, connection callbacks seen %d, AppID %u",
                AvailName(RelayAvail()), AvailName(AuthAvail()), cbs, g_appId);
        }
        return true;
    }
    if (strcmp(arg, "selftest") == 0 || strcmp(arg, "p2pself") == 0) {
        if (!g_ready) {
            Log("steamnet: %s", StatusText().c_str());
        } else if (GetNetStatus().mode != "off") {
            Log("steamnet: stop multiplayer first (the self tests use the Steam transport themselves)");
        } else if (InterlockedCompareExchange(&g_testRunning, 1, 0) != 0) {
            Log("steamnet: a self test is already running");
        } else {
            const bool p2p = strcmp(arg, "p2pself") == 0;
            Log("steamnet: %s started", p2p ? "p2pself" : "selftest");
            HANDLE t = CreateThread(nullptr, 0, SelfTestThread, p2p ? reinterpret_cast<LPVOID>(1) : nullptr, 0, nullptr);
            if (t) CloseHandle(t);
            else InterlockedExchange(&g_testRunning, 0);
        }
        return true;
    }
    if (strcmp(arg, "friends") == 0) {
        auto list = FriendsHosting();  // also asks Frame() to refresh for a few seconds
        Log("steamnet: %u friend(s) currently advertise a co-op game (list refreshes every 2 s)",
            static_cast<unsigned>(list.size()));
        return true;
    }
    if (strcmp(arg, "presence") == 0) {
        Log("steamnet: rich presence connect '%s' status '%s'", g_rpConnect.empty() ? "(none)" : "(set)",
            g_rpStatus.c_str());
        return true;
    }
    Log("steamnet: commands: status | selftest | p2pself | friends | presence");
    return true;
}
}  // namespace steamnet
}  // namespace coop
