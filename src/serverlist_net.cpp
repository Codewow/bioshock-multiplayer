// Server list backends. See serverlist_net.h.
//
// Steam: the game's steam_api.dll is SDK ~1.48 (flat API, cdecl). Exports used (checked in
// Build\Final\steam_api.dll): SteamAPI_SteamMatchmaking_v009, SteamAPI_SteamUtils_v009,
// SteamAPI_SteamFriends_v017, SteamAPI_SteamNetworkingUtils_v003 and their ISteamMatchmaking_*
// (CreateLobby, SetLobbyData, GetLobbyData, SetLobbyType, SetLobbyJoinable, LeaveLobby,
// AddRequestLobbyListStringFilter, AddRequestLobbyListDistanceFilter,
// AddRequestLobbyListResultCountFilter, RequestLobbyList, GetLobbyByIndex, RequestLobbyData),
// ISteamUtils_IsAPICallCompleted/GetAPICallResult/GetAppID, ISteamFriends_GetFriendCount/
// GetFriendByIndex/GetFriendGamePlayed, ISteamNetworkingUtils_GetLocalPingLocation/
// ConvertPingLocationToString/ParsePingLocationString/EstimatePingTimeFromLocalHost. Call results
// are polled (IsAPICallCompleted), so no callback objects or struct layouts beyond the two results:
// LobbyCreated_t {EResult; uint64 lobby} (16 bytes, pack 8) and LobbyMatchList_t {uint32} (4 bytes).
//
// Log privacy: no lobby ids, SteamIDs or addresses are logged here (and every line goes through
// the sanitizer anyway).
#include "serverlist_net.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#include "log.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "winhttp.lib")

