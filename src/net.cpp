// Transport (ENet over UDP, or Steam networking through Steam's relay network) + minimal session:
// hello handshake and 20 Hz player-state exchange. The host relays every client's state to all other
// clients. The network thread never touches engine memory; the game thread publishes/reads plain
// structs under a lock. Both transports carry the same messages: "channel 0" = reliable + ordered,
// "channel 1" = unreliable (ENet channels; Steam reliable/unreliable send flags).
#include <atomic>
#include "net.h"

#include <winsock2.h>
#include <windows.h>
#include <enet/enet.h>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include "config.h"
#include "engine.h"
#include "log.h"
#include "perf.h"
#include "player_cap.h"
#include "statebatch.h"
#include "steamnet.h"
#include "wire_policy.h"
#include "world.h"

namespace coop {
namespace {
// The host refused our join password: stop reconnecting until networking restarts (a new password).
std::atomic<bool> g_passwordRefused{false};
enum MsgType : uint8_t { kHello = 1, kWelcome = 2, kState = 3, kReject = 4, kLeave = 5, kWorld = 6 };
constexpr int kChanReliable = 0;
constexpr int kChanState = 1;
constexpr uint32_t kSendIntervalMs = 50;  // 20 Hz

#pragma pack(push, 1)
struct HelloMsg {
    uint8_t type = kHello;
    uint16_t proto = kProtocolVersion;
    char name[24] = {};
    uint64_t passwordTag = 0;  // JoinPasswordTag (0.1.3; older clients send the 27 bytes before it)
};
constexpr size_t kHelloBaseSize = 27;
struct WelcomeMsg {
    uint8_t type = kWelcome;
    uint8_t yourId = 0;
};
struct RejectMsg {
    uint8_t type = kReject;
    uint16_t hostProto = kProtocolVersion;
    uint8_t reason = 0;  // 0 protocol mismatch, 1 host full, 2 join password (older clients read only the first 3 bytes)
    uint8_t players = 0, limit = 0;  // reason 1: players in the game and the host's limit for its mode (protocol 3)
};
struct StateMsg {
    uint8_t type = kState;
    uint8_t id = 0;
    char name[24] = {};
    char map[32] = {};
    float x = 0, y = 0, z = 0;
    int32_t pitch = 0, yaw = 0, roll = 0;
    uint8_t physics = 0;
    float vx = 0, vy = 0, vz = 0;
    uint8_t flags = 0;
};
struct WorldMsg {
    uint8_t type = kWorld;
    uint8_t id = 0;    // player who caused it (set by the host)
    uint8_t kind = 0;  // WorldEventKind
    char path[128] = {};
};
struct LeaveMsg {
    uint8_t type = kLeave;
    uint8_t id = 0;
};
#pragma pack(pop)

struct Sample {
    double t = 0;  // local receive time, ms
    PlayerState s;
};
struct Remote {
    std::deque<Sample> history;  // oldest first, ~1 s
    DWORD lastTick = 0;
    uint32_t seq = 0;      // host: samples received (a batch carries a player only when it has a new one)
    uint32_t infoVer = 0;  // host: changes when the name or the map changes (from g_infoVer)
};

// ---- transport seam ----
// A peer is an ENetPeer* (ENet) or an HSteamNetConnection (Steam); 0 = none.
using PeerId = uintptr_t;
struct NetEvent {
    enum Kind { Connect, Receive, Disconnect } kind = Receive;
    PeerId peer = 0;
    const uint8_t* data = nullptr;  // Receive: valid until the next Service() call
    size_t len = 0;
};
class Transport {
public:
    virtual ~Transport() = default;
    // Host: listen. Client: get ready to connect. On failure, err says why.
    virtual bool Open(bool host, std::string& err) = 0;
    // Client: start connecting to the configured host; returns the peer (0 on failure).
    virtual PeerId Connect(std::string& describe) = 0;
    // Next event, waiting up to waitMs when there is none.
    virtual bool Service(NetEvent& ev, uint32_t waitMs) = 0;
    virtual void Send(PeerId peer, const void* data, size_t len, int chan, bool reliable) = 0;
    virtual bool Connected(PeerId peer) = 0;
    virtual uint32_t RttMs(PeerId peer) = 0;
    // Packet loss in percent, or -1 if the transport does not say (perf lines).
    virtual float LossPct(PeerId) { return -1.f; }
    // Flush what is queued for the peer, then disconnect it (no Disconnect event needed).
    virtual void DisconnectLater(PeerId peer) = 0;
    // Disconnect everyone and free everything (net thread exit).
    virtual void Close() = 0;
};

double NowMs() {
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

int32_t LerpYaw(int32_t a, int32_t b, float t) {
    int32_t d = ((b - a) & 0xFFFF);
    if (d > 32768) d -= 65536;  // shortest way round
    return (a + static_cast<int32_t>(d * t)) & 0xFFFF;
}

// State at render time rt (ms) from the history.
PlayerState Interpolate(const std::deque<Sample>& h, double rt) {
    if (h.size() == 1 || rt <= h.front().t) return h.front().s;
    const Sample& last = h.back();
    if (rt >= last.t) {
        // Late: extrapolate along the last velocity for at most 200 ms.
        const float dt = static_cast<float>((rt - last.t > 200.0 ? 200.0 : rt - last.t) / 1000.0);
        PlayerState s = last.s;
        s.location.X += s.velocity.X * dt;
        s.location.Y += s.velocity.Y * dt;
        if (s.physics != 4) s.location.Z += s.velocity.Z * dt;  // don't extrapolate falls into floors
        return s;
    }
    for (size_t i = 1; i < h.size(); ++i) {
        if (h[i].t < rt) continue;
        const Sample& a = h[i - 1];
        const Sample& b = h[i];
        const float t = b.t > a.t ? static_cast<float>((rt - a.t) / (b.t - a.t)) : 1.f;
        PlayerState s = b.s;
        auto lerp = [t](float x, float y) { return x + (y - x) * t; };
        s.location = {lerp(a.s.location.X, b.s.location.X), lerp(a.s.location.Y, b.s.location.Y),
                      lerp(a.s.location.Z, b.s.location.Z)};
        s.velocity = {lerp(a.s.velocity.X, b.s.velocity.X), lerp(a.s.velocity.Y, b.s.velocity.Y),
                      lerp(a.s.velocity.Z, b.s.velocity.Z)};
        s.rotation.Yaw = LerpYaw(a.s.rotation.Yaw, b.s.rotation.Yaw, t);
        s.rotation.Pitch = LerpYaw(a.s.rotation.Pitch, b.s.rotation.Pitch, t);
        return s;
    }
    return last.s;
}

CRITICAL_SECTION g_lock;
PlayerState g_local;
bool g_localValid = false;
std::map<uint8_t, Remote> g_remotes;
std::vector<WorldMsg> g_outWorld;  // game thread -> net thread

// Module messages. Wire: [type][from][to][payload...]
constexpr size_t kModHeader = 3;
constexpr size_t kMaxModPayload = 1000;
struct ModMsg {
    std::vector<uint8_t> bytes;  // including header
    bool reliable = true;
};
std::vector<ModMsg> g_outMod;                   // any thread -> net thread
std::vector<std::vector<uint8_t>> g_inMod;      // net thread -> game thread
MsgHandler g_handlers[256] = {};
bool g_observe[256] = {};  // host: types whose relayed copies its own handler also sees
NetStatus g_status;

volatile LONG g_stopNet = 0;     // set by StopNet(); the net thread tears down and exits
HANDLE g_netThread = nullptr;    // running net thread (game thread owns the handle)
bool g_lockReady = false;
Transport* g_tr = nullptr;       // net thread only
PeerId g_server = 0;             // client: connection to host
std::map<PeerId, uint8_t> g_peerIds;  // host: peer -> player id
std::map<PeerId, DWORD> g_pendingPeers;  // host: connected, no Hello yet (since tick); dropped after kHandshakeMs
std::map<PeerId, PeerBudget> g_budgets;  // host: per-peer receive budget (wire_policy.h)
constexpr DWORD kHandshakeMs = 10000;
// Join limit for the host's current mode (player_cap.h; set from the game thread by pvpmodes, read on the net thread).
volatile LONG g_joinLimit = kDefaultCoopPlayers;
// Host: per guest, what its state batches last carried of each other player (statebatch.h).
struct BatchSent {
    uint32_t seq = 0, infoVer = 0;
    DWORD at = 0, infoAt = 0;
    int infoRepeats = 0;
};
std::map<PeerId, std::map<uint8_t, BatchSent>> g_batchSent;
uint32_t g_infoVer = 0;          // host: version source for Remote::infoVer
uint32_t g_localSeq = 0;         // host: PublishLocalState calls (its own entry in the batches)
uint32_t g_localInfoVer = 0;
std::string g_localInfoKey;      // host: name + map of its last published state
std::map<uint8_t, std::pair<std::string, std::string>> g_peerInfo;  // client: id -> name, map from the batches
constexpr size_t kMaxInMod = 8192;       // queued module messages for the game thread

void CopyStr(char* dst, size_t n, const std::string& s) {
    strncpy_s(dst, n, s.c_str(), _TRUNCATE);
}

void SetState(const std::string& s) {
    EnterCriticalSection(&g_lock);
    g_status.state = s;
    LeaveCriticalSection(&g_lock);
    Log("net: %s", s.c_str());
}

// ---- ENet transport ----
class EnetTransport : public Transport {
public:
    bool Open(bool host, std::string& err) override {
        if (enet_initialize() != 0) {
            err = "enet_initialize failed";
            return false;
        }
        inited_ = true;
        if (host) {
            ENetAddress addr;
            addr.host = ENET_HOST_ANY;
            if (Cfg().bindAddress != "0.0.0.0") enet_address_set_host_ip(&addr, Cfg().bindAddress.c_str());
            addr.port = static_cast<enet_uint16>(Cfg().port);
            host_ = enet_host_create(&addr, kTransportSlots, 2, 0, 0);
            if (!host_) err = "could not listen on port " + std::to_string(Cfg().port) + " (in use?)";
        } else {
            host_ = enet_host_create(nullptr, 1, 2, 0, 0);
            if (!host_) err = "could not create client socket";
        }
        if (host_) {
            // Security (2026-12-27): ENet's defaults accept 32 MB packets and 32 MB of queued data per peer.
            host_->maximumPacketSize = kMaxWirePacket;
            host_->maximumWaitingData = 1u << 20;
        }
        return host_ != nullptr;
    }
    PeerId Connect(std::string& describe) override {
        ENetAddress addr;
        enet_address_set_host(&addr, Cfg().address.c_str());
        addr.port = static_cast<enet_uint16>(Cfg().port);
        describe = Cfg().address + ":" + std::to_string(Cfg().port);
        return reinterpret_cast<PeerId>(enet_host_connect(host_, &addr, 2, 0));
    }
    bool Service(NetEvent& out, uint32_t waitMs) override {
        if (packet_) {
            enet_packet_destroy(packet_);
            packet_ = nullptr;
        }
        ENetEvent ev;
        if (enet_host_service(host_, &ev, waitMs) <= 0) return false;
        out.peer = reinterpret_cast<PeerId>(ev.peer);
        out.data = nullptr;
        out.len = 0;
        switch (ev.type) {
            case ENET_EVENT_TYPE_CONNECT: out.kind = NetEvent::Connect; return true;
            case ENET_EVENT_TYPE_DISCONNECT: out.kind = NetEvent::Disconnect; return true;
            case ENET_EVENT_TYPE_RECEIVE:
                out.kind = NetEvent::Receive;
                packet_ = ev.packet;
                out.data = ev.packet->data;
                out.len = ev.packet->dataLength;
                return true;
            default:
                return Service(out, 0);
        }
    }
    void Send(PeerId peer, const void* data, size_t len, int chan, bool reliable) override {
        ENetPacket* p = enet_packet_create(data, len, reliable ? ENET_PACKET_FLAG_RELIABLE : 0);
        enet_peer_send(reinterpret_cast<ENetPeer*>(peer), static_cast<enet_uint8>(chan), p);
    }
    bool Connected(PeerId peer) override {
        return peer && reinterpret_cast<ENetPeer*>(peer)->state == ENET_PEER_STATE_CONNECTED;
    }
    uint32_t RttMs(PeerId peer) override { return peer ? reinterpret_cast<ENetPeer*>(peer)->roundTripTime : 0; }
    float LossPct(PeerId peer) override {
        return peer ? reinterpret_cast<ENetPeer*>(peer)->packetLoss * 100.f / ENET_PEER_PACKET_LOSS_SCALE : -1.f;
    }
    void DisconnectLater(PeerId peer) override { enet_peer_disconnect_later(reinterpret_cast<ENetPeer*>(peer), 0); }
    // Tell peers we are leaving, then free ENet.
    void Close() override {
        if (packet_) enet_packet_destroy(packet_);
        packet_ = nullptr;
        if (host_) {
            for (size_t i = 0; i < host_->peerCount; ++i) {
                ENetPeer* p = &host_->peers[i];
                if (p->state == ENET_PEER_STATE_CONNECTED) enet_peer_disconnect_now(p, 0);
            }
            enet_host_flush(host_);
            enet_host_destroy(host_);
            host_ = nullptr;
        }
        if (inited_) enet_deinitialize();
        inited_ = false;
    }

private:
    ENetHost* host_ = nullptr;
    ENetPacket* packet_ = nullptr;  // last received packet (freed on the next Service)
    bool inited_ = false;
};

// ---- Steam transport (steamnet.cpp: ISteamNetworkingSockets P2P through the relay network) ----
class SteamTransport : public Transport {
public:
    bool Open(bool host, std::string& err) override {
        if (host) return steamnet::Listen(kTransportSlots, err, Cfg().friendsOnly);
        if (!Cfg().steamHost) {
            err = "no host SteamID to join";
            return false;
        }
        return true;
    }
    PeerId Connect(std::string& describe) override {
        describe = "Steam host (relay network)";
        std::string err;
        const steamnet::Conn c = steamnet::Connect(Cfg().steamHost, err);
        if (!c) describe += ": " + err;
        return c;
    }
    bool Service(NetEvent& out, uint32_t waitMs) override {
        if (!queue_.empty()) queue_.pop_front();  // the event returned last time
        if (queue_.empty()) {
            std::vector<steamnet::Event> got;
            steamnet::Poll(got);
            if (got.empty() && waitMs) {
                Sleep(waitMs);
                steamnet::Poll(got);
            }
            for (auto& e : got) queue_.push_back(std::move(e));
            if (queue_.empty()) return false;
        }
        const steamnet::Event& e = queue_.front();
        out.peer = e.conn;
        out.kind = e.kind == steamnet::Event::Connected      ? NetEvent::Connect
                   : e.kind == steamnet::Event::Disconnected ? NetEvent::Disconnect
                                                             : NetEvent::Receive;
        out.data = e.data.empty() ? nullptr : e.data.data();
        out.len = e.data.size();
        return true;
    }
    void Send(PeerId peer, const void* data, size_t len, int, bool reliable) override {
        steamnet::Send(static_cast<steamnet::Conn>(peer), data, len, reliable);
    }
    bool Connected(PeerId peer) override { return peer && steamnet::IsConnected(static_cast<steamnet::Conn>(peer)); }
    uint32_t RttMs(PeerId peer) override { return steamnet::PingMs(static_cast<steamnet::Conn>(peer)); }
    void DisconnectLater(PeerId peer) override { steamnet::Close(static_cast<steamnet::Conn>(peer), true); }
    void Close() override {
        queue_.clear();
        steamnet::Shutdown();
        steamnet::SetAdvertisedHost(0, false, 0);
    }

private:
    std::deque<steamnet::Event> queue_;  // front = event handed out by the last Service()
};

void Send(PeerId peer, const void* data, size_t len, int chan, bool reliable) {
    g_tr->Send(peer, data, len, chan, reliable);
    if (len) perf::NetSent(static_cast<uintptr_t>(peer), *static_cast<const uint8_t*>(data), len);
    EnterCriticalSection(&g_lock);
    ++g_status.packetsOut;
    LeaveCriticalSection(&g_lock);
}

void Broadcast(const void* data, size_t len, int chan, bool reliable, PeerId except) {
    for (auto& kv : g_peerIds) {
        if (kv.first != except) Send(kv.first, data, len, chan, reliable);
    }
}

void StoreRemoteState(const PlayerState& in) {
    EnterCriticalSection(&g_lock);
    const bool fresh = !g_remotes.count(in.id);
    Remote& r = g_remotes[in.id];
    Sample smp;
    smp.t = NowMs();
    smp.s = in;
    const PlayerState& st = smp.s;
    if (fresh || r.history.empty() || r.history.back().s.name != st.name || r.history.back().s.map != st.map)
        r.infoVer = ++g_infoVer;
    ++r.seq;
    // A map change or a big jump (teleport, respawn) restarts the history instead of gliding.
    if (!r.history.empty()) {
        const PlayerState& prev = r.history.back().s;
        const float dx = st.location.X - prev.location.X, dy = st.location.Y - prev.location.Y,
                    dz = st.location.Z - prev.location.Z;
        if (prev.map != st.map || dx * dx + dy * dy + dz * dz > 600.f * 600.f) r.history.clear();
    }
    r.history.push_back(smp);
    while (r.history.size() > 2 && smp.t - r.history.front().t > 1000.0) r.history.pop_front();
    r.lastTick = GetTickCount();
    LeaveCriticalSection(&g_lock);
}

void StoreRemote(const StateMsg& m) {
    PlayerState st;
    st.id = m.id;
    st.name = CleanPlayerName(m.name, sizeof(m.name));
    st.map = CleanPeerText(std::string(m.map, strnlen(m.map, sizeof(m.map))), sizeof(m.map));
    st.location = {m.x, m.y, m.z};
    st.rotation = {m.pitch, m.yaw, m.roll};
    st.physics = m.physics;
    st.velocity = {m.vx, m.vy, m.vz};
    st.flags = m.flags;
    StoreRemoteState(st);
}

// Client: one state batch from the host (statebatch.h). Entries of players whose name/map has not arrived yet are
// skipped (the host repeats the info every 2 s).
void HandleStateBatch(const uint8_t* data, size_t len, uint8_t me) {
    std::vector<CompactState> es;
    if (!DecodeStateBatch(data, len, es)) {
        static unsigned bad = 0;
        if (bad++ % 100 == 0) Log("net: dropped a malformed state batch (%u so far)", bad);
        return;
    }
    for (const CompactState& e : es) {
        if (e.id == me) continue;
        if (e.hasInfo) {
            g_peerInfo[e.id] = {CleanPlayerName(e.name.c_str(), e.name.size()), CleanPeerText(e.map, kStateMapMax)};
        }
        auto it = g_peerInfo.find(e.id);
        if (it == g_peerInfo.end()) continue;
        PlayerState st;
        st.id = e.id;
        st.name = it->second.first;
        st.map = it->second.second;
        st.location = {e.x, e.y, e.z};
        st.rotation = {e.pitch, e.yaw, e.roll};
        st.physics = e.physics;
        st.velocity = {static_cast<float>(e.vx), static_cast<float>(e.vy), static_cast<float>(e.vz)};
        st.flags = e.flags;
        StoreRemoteState(st);
    }
}

void RemoveRemote(uint8_t id) {
    EnterCriticalSection(&g_lock);
    g_remotes.erase(id);
    LeaveCriticalSection(&g_lock);
}

uint8_t NextFreeId() {
    for (uint8_t id = 1; id < 255; ++id) {
        bool used = false;
        for (auto& kv : g_peerIds) used |= kv.second == id;
        if (!used) return id;
    }
    return 255;
}

void HandlePacket(PeerId from, const uint8_t* data, size_t len) {
    if (len < 1) return;
    perf::NetRecv(static_cast<uintptr_t>(from), data[0], len);
    EnterCriticalSection(&g_lock);
    ++g_status.packetsIn;
    LeaveCriticalSection(&g_lock);
    const bool host = Cfg().netMode == NetMode::Host;
    if (len > kMaxWirePacket) return;  // Steam allows 512 KB messages; nothing we send is over 1 KB
    if (host) {
        PeerBudget& b = g_budgets[from];
        const BudgetVerdict v = ChargeBudget(b, GetTickCount(), len);
        if (v == BudgetVerdict::Kick) {
            auto it = g_peerIds.find(from);
            Log("net: player %d flooded the host (over %u msgs or %u KB/s for %u s): disconnected",
                it == g_peerIds.end() ? -1 : it->second, kHardMsgs, kHardBytes >> 10, kHardWindows);
            g_budgets.erase(from);
            g_tr->DisconnectLater(from);
            return;
        }
        if (v == BudgetVerdict::Drop) {
            if (b.dropped == 1) Log("net: a peer is over its receive budget: dropping its messages for this second");
            return;
        }
    } else if (from != g_server) {
        return;  // a client talks to its host only
    }
    switch (data[0]) {
        case kHello: {
            if (!host || len < kHelloBaseSize) return;
            if (g_peerIds.count(from)) return;  // already handshaken: a second Hello would take a new id each time
            HelloMsg h;
            memcpy(&h, data, len < sizeof(h) ? len : sizeof(h));
            const std::string name = CleanPlayerName(h.name, sizeof(h.name));
            const int limit = static_cast<int>(g_joinLimit);
            const int players = SessionPlayers(static_cast<int>(g_peerIds.size()), !Cfg().server);
            if (!JoinAllowed(static_cast<int>(g_peerIds.size()), !Cfg().server, limit)) {
                Log("net: rejecting '%s': server full (%d/%d players)", name.c_str(), players, limit);
                RejectMsg r;
                r.reason = 1;
                r.players = static_cast<uint8_t>(players);
                r.limit = static_cast<uint8_t>(limit);
                Send(from, &r, sizeof(r), kChanReliable, true);
                g_tr->DisconnectLater(from);
                g_pendingPeers.erase(from);
                return;
            }
            if (h.proto != kProtocolVersion) {
                Log("net: rejecting '%s' (protocol %u, ours %u)", name.c_str(), h.proto, kProtocolVersion);
                RejectMsg r;
                Send(from, &r, sizeof(r), kChanReliable, true);
                g_tr->DisconnectLater(from);
                return;
            }
            if (!Cfg().joinPassword.empty() && h.passwordTag != JoinPasswordTag(Cfg().joinPassword)) {
                Log("net: rejecting '%s': join password %s", name.c_str(), h.passwordTag ? "wrong" : "missing");
                RejectMsg r;
                r.reason = 2;
                Send(from, &r, sizeof(r), kChanReliable, true);
                g_tr->DisconnectLater(from);
                g_pendingPeers.erase(from);
                return;
            }
            uint8_t id = NextFreeId();
            if (id == 0 || id >= kToAll) return;
            g_pendingPeers.erase(from);
            g_peerIds[from] = id;
            WelcomeMsg w;
            w.yourId = id;
            Send(from, &w, sizeof(w), kChanReliable, true);
            Log("net: '%s' joined as player %u", name.c_str(), id);
            break;
        }
        case kWelcome: {
            if (host || len < sizeof(WelcomeMsg) || data[1] == 0 || data[1] == kToAll) return;
            EnterCriticalSection(&g_lock);
            g_status.localId = data[1];
            LeaveCriticalSection(&g_lock);
            SetState("connected as player " + std::to_string(data[1]));
            break;
        }
        case kReject: {
            if (host) return;
            if (len >= 4 && data[3] == 2) g_passwordRefused = true;  // retrying cannot help until it changes
            uint16_t hp = 0;
            if (len >= 3) memcpy(&hp, data + 1, 2);
            if (len >= 4 && data[3] == 2)
                SetState(Cfg().joinPassword.empty() ? "rejected by host: this game needs a join password ([Net] Password=)"
                                                    : "rejected by host: wrong join password");
            else if (len >= 4 && data[3] == 1)
                SetState(len >= sizeof(RejectMsg) && data[5]
                             ? "rejected by host: server full (" + std::to_string(data[4]) + "/" + std::to_string(data[5]) + " players)"
                             : std::string("rejected by host: server full"));
            else
                SetState("rejected by host: protocol mismatch (host " + std::to_string(hp) + ", ours " +
                         std::to_string(kProtocolVersion) + ")");
            break;
        }
        case kState: {
            if (len < sizeof(StateMsg)) return;
            StateMsg m;
            memcpy(&m, data, sizeof(m));
            if (host) {
                auto it = g_peerIds.find(from);
                if (it == g_peerIds.end()) return;  // not handshaken
                m.id = it->second;                  // never trust the client's id
                StoreRemote(m);                     // relayed in the next state batches (SendStateBatches)
            } else {
                EnterCriticalSection(&g_lock);
                uint8_t me = g_status.localId;
                LeaveCriticalSection(&g_lock);
                if (m.id != me) StoreRemote(m);
            }
            break;
        }
        case kStateBatchType: {
            if (host) return;  // only the host sends batches
            EnterCriticalSection(&g_lock);
            const uint8_t me = g_status.localId;
            LeaveCriticalSection(&g_lock);
            HandleStateBatch(data, len, me);
            break;
        }
        case kWorld: {
            if (len < sizeof(WorldMsg)) return;
            WorldMsg w;
            memcpy(&w, data, sizeof(w));
            w.path[sizeof(w.path) - 1] = 0;
            if (host) {
                auto it = g_peerIds.find(from);
                if (it == g_peerIds.end()) return;
                w.id = it->second;
                Broadcast(&w, sizeof(w), kChanReliable, true, from);  // relay to the other clients
            }
            QueueRemoteWorldEvent(static_cast<WorldEventKind>(w.kind), w.path, w.id);
            break;
        }
        case kLeave: {
            if (!host && len >= sizeof(LeaveMsg)) {
                RemoveRemote(data[1]);
                g_peerInfo.erase(data[1]);  // a new player may get this id
            }
            break;
        }
        default: {
            if (data[0] < kModuleMsgFirst || len < kModHeader) return;
            std::vector<uint8_t> m(data, data + len);
            if (host) {
                auto it = g_peerIds.find(from);
                if (it == g_peerIds.end()) return;
                m[1] = it->second;  // never trust the client's id
                const uint8_t to = m[2];
                const bool reliable = true;
                // Security (2026-12-27, wire_policy.h): host-only messages from a client are dropped, client-to-host
                // ones are never relayed, so a guest cannot speak for the host to the other guests.
                const RelayAction act = HostRouteClientMsg(m[0], to, m.size());
                if (act == RelayAction::Drop) {
                    static unsigned n = 0;
                    if (n++ % 100 == 0) Log("net: dropped message type %u from player %u (host-only type; %u so far)", m[0], m[1], n);
                    return;
                }
                if (act == RelayAction::Relay) {
                    if (to == kToAll) {
                        Broadcast(m.data(), m.size(), kChanReliable, reliable, from);
                    } else {
                        for (auto& kv : g_peerIds)
                            if (kv.second == to && kv.first != from) Send(kv.first, m.data(), m.size(), kChanReliable, reliable);
                        if (!g_observe[m[0]] || to == 0) return;  // not for the host
                        // Observed type (ObserveRelayedMsg): the host's handler also sees it (its own record).
                    }
                }
            } else if (!ClientAcceptMsg(m[0], m[1], m.size())) {
                static unsigned n = 0;
                if (n++ % 100 == 0) Log("net: dropped message type %u marked from player %u (only the host sends it)", m[0], m[1]);
                return;
            }
            EnterCriticalSection(&g_lock);
            if (g_inMod.size() < kMaxInMod) g_inMod.push_back(std::move(m));
            LeaveCriticalSection(&g_lock);
            break;
        }
    }
}

void SendLocalState() {
    EnterCriticalSection(&g_lock);
    bool valid = g_localValid;
    PlayerState s = g_local;
    uint8_t id = g_status.localId;
    LeaveCriticalSection(&g_lock);
    if (!valid) return;
    StateMsg m;
    m.id = id;
    CopyStr(m.name, sizeof(m.name), Cfg().playerName);
    CopyStr(m.map, sizeof(m.map), s.map);
    m.x = s.location.X; m.y = s.location.Y; m.z = s.location.Z;
    m.pitch = s.rotation.Pitch; m.yaw = s.rotation.Yaw; m.roll = s.rotation.Roll;
    m.physics = s.physics;
    m.vx = s.velocity.X; m.vy = s.velocity.Y; m.vz = s.velocity.Z;
    m.flags = s.flags;
    if (Cfg().netMode != NetMode::Host && g_server && g_tr->Connected(g_server))
        Send(g_server, &m, sizeof(m), kChanState, false);  // the host's own state goes out in its state batches
}

// Host, every kStateBatchTickMs: one batch per guest with the players that have a sample it has not had yet
// (rate-limited by distance and map, statebatch.h). Replaces the per-message relay of protocol 2.
void SendStateBatches() {
    struct Src {
        PlayerState s;
        uint32_t seq, infoVer;
    };
    std::vector<Src> src;
    src.reserve(g_remotes.size() + 1);
    EnterCriticalSection(&g_lock);
    if (g_localValid) {
        PlayerState s = g_local;
        s.id = g_status.localId;
        s.name = Cfg().playerName;
        const std::string key = s.name + '\n' + s.map;
        if (key != g_localInfoKey) g_localInfoKey = key, g_localInfoVer = ++g_infoVer;
        src.push_back(Src{std::move(s), g_localSeq, g_localInfoVer});
    }
    for (auto& kv : g_remotes)
        if (!kv.second.history.empty()) src.push_back(Src{kv.second.history.back().s, kv.second.seq, kv.second.infoVer});
    LeaveCriticalSection(&g_lock);
    if (src.empty()) return;
    const DWORD now = GetTickCount();
    std::vector<CompactState> out;
    std::vector<uint8_t> pkt;
    for (auto& peer : g_peerIds) {
        const uint8_t to = peer.second;
        const Src* self = nullptr;
        for (const Src& x : src)
            if (x.s.id == to) self = &x;
        std::map<uint8_t, BatchSent>& sent = g_batchSent[peer.first];
        out.clear();
        for (const Src& x : src) {
            if (x.s.id == to) continue;
            BatchSent& b = sent[x.s.id];
            const bool infoDue = b.infoVer != x.infoVer || b.infoRepeats > 0 || now - b.infoAt >= kInfoRefreshMs;
            if (b.seq == x.seq && !(infoDue && b.infoVer != x.infoVer)) continue;  // nothing new
            bool sameMap = self && self->s.map == x.s.map;
            float d2 = 0.f;
            if (sameMap) {
                const float dx = self->s.location.X - x.s.location.X, dy = self->s.location.Y - x.s.location.Y,
                            dz = self->s.location.Z - x.s.location.Z;
                d2 = dx * dx + dy * dy + dz * dz;
            }
            if (b.at && now - b.at < StateMinIntervalMs(sameMap, d2)) continue;
            CompactState e;
            e.id = x.s.id;
            e.x = x.s.location.X, e.y = x.s.location.Y, e.z = x.s.location.Z;
            e.pitch = static_cast<uint16_t>(x.s.rotation.Pitch & 0xFFFF);
            e.yaw = static_cast<uint16_t>(x.s.rotation.Yaw & 0xFFFF);
            e.roll = static_cast<uint16_t>(x.s.rotation.Roll & 0xFFFF);
            e.physics = x.s.physics;
            e.vx = PackVelocity(x.s.velocity.X), e.vy = PackVelocity(x.s.velocity.Y), e.vz = PackVelocity(x.s.velocity.Z);
            e.flags = x.s.flags;
            if (infoDue) {
                e.hasInfo = true;
                e.name = x.s.name;
                e.map = x.s.map;
                if (b.infoVer != x.infoVer) b.infoRepeats = kInfoRepeat;
                else if (b.infoRepeats > 0) --b.infoRepeats;
                b.infoVer = x.infoVer;
                b.infoAt = now;
            }
            b.seq = x.seq;
            b.at = now;
            out.push_back(std::move(e));
        }
        size_t next = 0;
        while (next < out.size() && EncodeStateBatch(out, &next, pkt)) Send(peer.first, pkt.data(), pkt.size(), kChanState, false);
    }
}

void Connect() {
    std::string describe;
    g_server = g_tr->Connect(describe);
    SetState("connecting to " + describe);
}

// Net thread exit path: tell peers we are leaving, then free the transport. Only the net thread
// touches the transport.
void TeardownTransport() {
    if (g_tr) {
        g_tr->Close();
        delete g_tr;
        g_tr = nullptr;
    }
    g_server = 0;
    g_peerIds.clear();
    g_pendingPeers.clear();
    g_budgets.clear();
    g_batchSent.clear();
    g_peerInfo.clear();
}

void SetTransportName(const std::string& s) {
    EnterCriticalSection(&g_lock);
    g_status.transport = s;
    LeaveCriticalSection(&g_lock);
}

// Rich presence (steamnet.cpp, game thread): what friends can join through Steam.
void Advertise(bool steam, bool host) {
    if (!steam) return;
    if (host) {
        steamnet::SetAdvertisedHost(steamnet::LocalSteamId(), true, static_cast<uint32_t>(g_peerIds.size()) + 1);
    } else {
        EnterCriticalSection(&g_lock);
        const bool joined = g_status.state.rfind("connected as", 0) == 0;
        const uint32_t players = static_cast<uint32_t>(g_remotes.size()) + 1;
        LeaveCriticalSection(&g_lock);
        steamnet::SetAdvertisedHost(joined ? Cfg().steamHost : 0, false, players);
    }
}

DWORD WINAPI NetThread(LPVOID) {
    const bool host = Cfg().netMode == NetMode::Host;
    bool steam = Cfg().transport == NetTransport::Steam;
    std::string err;
    if (steam) {
        SetState("waiting for Steam");
        std::string why;
        if (!steamnet::WaitReady(&g_stopNet, 60000, why)) {
            if (g_stopNet) return 0;
            Log("steamnet: unavailable (%s); falling back to ENet", why.c_str());
            SetTransportName("enet (Steam unavailable: " + why + ")");
            steam = false;
        } else {
            g_tr = new SteamTransport();
            if (!g_tr->Open(host, err)) {
                Log("steamnet: %s; falling back to ENet", err.c_str());
                SetTransportName("enet (Steam failed: " + err + ")");
                TeardownTransport();
                steam = false;
            } else {
                SetTransportName("steam");
            }
        }
    } else {
        SetTransportName("enet");
    }
    if (!steam) {
        g_tr = new EnetTransport();
        // The port may still be held by a copy that is shutting down (13:24: a second host held
        // 27960 for a few seconds; this host never listened and its guest could not join): retry
        // every 3 s for up to 5 minutes before giving up.
        int tries = 0;
        while (!g_tr->Open(host, err)) {
            if (!host || ++tries > 100) {
                SetState(err);
                TeardownTransport();
                return 0;
            }
            if (tries == 1) Log("net: %s; retrying every 3 s", err.c_str());
            SetState(err + " (retrying)");
            delete g_tr;
            Sleep(3000);
            g_tr = new EnetTransport();
        }
        if (tries) Log("net: listening after %d retries", tries);
    }
    if (host) {
        SetState(steam ? std::string("hosting via Steam (friends can join)")
                       : "hosting on " + Cfg().bindAddress + ":" + std::to_string(Cfg().port));
    } else {
        Connect();
    }

    DWORD lastSend = 0, lastBatch = 0, lastRetry = GetTickCount();
    g_passwordRefused = false;
    while (!g_stopNet) {
        NetEvent ev;
        // Wait up to 5 ms for the first event, then drain what is queued without waiting, at most ~5 ms: with 16
        // players packets arrive every ~2 ms, and a loop that always waits 5 ms for the next one could keep
        // receiving and starve the batches and the outgoing messages below.
        uint32_t waitMs = 5;
        const DWORD drainStart = GetTickCount();
        while (g_tr->Service(ev, waitMs)) {
            waitMs = 0;
            switch (ev.kind) {
                case NetEvent::Connect:
                    if (!host) {
                        HelloMsg h;
                        CopyStr(h.name, sizeof(h.name), Cfg().playerName);
                        h.passwordTag = JoinPasswordTag(Cfg().joinPassword);
                        Send(ev.peer, &h, sizeof(h), kChanReliable, true);
                        SetState("connected, handshaking");
                    } else {
                        Log("net: incoming connection");
                        g_pendingPeers[ev.peer] = GetTickCount();
                    }
                    break;
                case NetEvent::Receive:
                    if (ev.data) HandlePacket(ev.peer, ev.data, ev.len);
                    break;
                case NetEvent::Disconnect:
                    if (host) {
                        g_pendingPeers.erase(ev.peer);
                        g_budgets.erase(ev.peer);
                        auto it = g_peerIds.find(ev.peer);
                        if (it != g_peerIds.end()) {
                            LeaveMsg l;
                            l.id = it->second;
                            Log("net: player %u left", l.id);
                            perf::NetPeerGone(static_cast<uintptr_t>(ev.peer));
                            RemoveRemote(l.id);
                            g_peerIds.erase(it);
                            g_batchSent.erase(ev.peer);
                            for (auto& kv : g_batchSent) kv.second.erase(l.id);  // a new player may get this id
                            Broadcast(&l, sizeof(l), kChanReliable, true, 0);
                        }
                    } else if (ev.peer == g_server) {
                        g_server = 0;
                        g_peerInfo.clear();
                        EnterCriticalSection(&g_lock);
                        g_remotes.clear();
                        LeaveCriticalSection(&g_lock);
                        if (!g_passwordRefused) SetState("disconnected; retrying");  // else keep the password message
                        lastRetry = GetTickCount();
                    }
                    break;
            }
            if (GetTickCount() - drainStart > 5) break;  // the rest waits for the next pass (a few ms)
        }
        DWORD now = GetTickCount();
        if (host) {
            for (auto it = g_pendingPeers.begin(); it != g_pendingPeers.end();) {
                if (now - it->second > kHandshakeMs) {
                    Log("net: a connection sent no hello within %u s: disconnected", kHandshakeMs / 1000);
                    g_tr->DisconnectLater(it->first);
                    it = g_pendingPeers.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (!host && !g_server && !g_passwordRefused && now - lastRetry > 3000) {
            lastRetry = now;
            Connect();
        }
        {
            std::vector<WorldMsg> out;
            EnterCriticalSection(&g_lock);
            out.swap(g_outWorld);
            LeaveCriticalSection(&g_lock);
            for (auto& w : out) {
                if (host) Broadcast(&w, sizeof(w), kChanReliable, true, 0);
                else if (g_server && g_tr->Connected(g_server))
                    Send(g_server, &w, sizeof(w), kChanReliable, true);
            }
            std::vector<ModMsg> mods;
            EnterCriticalSection(&g_lock);
            mods.swap(g_outMod);
            LeaveCriticalSection(&g_lock);
            for (auto& m : mods) {
                const int chan = m.reliable ? kChanReliable : kChanState;
                if (host) {
                    const uint8_t to = m.bytes[2];
                    for (auto& kv : g_peerIds)
                        if (to == kToAll || kv.second == to)
                            Send(kv.first, m.bytes.data(), m.bytes.size(), chan, m.reliable);
                } else if (g_server && g_tr->Connected(g_server)) {
                    Send(g_server, m.bytes.data(), m.bytes.size(), chan, m.reliable);
                }
            }
        }
        if (host && now - lastBatch >= kStateBatchTickMs) {
            lastBatch = now;
            SendStateBatches();
        }
        if (now - lastSend >= kSendIntervalMs) {
            lastSend = now;
            SendLocalState();
            const bool up = g_server && g_tr->Connected(g_server);
            const uint32_t rtt = (!host && g_server) ? g_tr->RttMs(g_server) : 0;
            EnterCriticalSection(&g_lock);
            g_status.peers = host ? static_cast<uint32_t>(g_peerIds.size()) : (up ? 1u : 0u);
            g_status.pingMs = rtt;
            LeaveCriticalSection(&g_lock);
            static DWORD lastAdvertise = 0;
            if (now - lastAdvertise >= 1000) {
                lastAdvertise = now;
                Advertise(steam, host);
                // RTT / loss per peer for the perf lines.
                if (host) {
                    for (auto& kv : g_peerIds)
                        perf::NetPeer(static_cast<uintptr_t>(kv.first), kv.second, g_tr->RttMs(kv.first),
                                      g_tr->LossPct(kv.first));
                } else if (up) {
                    perf::NetPeer(static_cast<uintptr_t>(g_server), 0, rtt, g_tr->LossPct(g_server));
                }
            }
        }
    }
    TeardownTransport();
    Log("net: network thread stopped");
    return 0;
}
}  // namespace

void SendWorldEvent(WorldEventKind kind, const std::string& path) {
    WorldMsg w;
    w.kind = static_cast<uint8_t>(kind);
    EnterCriticalSection(&g_lock);
    w.id = g_status.localId;
    LeaveCriticalSection(&g_lock);
    CopyStr(w.path, sizeof(w.path), path);
    // Called on the game thread; ENet is driven by the net thread, so hand it over.
    EnterCriticalSection(&g_lock);
    g_outWorld.push_back(w);
    LeaveCriticalSection(&g_lock);
}

bool g_travelFragile[256] = {};
bool g_noHandlerLogged[256] = {};
void MarkMsgTravelFragile(uint8_t type) { g_travelFragile[type] = true; }
void ObserveRelayedMsg(uint8_t type) {
    if (type >= kModuleMsgFirst) g_observe[type] = true;
}

void RegisterMsgHandler(uint8_t type, MsgHandler handler) {
    if (type >= kModuleMsgFirst) g_handlers[type] = handler;
}

void SendMsg(uint8_t type, const void* payload, size_t len, uint8_t to, bool reliable) {
    if (type < kModuleMsgFirst || len > kMaxModPayload || Cfg().netMode == NetMode::Off) return;
    ModMsg m;
    m.reliable = reliable;
    m.bytes.resize(kModHeader + len);
    m.bytes[0] = type;
    m.bytes[2] = to;
    if (len) memcpy(m.bytes.data() + kModHeader, payload, len);
    EnterCriticalSection(&g_lock);
    m.bytes[1] = g_status.localId;
    g_outMod.push_back(std::move(m));
    LeaveCriticalSection(&g_lock);
}

void PumpNetMessages() {
    std::vector<std::vector<uint8_t>> in;
    EnterCriticalSection(&g_lock);
    in.swap(g_inMod);
    LeaveCriticalSection(&g_lock);
    const bool frozen = TravelFrozen();
    static unsigned dropped = 0;
    for (auto& m : in) {
        if (frozen && g_travelFragile[m[0]]) {
            if (dropped++ % 200 == 0) Log("travel freeze: dropped message type %u (%u so far)", m[0], dropped);
            continue;
        }
        MsgHandler h = g_handlers[m[0]];
        if (h) {
            g_lookupPeer = m[1];  // object lookups in the handler count against this sender (wire_policy.h)
            h(m[1], m.data() + kModHeader, m.size() - kModHeader);
            g_lookupPeer = 0xFF;
        } else if (!g_noHandlerLogged[m[0]]) {
            g_noHandlerLogged[m[0]] = true;  // once per type: unknown types must not fill the log
            Log("net: no handler for message type %u (logged once)", m[0]);
        }
    }
}

void SetJoinLimit(int players) {
    if (players < 1) players = 1;
    if (players > kMaxSessionPlayers) players = kMaxSessionPlayers;
    InterlockedExchange(&g_joinLimit, players);
}
int JoinLimit() { return static_cast<int>(g_joinLimit); }

bool IsHost() { return Cfg().netMode != NetMode::Join; }

bool IsNetActive() {
    if (Cfg().netMode == NetMode::Host) return true;
    if (Cfg().netMode == NetMode::Off) return false;
    EnterCriticalSection(&g_lock);
    bool c = g_status.state.rfind("connected as", 0) == 0;
    LeaveCriticalSection(&g_lock);
    return c;
}

uint8_t LocalPlayerId() {
    EnterCriticalSection(&g_lock);
    uint8_t id = g_status.localId;
    LeaveCriticalSection(&g_lock);
    return id;
}

void StartNet() {
    if (!g_lockReady) {
        InitializeCriticalSection(&g_lock);
        g_lockReady = true;
    }
    EnterCriticalSection(&g_lock);
    g_status.mode = Cfg().netMode == NetMode::Host ? "host" : Cfg().netMode == NetMode::Join ? "join" : "off";
    g_status.state = "off";
    g_status.name = Cfg().playerName;
    g_status.transport = Cfg().transport == NetTransport::Steam ? "steam" : "enet";
    LeaveCriticalSection(&g_lock);
    if (Cfg().netMode == NetMode::Off) return;
    InterlockedExchange(&g_stopNet, 0);
    g_netThread = CreateThread(nullptr, 0, NetThread, nullptr, 0, nullptr);
}

bool StopNet() {
    if (!g_lockReady) return true;
    if (g_netThread) {
        InterlockedExchange(&g_stopNet, 1);
        // The loop services ENet in 5 ms slices, so it notices the flag quickly.
        if (WaitForSingleObject(g_netThread, 3000) != WAIT_OBJECT_0) {
            Log("net: network thread did not stop within 3 s; not restarting");
            return false;
        }
        CloseHandle(g_netThread);
        g_netThread = nullptr;
    }
    EnterCriticalSection(&g_lock);
    g_remotes.clear();
    g_outWorld.clear();
    g_outMod.clear();
    g_inMod.clear();
    g_status.mode = "off";
    g_status.state = "off";
    g_status.localId = 0;
    g_status.peers = 0;
    g_status.pingMs = 0;
    LeaveCriticalSection(&g_lock);
    MutableCfg().netMode = NetMode::Off;
    Log("net: stopped (runtime)");
    return true;
}

bool StartNetRuntime(NetMode mode, const std::string& address, int port, const std::string& name) {
    return StartNetRuntimeTransport(mode, Cfg().transport, 0, address, port, name);
}

namespace {
bool g_haveNextPassword = false;
std::string g_nextPassword;
}  // namespace
void SetNextNetPassword(const std::string& password) {
    g_nextPassword = password;
    g_haveNextPassword = true;
}

bool StartNetRuntimeTransport(NetMode mode, NetTransport transport, uint64_t steamHost, const std::string& address,
                              int port, const std::string& name) {
    if (!StopNet()) return false;
    Config& c = MutableCfg();  // net thread is stopped: safe to change
    if (g_haveNextPassword) {
        c.joinPassword = g_nextPassword;
        g_haveNextPassword = false;
    }
    c.netMode = mode;
    c.transport = transport;
    if (steamHost) c.steamHost = steamHost;
    if (!address.empty()) c.address = address;
    if (port > 0 && port < 65536) c.port = port;
    if (!name.empty()) c.playerName = name;
    LogAddAddressSecret(c.address);  // log privacy: a typed host name shows as lan / host (log.h)
    Log("net: runtime start mode=%s transport=%s address=%s port=%d name=%s",
        mode == NetMode::Host ? "host" : mode == NetMode::Join ? "join" : "off",
        transport == NetTransport::Steam ? "steam" : "enet", LogAddress(c.address).c_str(), c.port, c.playerName.c_str());
    StartNet();
    return true;
}

void PublishLocalState(const PlayerState& s) {
    EnterCriticalSection(&g_lock);
    g_local = s;
    g_localValid = true;
    ++g_localSeq;
    LeaveCriticalSection(&g_lock);
}

std::vector<PlayerState> RemotePlayers() {
    std::vector<PlayerState> out;
    DWORD now = GetTickCount();
    const double rt = NowMs() - kInterpDelayMs;
    EnterCriticalSection(&g_lock);
    for (auto& kv : g_remotes) {
        if (kv.second.history.empty()) continue;
        PlayerState s = Interpolate(kv.second.history, rt);
        s.ageMs = now - kv.second.lastTick;
        out.push_back(s);
    }
    LeaveCriticalSection(&g_lock);
    return out;
}

NetStatus GetNetStatus() {
    EnterCriticalSection(&g_lock);
    NetStatus s = g_status;
    LeaveCriticalSection(&g_lock);
    return s;
}
}  // namespace coop
