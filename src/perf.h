#pragma once
// Performance logging for hitches and lag (coop.ini [Perf]). Low overhead: QueryPerformanceCounter
// only, nothing logged per frame except hitches (rate-limited).
//
// Every [Perf] IntervalSeconds (default 10) the game thread logs one block of "perf:" lines:
//   perf: frames ...   frame times (avg, fps, p95, p99, max, hitch counts)
//   perf: mod ...      what this mod cost per frame, per subsystem (PERF_SCOPE sections)
//   perf: net ...      bytes/packets per peer, RTT, packet loss, largest message types
//   perf: mem ...      working set, private bytes, 32-bit address space (warns when nearly full)
//   perf: counts ...   objects, actors, pawns, live enemies, puppets, replicas
// Every 30 s, when the mod's worst frame took 4 ms or more or one scope call 3 ms or more:
//   perf: slowest 30 s ...  the mod's worst frame (when, and the sections in it), the scopes by worst single call,
//                           and the GObjects walks / object snapshot of the scans (engine.cpp)
// A frame longer than [Perf] HitchMs (default 100) is logged at once ("perf: HITCH ...") with the
// mod sections that ran in it and whether a level load or save was in progress. "!perf" logs the
// current window immediately.
#include <cstddef>
#include <cstdint>

namespace coop {
namespace perf {
// Reads [Perf] from coop.ini and starts the memory sampler thread. Call once after LoadConfig.
void Init();
bool Enabled();

// The tick hook (engine.cpp), game thread: FrameBegin before the mod's frame work, ModEnd after it
// (before the engine's own tick), FrameEnd after the engine tick. ResetScopes after an SEH exception
// skipped scope destructors.
void FrameBegin();
void ModEnd();
void FrameEnd();
void ResetScopes();

// gamesync's UGameEngine::SaveGame / LoadGame hooks: time spent saving or loading.
void NoteSave(double ms);
void NoteLoad(double ms);

// Net thread (net.cpp): one call per packet sent / received. `peer` is the transport's peer handle,
// `type` the message type (first byte).
void NetSent(uintptr_t peer, uint8_t type, size_t bytes);
void NetRecv(uintptr_t peer, uint8_t type, size_t bytes);
// Net thread, about once a second per connected peer: player id (-1 unknown), RTT, loss in % (<0 unknown).
void NetPeer(uintptr_t peer, int playerId, uint32_t rttMs, float lossPct);
void NetPeerGone(uintptr_t peer);

// "!perf" (the line without '!'): logs the current window now. False if not a perf command.
bool Command(const char* line);

// One named subsystem. Use through PERF_SCOPE; sections register themselves on first use.
struct Section {
    explicit Section(const char* name, bool anyThread = false);
    const char* name;
    bool anyThread;
    bool otherThread = false;  // anyThread section that was timed off the game thread
    int64_t total = 0, max = 0, frame = 0;  // QPC ticks: window total, window max per call, this frame
    uint32_t calls = 0, frameGen = 0;
    int64_t total30 = 0, max30 = 0;  // the 30 s "perf: slowest" window (self time, worst single call)
    uint32_t calls30 = 0;
    Section* next = nullptr;
};
// Times a scope into a section. Game-thread scopes count self time (nested scopes are subtracted
// from their parent, so the sections add up to the mod's frame cost) and name the mod section for
// the crash watch (log.h g_modSection). Scopes on other threads are ignored unless the section was
// made with anyThread (then inclusive time, under a lock).
class Scope {
public:
    explicit Scope(Section& s);
    ~Scope();
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    Section* s_ = nullptr;
    int idx_ = -1;
    int64_t t0_ = 0;
    const char* prevSection_ = nullptr;
};
}  // namespace perf
}  // namespace coop

#define COOP_PERF_CAT2(a, b) a##b
#define COOP_PERF_CAT(a, b) COOP_PERF_CAT2(a, b)
// PERF_SCOPE("rep"): time the rest of the enclosing block as subsystem "rep" (game thread).
// Not usable in a function that contains __try (MSVC C2712): put it in the caller or a helper.
#define PERF_SCOPE(name)                                                         \
    static ::coop::perf::Section COOP_PERF_CAT(perfSection_, __LINE__)(name);   \
    ::coop::perf::Scope COOP_PERF_CAT(perfScope_, __LINE__)(COOP_PERF_CAT(perfSection_, __LINE__))
// Same, counted on any thread (e.g. the overlay's Present hook).
#define PERF_SCOPE_ANY(name)                                                      \
    static ::coop::perf::Section COOP_PERF_CAT(perfSection_, __LINE__)(name, true); \
    ::coop::perf::Scope COOP_PERF_CAT(perfScope_, __LINE__)(COOP_PERF_CAT(perfSection_, __LINE__))