namespace coop {
namespace serverlist {
namespace {
uint32_t Rand32() {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    static uint32_t s = static_cast<uint32_t>(c.QuadPart) ^ (GetCurrentProcessId() * 2654435761u);
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
}

// =====================================================================================================
// Steam lobbies
// =====================================================================================================
constexpr int kLobbyFriendsOnly = 1, kLobbyPublic = 2;
constexpr int kCmpEqual = 0;
constexpr int kDistanceWorldwide = 3;
constexpr int kCbLobbyCreated = 513, kCbLobbyMatchList = 510;
constexpr int kFriendFlagImmediate = 0x04;
constexpr long long kStaleLobbySec = 200;  // lobby heartbeat older than this: not listed

struct SteamFns {
    void*(__cdecl* Matchmaking)() = nullptr;
    void*(__cdecl* Utils)() = nullptr;
    void*(__cdecl* Friends)() = nullptr;
    void*(__cdecl* NetUtils)() = nullptr;
    uint64_t(__cdecl* CreateLobby)(void*, int, int) = nullptr;
    bool(__cdecl* SetLobbyData)(void*, uint64_t, const char*, const char*) = nullptr;
    const char*(__cdecl* GetLobbyData)(void*, uint64_t, const char*) = nullptr;
    bool(__cdecl* SetLobbyType)(void*, uint64_t, int) = nullptr;
    bool(__cdecl* SetLobbyJoinable)(void*, uint64_t, bool) = nullptr;
    void(__cdecl* LeaveLobby)(void*, uint64_t) = nullptr;
    void(__cdecl* AddStringFilter)(void*, const char*, const char*, int) = nullptr;
    void(__cdecl* AddDistanceFilter)(void*, int) = nullptr;
    void(__cdecl* AddResultCountFilter)(void*, int) = nullptr;
    uint64_t(__cdecl* RequestLobbyList)(void*) = nullptr;
    uint64_t(__cdecl* GetLobbyByIndex)(void*, int) = nullptr;
    bool(__cdecl* RequestLobbyData)(void*, uint64_t) = nullptr;
    bool(__cdecl* IsAPICallCompleted)(void*, uint64_t, bool*) = nullptr;
    bool(__cdecl* GetAPICallResult)(void*, uint64_t, void*, int, int, bool*) = nullptr;
    uint32_t(__cdecl* GetAppID)(void*) = nullptr;
    uint32_t(__cdecl* GetServerRealTime)(void*) = nullptr;
    int(__cdecl* GetFriendCount)(void*, int) = nullptr;
    uint64_t(__cdecl* GetFriendByIndex)(void*, int, int) = nullptr;
    bool(__cdecl* GetFriendGamePlayed)(void*, uint64_t, void*) = nullptr;
    // optional (ping column)
    float(__cdecl* GetLocalPingLocation)(void*, void*) = nullptr;
    void(__cdecl* ConvertPingLocationToString)(void*, const void*, char*, int) = nullptr;
    bool(__cdecl* ParsePingLocationString)(void*, const char*, void*) = nullptr;
    int(__cdecl* EstimatePingTimeFromLocalHost)(void*, const void*) = nullptr;
};

struct alignas(8) PingLocation {  // SteamNetworkPingLocation_t: opaque 512 bytes
    uint8_t data[512];
};

class SteamLobbyBackend : public ListingBackend {
public:
    explicit SteamLobbyBackend(bool (*ready)()) : ready_(ready) {}
    const char* Name() const override { return "steam"; }
    bool Available(std::string* why) const override {
        if (!resolved_ && !(ready_ && ready_())) {
            if (why) *why = "Steam is not ready";
            return false;
        }
        if (!ok_ && resolved_) {
            if (why) *why = "steam_api.dll lacks " + missing_;
            return false;
        }
        return true;
    }
    void Register(const Listing& l, Visibility v) override {
        if (v == Visibility::Off || l.transport != "steam" || !l.steamHost) {
            Unregister();
            note_ = v != Visibility::Off && l.transport != "steam" ? "lists Steam-hosted games only" : "";
            return;
        }
        note_.clear();
        want_ = true;
        vis_ = v;
        listing_ = l;
    }
    void Unregister() override {
        want_ = false;
        if (lobby_ && Init()) {
            f_.LeaveLobby(mm_, lobby_);
            Log("serverlist: steam: lobby closed (listing off)");
        }
        lobby_ = 0;
        written_.clear();
    }
    bool Registered() const override { return lobby_ != 0; }
    void StartQuery(const Query& q) override {
        results_.clear();
        pending_.clear();
        stale_ = 0;
        query_ = q;
        if (!Init()) {
            running_ = false;
            return;
        }
        f_.AddStringFilter(mm_, "bsmp", q.game.c_str(), kCmpEqual);
        f_.AddDistanceFilter(mm_, kDistanceWorldwide);
        f_.AddResultCountFilter(mm_, 100);
        listCall_ = f_.RequestLobbyList(mm_);
        queryStart_ = GetTickCount();
        running_ = true;
        // Friends' lobbies (friends-only lobbies never show in RequestLobbyList).
        const uint32_t app = f_.GetAppID(utils_);
        const int n = f_.GetFriendCount(friends_, kFriendFlagImmediate);
        for (int i = 0; i < n && i < 2000; ++i) {
            const uint64_t fr = f_.GetFriendByIndex(friends_, i, kFriendFlagImmediate);
            alignas(8) uint8_t game[64] = {};  // FriendGameInfo_t: CGameID, IP, ports, CSteamID lobby at +16
            if (!fr || !f_.GetFriendGamePlayed(friends_, fr, game)) continue;
            uint64_t gameId, lobby;
            memcpy(&gameId, game, 8);
            memcpy(&lobby, game + 16, 8);
            if ((gameId & 0xFFFFFF) != app || !lobby) continue;
            f_.RequestLobbyData(mm_, lobby);
            pending_.push_back(lobby);
        }
        Log("serverlist: steam: query started (%d friend lobbies to read)", static_cast<int>(pending_.size()));
    }
    bool QueryRunning() const override { return running_; }
    std::vector<ServerEntry> Results() const override { return results_; }
    std::string StatusText() const override {
        std::string why;
        if (!Available(&why)) return "off: " + why;
        if (!note_.empty()) return note_;
        if (lobby_) return std::string("listed (") + (lobbyVis_ == Visibility::Public ? "public" : "friends") + " lobby)";
        if (createCall_) return "creating lobby...";
        if (!lastError_.empty()) return lastError_;
        return running_ ? "searching..." : std::to_string(results_.size()) + " found";
    }
    void Tick(uint32_t now) override {
        if (!Init()) return;
        TickHost(now);
        TickQuery(now);
    }

private:
    template <typename T>
    bool R(HMODULE dll, T& fn, const char* name, bool required = true) {
        fn = reinterpret_cast<T>(GetProcAddress(dll, name));
        if (!fn && required && missing_.empty()) missing_ = name;
        return fn || !required;
    }
    bool Init() {
        if (resolved_) return ok_;
        if (!ready_ || !ready_()) return false;
        resolved_ = true;
        HMODULE dll = GetModuleHandleW(L"steam_api.dll");
        if (!dll) {
            missing_ = "steam_api.dll";
            return ok_ = false;
        }
        bool ok = true;
        ok &= R(dll, f_.Matchmaking, "SteamAPI_SteamMatchmaking_v009");
        ok &= R(dll, f_.Utils, "SteamAPI_SteamUtils_v009");
        ok &= R(dll, f_.Friends, "SteamAPI_SteamFriends_v017");
        ok &= R(dll, f_.NetUtils, "SteamAPI_SteamNetworkingUtils_v003");
        ok &= R(dll, f_.CreateLobby, "SteamAPI_ISteamMatchmaking_CreateLobby");
        ok &= R(dll, f_.SetLobbyData, "SteamAPI_ISteamMatchmaking_SetLobbyData");
        ok &= R(dll, f_.GetLobbyData, "SteamAPI_ISteamMatchmaking_GetLobbyData");
        ok &= R(dll, f_.SetLobbyType, "SteamAPI_ISteamMatchmaking_SetLobbyType");
        ok &= R(dll, f_.SetLobbyJoinable, "SteamAPI_ISteamMatchmaking_SetLobbyJoinable");
        ok &= R(dll, f_.LeaveLobby, "SteamAPI_ISteamMatchmaking_LeaveLobby");
        ok &= R(dll, f_.AddStringFilter, "SteamAPI_ISteamMatchmaking_AddRequestLobbyListStringFilter");
        ok &= R(dll, f_.AddDistanceFilter, "SteamAPI_ISteamMatchmaking_AddRequestLobbyListDistanceFilter");
        ok &= R(dll, f_.AddResultCountFilter, "SteamAPI_ISteamMatchmaking_AddRequestLobbyListResultCountFilter");
        ok &= R(dll, f_.RequestLobbyList, "SteamAPI_ISteamMatchmaking_RequestLobbyList");
        ok &= R(dll, f_.GetLobbyByIndex, "SteamAPI_ISteamMatchmaking_GetLobbyByIndex");
        ok &= R(dll, f_.RequestLobbyData, "SteamAPI_ISteamMatchmaking_RequestLobbyData");
        ok &= R(dll, f_.IsAPICallCompleted, "SteamAPI_ISteamUtils_IsAPICallCompleted");
        ok &= R(dll, f_.GetAPICallResult, "SteamAPI_ISteamUtils_GetAPICallResult");
        ok &= R(dll, f_.GetAppID, "SteamAPI_ISteamUtils_GetAppID");
        R(dll, f_.GetServerRealTime, "SteamAPI_ISteamUtils_GetServerRealTime", false);
        ok &= R(dll, f_.GetFriendCount, "SteamAPI_ISteamFriends_GetFriendCount");
        ok &= R(dll, f_.GetFriendByIndex, "SteamAPI_ISteamFriends_GetFriendByIndex");
        ok &= R(dll, f_.GetFriendGamePlayed, "SteamAPI_ISteamFriends_GetFriendGamePlayed");
        R(dll, f_.GetLocalPingLocation, "SteamAPI_ISteamNetworkingUtils_GetLocalPingLocation", false);
        R(dll, f_.ConvertPingLocationToString, "SteamAPI_ISteamNetworkingUtils_ConvertPingLocationToString", false);
        R(dll, f_.ParsePingLocationString, "SteamAPI_ISteamNetworkingUtils_ParsePingLocationString", false);
        R(dll, f_.EstimatePingTimeFromLocalHost, "SteamAPI_ISteamNetworkingUtils_EstimatePingTimeFromLocalHost", false);
        if (ok) {
            mm_ = f_.Matchmaking();
            utils_ = f_.Utils();
            friends_ = f_.Friends();
            net_ = f_.NetUtils();
            if (!mm_ || !utils_ || !friends_) {
                ok = false;
                missing_ = "the SteamMatchmaking009 interface";
            }
        }
        ok_ = ok;
        if (ok) Log("serverlist: steam: lobbies available (SteamMatchmaking009)%s", f_.EstimatePingTimeFromLocalHost ? ", relay ping estimates on" : "");
        else Log("serverlist: steam: lobbies unavailable (missing %s)", missing_.c_str());
        return ok_;
    }

    // Result of a finished call; false while running. failed = the call failed.
    bool CallDone(uint64_t call, void* buf, int size, int id, bool& failed) {
        bool f = false;
        if (!f_.IsAPICallCompleted(utils_, call, &f)) return false;
        failed = f;
        if (f) return true;
        bool f2 = false;
        if (!f_.GetAPICallResult(utils_, call, buf, size, id, &f2) || f2) failed = true;
        return true;
    }

    std::string LocalPingLocation(uint32_t now) {
        if (!f_.GetLocalPingLocation || !f_.ConvertPingLocationToString || !net_) return std::string();
        if (!ploc_.empty() && now - plocAt_ < 60000) return ploc_;
        PingLocation loc{};
        const float age = f_.GetLocalPingLocation(net_, &loc);
        if (age < 0) return ploc_;  // not measured yet
        char buf[1024] = {};
        f_.ConvertPingLocationToString(net_, &loc, buf, sizeof(buf));
        buf[sizeof(buf) - 1] = 0;
        ploc_ = buf;
        plocAt_ = now;
        return ploc_;
    }

    void TickHost(uint32_t now) {
        if (createCall_) {
            alignas(8) uint8_t buf[16] = {};
            bool failed = false;
            if (CallDone(createCall_, buf, 16, kCbLobbyCreated, failed)) {
                createCall_ = 0;
                int32_t result = 0;
                uint64_t lobby = 0;
                memcpy(&result, buf, 4);
                memcpy(&lobby, buf + 8, 8);
                if (failed || result != 1 || !lobby) {
                    lastError_ = "lobby create failed (EResult " + std::to_string(result) + ")";
                    Log("serverlist: steam: CreateLobby failed (EResult %d, io %d); retry in 30 s", result, failed);
                    retryAt_ = now + 30000;
                } else if (!want_) {
                    f_.LeaveLobby(mm_, lobby);
                } else {
                    lobby_ = lobby;
                    lobbyVis_ = createdVis_;
                    lastError_.clear();
                    written_.clear();
                    Log("serverlist: steam: %s lobby created", lobbyVis_ == Visibility::Public ? "public" : "friends-only");
                }
            }
            return;
        }
        if (!want_) return;
        if (!lobby_) {
            if (static_cast<int32_t>(now - retryAt_) < 0) return;
            createdVis_ = vis_;
            const int max = std::clamp(listing_.maxPlayers > 0 ? listing_.maxPlayers : 4, 1, 250);
            createCall_ = f_.CreateLobby(mm_, vis_ == Visibility::Public ? kLobbyPublic : kLobbyFriendsOnly, max);
            if (!createCall_) {
                lastError_ = "CreateLobby refused";
                retryAt_ = now + 30000;
            }
            return;
        }
        if (vis_ != lobbyVis_) {
            if (f_.SetLobbyType(mm_, lobby_, vis_ == Visibility::Public ? kLobbyPublic : kLobbyFriendsOnly)) {
                lobbyVis_ = vis_;
                Log("serverlist: steam: lobby is now %s", vis_ == Visibility::Public ? "public" : "friends-only");
            }
        }
        if (now - lastWrite_ < 1000) return;
        lastWrite_ = now;
        Listing l = listing_;
        l.pingLocation = LocalPingLocation(now);
        KeyValues kv = EncodeListing(l);
        kv.emplace_back("vis", VisibilityName(lobbyVis_));
        // Heartbeat (Steam server time, once a minute): a lobby left behind by a copy that died while the same
        // account still runs the game (Steam keeps it then) stops being listed after kStaleLobbySec.
        if (f_.GetServerRealTime) kv.emplace_back("hb", std::to_string(f_.GetServerRealTime(utils_) / 60 * 60));
        int changed = 0;
        for (const auto& p : kv) {
            const std::string* old = FindKey(written_, p.first.c_str());
            if (old && *old == p.second) continue;
            if (f_.SetLobbyData(mm_, lobby_, p.first.c_str(), p.second.c_str())) ++changed;
        }
        if (changed) {
            if (written_.empty()) f_.SetLobbyJoinable(mm_, lobby_, true);
            written_ = kv;
        }
    }

    void ReadLobby(uint64_t lobby, bool viaFriend) {
        KeyValues kv;
        for (const char* k : ListingKeys()) {
            const char* v = f_.GetLobbyData(mm_, lobby, k);
            if (v && *v) kv.emplace_back(k, v);
        }
        ServerEntry e;
        if (!DecodeListing(kv, query_.game, e.info)) return;
        const char* hb = f_.GetLobbyData(mm_, lobby, "hb");
        if (hb && *hb && f_.GetServerRealTime) {
            const long long beat = atoll(hb), now = f_.GetServerRealTime(utils_);
            if (beat > 0 && now - beat > kStaleLobbySec) {
                ++stale_;
                return;
            }
        }
        e.source = "steam";
        e.lobby = lobby;
        const char* vis = f_.GetLobbyData(mm_, lobby, "vis");
        e.friendsOnly = vis ? strcmp(vis, "friends") == 0 : viaFriend;
        if (!e.info.pingLocation.empty() && f_.ParsePingLocationString && f_.EstimatePingTimeFromLocalHost && net_) {
            PingLocation loc{};
            if (f_.ParsePingLocationString(net_, e.info.pingLocation.c_str(), &loc)) {
                const int ms = f_.EstimatePingTimeFromLocalHost(net_, &loc);
                if (ms >= 0) e.pingMs = ms;
            }
        }
        e.info.pingLocation.clear();
        e.key = EntryKey(e);
        MergeEntries(results_, {e});
    }

    void TickQuery(uint32_t now) {
        if (!running_) return;
        if (listCall_) {
            alignas(8) uint8_t buf[8] = {};
            bool failed = false;
            if (CallDone(listCall_, buf, 4, kCbLobbyMatchList, failed)) {
                listCall_ = 0;
                uint32_t n = 0;
                memcpy(&n, buf, 4);
                if (failed) {
                    lastError_ = "lobby list failed";
                    Log("serverlist: steam: RequestLobbyList failed");
                } else {
                    for (uint32_t i = 0; i < n && i < 200; ++i) {
                        const uint64_t lobby = f_.GetLobbyByIndex(mm_, static_cast<int>(i));
                        if (lobby) ReadLobby(lobby, false);
                    }
                    Log("serverlist: steam: %u public lobbies, %d listed, %d stale skipped", n, static_cast<int>(results_.size()), stale_);
                }
            }
        }
        for (auto it = pending_.begin(); it != pending_.end();) {
            const char* g = f_.GetLobbyData(mm_, *it, "bsmp");
            if (g && *g) {
                ReadLobby(*it, true);
                it = pending_.erase(it);
            } else {
                ++it;
            }
        }
        // Signed: `now` may be from just before StartQuery set queryStart_ in the same frame.
        const int32_t age = static_cast<int32_t>(now - queryStart_);
        if (age > 4000) pending_.clear();  // friends' lobbies that never answered
        if (age > 15000) listCall_ = 0;
        if (!listCall_ && pending_.empty()) running_ = false;
    }

    bool (*ready_)();
    bool resolved_ = false, ok_ = false;
    std::string missing_;
    SteamFns f_;
    void *mm_ = nullptr, *utils_ = nullptr, *friends_ = nullptr, *net_ = nullptr;
    // host
    bool want_ = false;
    Visibility vis_ = Visibility::Off, lobbyVis_ = Visibility::Off, createdVis_ = Visibility::Off;
    Listing listing_;
    uint64_t lobby_ = 0, createCall_ = 0;
    uint32_t retryAt_ = 0, lastWrite_ = 0;
    KeyValues written_;
    std::string ploc_;
    uint32_t plocAt_ = 0;
    std::string note_, lastError_;
    // client
    Query query_;
    uint64_t listCall_ = 0;
    std::vector<uint64_t> pending_;
    std::vector<ServerEntry> results_;
    bool running_ = false;
    uint32_t queryStart_ = 0;
    int stale_ = 0;
};

// =====================================================================================================
// LAN discovery
// =====================================================================================================
class LanBackend : public ListingBackend {
public:
    LanBackend(int port, const std::string& bind) : port_(port), bind_(bind) {
        WSADATA wsa;
        wsaOk_ = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }
    ~LanBackend() override {
        CloseHost();
        if (client_ != INVALID_SOCKET) closesocket(client_);
        if (wsaOk_) WSACleanup();
    }
    const char* Name() const override { return "lan"; }
    bool Available(std::string* why) const override {
        if (!wsaOk_) {
            if (why) *why = "Winsock unavailable";
            return false;
        }
        return true;
    }
    void Register(const Listing& l, Visibility v) override {
        if (v == Visibility::Off) {
            Unregister();
            return;
        }
        listing_ = l;
        if (host_ == INVALID_SOCKET && wsaOk_ && GetTickCount() - lastOpenTry_ > 10000) OpenHost();
    }
    void Unregister() override { CloseHost(); }
    bool Registered() const override { return host_ != INVALID_SOCKET; }
    void StartQuery(const Query& q) override {
        query_ = q;
        results_.clear();
        if (!wsaOk_) return;
        if (client_ == INVALID_SOCKET) {
            client_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (client_ == INVALID_SOCKET) return;
            BOOL on = TRUE;
            setsockopt(client_, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&on), sizeof(on));
            u_long nb = 1;
            ioctlsocket(client_, FIONBIO, &nb);
            sockaddr_in a{};
            a.sin_family = AF_INET;
            bind(client_, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        }
        nonce_ = Rand32();
        const std::string pkt = LanQuery(q.game, nonce_);
        std::vector<uint32_t> targets = {INADDR_BROADCAST, htonl(INADDR_LOOPBACK)};
        // Directed broadcasts per adapter (limited broadcast leaves on one interface only on some setups).
        ULONG size = 16 * 1024;
        std::vector<uint8_t> buf(size);
        auto* aa = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                 nullptr, aa, &size) == NO_ERROR) {
            for (auto* a = aa; a; a = a->Next) {
                if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
                for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
                    if (u->Address.lpSockaddr->sa_family != AF_INET || u->OnLinkPrefixLength == 0 ||
                        u->OnLinkPrefixLength > 30)
                        continue;
                    const uint32_t ip = ntohl(reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr.s_addr);
                    const uint32_t mask = 0xFFFFFFFFu << (32 - u->OnLinkPrefixLength);
                    const uint32_t bc = htonl((ip & mask) | ~mask);
                    if (std::find(targets.begin(), targets.end(), bc) == targets.end() && targets.size() < 16)
                        targets.push_back(bc);
                }
            }
        }
        int sent = 0;
        for (uint32_t t : targets) {
            sockaddr_in to{};
            to.sin_family = AF_INET;
            to.sin_port = htons(static_cast<u_short>(port_));
            to.sin_addr.s_addr = t;
            if (sendto(client_, pkt.data(), static_cast<int>(pkt.size()), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to)) > 0)
                ++sent;
        }
        sentAt_ = GetTickCount();
        running_ = true;
        Log("serverlist: lan: query sent to %d target(s) on UDP port %d", sent, port_);
    }
    bool QueryRunning() const override { return running_; }
    std::vector<ServerEntry> Results() const override { return results_; }
    std::string StatusText() const override {
        if (!wsaOk_) return "off: Winsock unavailable";
        std::string s = host_ != INVALID_SOCKET ? "answering on port " + std::to_string(port_) : "not answering";
        if (!hostErr_.empty() && host_ == INVALID_SOCKET) s = hostErr_;
        return s + (running_ ? "; searching..." : "; " + std::to_string(results_.size()) + " found");
    }
    void Tick(uint32_t now) override {
        if (host_ != INVALID_SOCKET) Serve(now);
        const int32_t age = static_cast<int32_t>(now - sentAt_);  // signed: `now` may predate StartQuery
        if (client_ != INVALID_SOCKET && (running_ || age < 5000)) Collect(now);
        if (running_ && age > 1500) {
            running_ = false;
            Log("serverlist: lan: %d game(s) answered", static_cast<int>(results_.size()));
        }
    }

private:
    void OpenHost() {
        lastOpenTry_ = GetTickCount();
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) return;
        BOOL on = TRUE;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof(on));
        u_long nb = 1;
        ioctlsocket(s, FIONBIO, &nb);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(static_cast<u_short>(port_));
        if (bind_ == "0.0.0.0" || inet_pton(AF_INET, bind_.c_str(), &a.sin_addr) != 1) a.sin_addr.s_addr = INADDR_ANY;
        if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
            hostErr_ = "cannot use UDP port " + std::to_string(port_);
            Log("serverlist: lan: cannot bind UDP port %d (err %d)", port_, WSAGetLastError());
            closesocket(s);
            return;
        }
        host_ = s;
        hostErr_.clear();
        Log("serverlist: lan: answering discovery queries on UDP port %d (%s)", port_,
            a.sin_addr.s_addr == INADDR_ANY ? "all interfaces" : "bind address only");
    }
    void CloseHost() {
        if (host_ == INVALID_SOCKET) return;
        closesocket(host_);
        host_ = INVALID_SOCKET;
        Log("serverlist: lan: stopped answering discovery queries");
    }
    // This PC's IPv4 subnets (host byte order), for LanSourceAllowed; read at most every 30 s (adapters come and go).
    void RefreshLinks(uint32_t now) {
        if (linksAt_ && now - linksAt_ < 30000) return;
        linksAt_ = now ? now : 1;
        links_.clear();
        ULONG size = 16 * 1024;
        std::vector<uint8_t> buf(size);
        auto* aa = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr, aa,
                                 &size) != NO_ERROR)
            return;
        for (auto* a = aa; a; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp) continue;
            for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
                if (u->Address.lpSockaddr->sa_family != AF_INET || u->OnLinkPrefixLength == 0 || u->OnLinkPrefixLength > 32) continue;
                const uint32_t ip = ntohl(reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr.s_addr);
                const uint32_t mask = u->OnLinkPrefixLength >= 32 ? 0xFFFFFFFFu : 0xFFFFFFFFu << (32 - u->OnLinkPrefixLength);
                if (links_.size() < 32) links_.push_back({ip & mask, mask});
            }
        }
    }
    void Serve(uint32_t now) {
        if (now - windowStart_ > 1000) windowStart_ = now, replies_ = 0;
        for (int i = 0; i < 32; ++i) {
            char buf[128];
            sockaddr_in from{};
            int fl = sizeof(from);
            const int n = recvfrom(host_, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &fl);
            if (n <= 0) break;
            std::string game;
            uint32_t nonce = 0;
            if (!ParseLanQuery(buf, static_cast<size_t>(n), game, nonce) || game != listing_.game) continue;
            const uint32_t src = ntohl(from.sin_addr.s_addr);
            if (!LanSourceAllowed(src, links_)) RefreshLinks(now);  // only for a non-private sender (VPN subnets)
            if (!LanSourceAllowed(src, links_)) {
                if (!farLogged_) Log("serverlist: lan: queries from outside the local network are not answered");
                farLogged_ = true;
                continue;
            }
            if (!perSource_.Allow(src, now)) continue;
            if (++replies_ > 50) continue;  // rate limit
            const std::string r = LanReply(nonce, listing_);
            sendto(host_, r.data(), static_cast<int>(r.size()), 0, reinterpret_cast<sockaddr*>(&from), fl);
        }
    }
    void Collect(uint32_t now) {
        for (int i = 0; i < 64; ++i) {
            char buf[kLanMaxPacket + 1];
            sockaddr_in from{};
            int fl = sizeof(from);
            const int n = recvfrom(client_, buf, static_cast<int>(kLanMaxPacket), 0, reinterpret_cast<sockaddr*>(&from), &fl);
            if (n <= 0) break;
            ServerEntry e;
            uint32_t nonce = 0;
            if (!ParseLanReply(buf, static_cast<size_t>(n), query_.game, nonce, e.info) || nonce != nonce_) continue;
            char ip[64] = {};
            inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
            e.address = ip;
            e.source = "lan";
            e.pingMs = (std::max)(0, static_cast<int>(now - sentAt_));
            e.key = EntryKey(e);
            MergeEntries(results_, {e});
        }
    }

    int port_;
    std::string bind_;
    bool wsaOk_ = false;
    SOCKET host_ = INVALID_SOCKET, client_ = INVALID_SOCKET;
    std::string hostErr_;
    DWORD lastOpenTry_ = 0;
    Listing listing_;
    uint32_t windowStart_ = 0;
    int replies_ = 0;
    std::vector<std::pair<uint32_t, uint32_t>> links_;
    uint32_t linksAt_ = 0;
    LanReplyLimiter perSource_;
    bool farLogged_ = false;
    Query query_;
    uint32_t nonce_ = 0, sentAt_ = 0;
    bool running_ = false;
    std::vector<ServerEntry> results_;
};

// =====================================================================================================
// HTTPS master server (protocol v1, docs/server-list.md)
// =====================================================================================================
class MasterBackend : public ListingBackend {
public:
    MasterBackend(const std::string& url, const std::string& region, const std::string& ua)
        : region_(region), ua_(ua.begin(), ua.end()) {
        base_ = url;
        while (!base_.empty() && base_.back() == '/') base_.pop_back();
        valid_ = MasterUrlValid(base_);
        if (valid_) worker_ = std::thread([this] { Worker(); });
    }
    ~MasterBackend() override {
        {
            std::lock_guard<std::mutex> l(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.detach();  // process exit: never wait on the network
    }
    const char* Name() const override { return "master"; }
    bool Available(std::string* why) const override {
        if (!valid_ && why) *why = "no https master URL";
        return valid_;
    }
    void Register(const Listing& l, Visibility v) override {
        if (v != Visibility::Public) {  // the master server is a public list: friends-only stays off it
            Unregister();
            return;
        }
        std::lock_guard<std::mutex> lk(mu_);
        const bool changed = l.players != listing_.players || l.map != listing_.map || l.mode != listing_.mode ||
                             l.name != listing_.name;
        listing_ = l;
        want_ = true;
        if (changed) dirty_ = true;
    }
    void Heartbeat() override {
        std::lock_guard<std::mutex> lk(mu_);
        dirty_ = true;
    }
    void Unregister() override {
        std::lock_guard<std::mutex> lk(mu_);
        want_ = false;
        if (!reg_.id.empty()) Push({Job::Unregister, MasterUnregisterBody(reg_.id, reg_.token)});
        reg_ = MasterRegistration{};
    }
    bool Registered() const override {
        std::lock_guard<std::mutex> lk(mu_);
        return !reg_.id.empty();
    }
    void StartQuery(const Query& q) override {
        if (!valid_) return;
        std::lock_guard<std::mutex> lk(mu_);
        query_ = q;
        running_ = true;
        Push({Job::List, MasterListPath(q.game, q.proto)});
    }
    bool QueryRunning() const override {
        std::lock_guard<std::mutex> lk(mu_);
        return running_;
    }
    std::vector<ServerEntry> Results() const override {
        std::lock_guard<std::mutex> lk(mu_);
        return results_;
    }
    std::string StatusText() const override {
        if (!valid_) return "off (no MasterUrl)";
        std::lock_guard<std::mutex> lk(mu_);
        std::string s = !reg_.id.empty() ? "listed" : want_ ? "registering..." : "not listed";
        if (!error_.empty()) s += " (" + error_ + ")";
        return s + (running_ ? "; searching..." : "; " + std::to_string(results_.size()) + " found");
    }
    void Tick(uint32_t now) override {
        if (!valid_) return;
        std::lock_guard<std::mutex> lk(mu_);
        if (!want_ || busyHost_) return;
        if (reg_.id.empty()) {
            if (static_cast<int32_t>(now - retryAt_) < 0) return;
            busyHost_ = true;
            Push({Job::Register, MasterRegisterBody(listing_, region_)});
            return;
        }
        const uint32_t due = static_cast<uint32_t>(reg_.heartbeatSec) * 1000u;
        if (now - lastBeat_ >= due || (dirty_ && now - lastBeat_ >= 5000)) {
            busyHost_ = true;
            dirty_ = false;
            lastBeat_ = now;
            Push({Job::Heartbeat, MasterHeartbeatBody(reg_.id, reg_.token, listing_)});
        }
    }

private:
    struct Job {
        enum Kind { Register, Heartbeat, Unregister, List } kind;
        std::string body;  // POST body, or the path for List
    };
    void Push(Job j) {  // mu_ held
        if (jobs_.size() < 16) jobs_.push_back(std::move(j));
        cv_.notify_one();
    }
    // One HTTPS request. Returns the status code (0 = no response).
    int Request(const wchar_t* method, const std::string& path, const std::string& body, std::string& out) {
        out.clear();
        const std::string full = base_ + path;
        std::wstring wurl(full.begin(), full.end());
        URL_COMPONENTS uc{};
        uc.dwStructSize = sizeof(uc);
        wchar_t host[256] = {}, upath[2048] = {};
        uc.lpszHostName = host;
        uc.dwHostNameLength = 255;
        uc.lpszUrlPath = upath;
        uc.dwUrlPathLength = 2047;
        if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) return 0;
        if (!session_) {
            session_ = WinHttpOpen(ua_.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                   WINHTTP_NO_PROXY_BYPASS, 0);
            if (!session_) return 0;
            WinHttpSetTimeouts(session_, 5000, 5000, 5000, 8000);
        }
        int status = 0;
        HINTERNET c = WinHttpConnect(session_, host, uc.nPort, 0);
        HINTERNET r = c ? WinHttpOpenRequest(c, method, upath, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             WINHTTP_FLAG_SECURE)
                        : nullptr;
        if (r) {
            // Redirects could leave https: refuse them (a redirect answer is treated as an error).
            DWORD pol = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
            WinHttpSetOption(r, WINHTTP_OPTION_REDIRECT_POLICY, &pol, sizeof(pol));
            const wchar_t* hdr = L"Content-Type: application/json\r\n";
            const bool ok = WinHttpSendRequest(r, body.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdr,
                                               body.empty() ? 0 : static_cast<DWORD>(-1L),
                                               body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data()),
                                               static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0) &&
                            WinHttpReceiveResponse(r, nullptr);
            if (ok) {
                DWORD code = 0, sz = sizeof(code);
                WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                    &code, &sz, WINHTTP_NO_HEADER_INDEX);
                status = static_cast<int>(code);
                for (;;) {
                    DWORD avail = 0;
                    if (!WinHttpQueryDataAvailable(r, &avail) || avail == 0) break;
                    if (out.size() + avail > (256u << 10)) break;
                    std::string chunk(avail, '\0');
                    DWORD got = 0;
                    if (!WinHttpReadData(r, chunk.data(), avail, &got) || got == 0) break;
                    out.append(chunk.data(), got);
                }
            }
            WinHttpCloseHandle(r);
        }
        if (c) WinHttpCloseHandle(c);
        return status;
    }
    void Worker() {
        for (;;) {
            Job j;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this] { return stop_ || !jobs_.empty(); });
                if (stop_) return;
                j = std::move(jobs_.front());
                jobs_.pop_front();
            }
            std::string resp;
            int st = 0;
            switch (j.kind) {
                case Job::Register: {
                    st = Request(L"POST", "/v1/register", j.body, resp);
                    MasterRegistration reg;
                    const bool ok = st == 200 && ParseMasterRegister(resp, reg);
                    std::lock_guard<std::mutex> lk(mu_);
                    busyHost_ = false;
                    if (ok && want_) {
                        reg_ = reg;
                        lastBeat_ = GetTickCount();
                        error_.clear();
                        backoff_ = 30000;
                        Log("serverlist: master: listed (heartbeat every %d s)", reg.heartbeatSec);
                    } else if (ok) {
                        Push({Job::Unregister, MasterUnregisterBody(reg.id, reg.token)});
                    } else {
                        error_ = st ? "register refused (HTTP " + std::to_string(st) + ")" : "master unreachable";
                        retryAt_ = GetTickCount() + backoff_;
                        Log("serverlist: master: register failed (HTTP %d); retry in %u s", st, backoff_ / 1000);
                        backoff_ = (std::min)(backoff_ * 2, 300000u);
                    }
                    break;
                }
                case Job::Heartbeat: {
                    st = Request(L"POST", "/v1/heartbeat", j.body, resp);
                    std::lock_guard<std::mutex> lk(mu_);
                    busyHost_ = false;
                    if (st == 404 || st == 410) {
                        reg_ = MasterRegistration{};  // lease expired on the server: register again
                        Log("serverlist: master: listing expired on the server; registering again");
                    } else if (st != 200) {
                        error_ = st ? "heartbeat HTTP " + std::to_string(st) : "master unreachable";
                    } else {
                        error_.clear();
                    }
                    break;
                }
                case Job::Unregister:
                    st = Request(L"POST", "/v1/unregister", j.body, resp);
                    Log("serverlist: master: unregister -> HTTP %d", st);
                    break;
                case Job::List: {
                    st = Request(L"GET", j.body, std::string(), resp);
                    std::vector<ServerEntry> list;
                    std::string game;
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        game = query_.game;
                    }
                    const bool ok = st == 200 && ParseMasterList(resp, game, list);
                    std::lock_guard<std::mutex> lk(mu_);
                    running_ = false;
                    if (ok) {
                        results_ = list;
                        error_.clear();
                    } else {
                        error_ = st ? "list HTTP " + std::to_string(st) : "master unreachable";
                    }
                    Log("serverlist: master: list -> HTTP %d, %d server(s)", st, static_cast<int>(list.size()));
                    break;
                }
            }
        }
    }

    std::string base_, region_;
    std::wstring ua_;
    bool valid_ = false;
    std::thread worker_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Job> jobs_;
    bool stop_ = false;
    HINTERNET session_ = nullptr;  // worker thread only
    // guarded by mu_
    Listing listing_;
    bool want_ = false, dirty_ = false, busyHost_ = false;
    MasterRegistration reg_;
    uint32_t lastBeat_ = 0, retryAt_ = 0, backoff_ = 30000;
    std::string error_;
    Query query_;
    bool running_ = false;
    std::vector<ServerEntry> results_;
};
}  // namespace

std::unique_ptr<ListingBackend> MakeSteamLobbyBackend(bool (*steamReady)()) {
    return std::make_unique<SteamLobbyBackend>(steamReady);
}
std::unique_ptr<ListingBackend> MakeLanBackend(int port, const std::string& bindAddress) {
    return std::make_unique<LanBackend>(port, bindAddress);
}
std::unique_ptr<ListingBackend> MakeMasterBackend(const std::string& baseUrl, const std::string& region,
                                                  const std::string& userAgent) {
    if (!MasterUrlValid(baseUrl)) return nullptr;
    return std::make_unique<MasterBackend>(baseUrl, region, userAgent);
}
}  // namespace serverlist
}  // namespace coop
