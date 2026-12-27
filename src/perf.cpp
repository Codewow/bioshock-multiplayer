// Performance logging: frame times and hitches, the mod's own cost per subsystem, network traffic,
// memory / address space and game-state counts. See perf.h for the log lines.
#include "perf.h"
#include "scaling.h"

#include <windows.h>
#include <psapi.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "config.h"
#include "engine.h"
#include "log.h"
#include "puppets.h"
#include "rep.h"

namespace coop {
namespace perf {
namespace {
// ---- settings ([Perf]) ----
bool g_enabled = true;
int g_intervalS = 10;
double g_hitchMs = 100.0;

// ---- clock ----
int64_t g_freq = 0;  // QPC ticks per second
double g_msPerTick = 0.0;
inline int64_t Qpc() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
void InitClock() {
    if (g_freq) return;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_freq = f.QuadPart;
    g_msPerTick = 1000.0 / static_cast<double>(g_freq);
}
inline double Ms(int64_t ticks) { return static_cast<double>(ticks) * g_msPerTick; }

// ---- sections ----
SRWLOCK g_secLock = SRWLOCK_INIT;  // registry + anyThread sections
Section* g_sections = nullptr;
volatile DWORD g_tid = 0;  // game thread (first FrameBegin)
uint32_t g_gen = 1;        // frame generation (Section::frame belongs to frameGen)
struct StackEntry {
    int64_t t0, child;
};
constexpr int kMaxDepth = 32;
StackEntry g_stack[kMaxDepth];  // static, never on the stack: a skipped destructor cannot corrupt anything
int g_depth = 0;
double g_qpcCostMs = 0.0;  // calibrated cost of one QueryPerformanceCounter call

inline void AddSelf(Section& s, int64_t self) {
    s.total += self;
    ++s.calls;
    if (self > s.max) s.max = self;
    s.total30 += self;
    ++s.calls30;
    if (self > s.max30) s.max30 = self;
    if (s.frameGen != g_gen) {
        s.frameGen = g_gen;
        s.frame = 0;
    }
    s.frame += self;
}

Section g_root("tick-other");  // mod frame work outside any named section (hotkeys, cmd file, glue)
int g_rootIdx = -1;

// ---- frame window ----
int64_t g_winStart = 0, g_frameStart = 0, g_modStart = 0, g_modEnd = 0;
int64_t g_lastMod = 0, g_lastEngine = 0;  // previous frame: OnFrame time, engine tick time
int64_t g_frameSum = 0, g_frameMax = 0, g_modSum = 0, g_engineSum = 0;
uint32_t g_frames = 0, g_over50 = 0, g_overHitch = 0, g_hitchLines = 0, g_hitchQuiet = 0;
std::vector<float> g_frameMsList;
constexpr size_t kMaxSamples = 30000;
double g_saveMsFrame = 0, g_loadMsFrame = 0, g_saveMsWin = 0, g_loadMsWin = 0;
uint32_t g_savesWin = 0, g_loadsWin = 0;
std::string g_mapSeen;     // map name, refreshed every 30 frames and at hitches
// ---- 30 s "slowest" window ----
int64_t g_win30Start = 0, g_worstMod30 = 0;
std::string g_worstModTop;  // the sections of that frame
SYSTEMTIME g_worstModAt{};
int64_t g_mapChangedAt = 0;
uint32_t g_mapCheckIn = 0;

// ---- network (net thread writes, game thread reads at report time) ----
SRWLOCK g_netLock = SRWLOCK_INIT;
struct PeerStats {
    uintptr_t peer = 0;
    bool used = false, gone = false;
    int id = -1;
    uint64_t bytesOut = 0, bytesIn = 0;
    uint32_t pktsOut = 0, pktsIn = 0, rtt = 0, rttMax = 0;
    float loss = -1.f;
};
constexpr int kMaxPeers = 16;
PeerStats g_peers[kMaxPeers];
uint64_t g_typeBytesOut[256], g_typeBytesIn[256];
uint32_t g_typeOut[256], g_typeIn[256];

PeerStats* PeerSlot(uintptr_t peer) {  // under g_netLock (exclusive)
    PeerStats* freeSlot = nullptr;
    for (auto& p : g_peers) {
        if (p.used && p.peer == peer && !p.gone) return &p;
        if (!p.used && !freeSlot) freeSlot = &p;
    }
    if (!freeSlot) return nullptr;
    *freeSlot = PeerStats{};
    freeSlot->used = true;
    freeSlot->peer = peer;
    return freeSlot;
}

// ---- memory (sampler thread) ----
SRWLOCK g_memLock = SRWLOCK_INIT;
struct MemSample {
    bool valid = false;
    double workingMB = 0, privateMB = 0, peakWorkingMB = 0, vaTotalMB = 0, vaFreeMB = 0, largestFreeMB = 0;
};
MemSample g_mem;
constexpr double kLowVaMB = 300.0;

MemSample SampleMemory() {
    MemSample m;
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        m.workingMB = pmc.WorkingSetSize / 1048576.0;
        m.peakWorkingMB = pmc.PeakWorkingSetSize / 1048576.0;
        m.privateMB = pmc.PrivateUsage / 1048576.0;
    }
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        m.vaTotalMB = ms.ullTotalVirtual / 1048576.0;
        m.vaFreeMB = ms.ullAvailVirtual / 1048576.0;
    }
    // Largest free block: a fragmented 32-bit space fails big allocations long before it is "full".
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uintptr_t a = reinterpret_cast<uintptr_t>(si.lpMinimumApplicationAddress);
    const uintptr_t end = reinterpret_cast<uintptr_t>(si.lpMaximumApplicationAddress);
    size_t largest = 0;
    MEMORY_BASIC_INFORMATION mbi;
    while (a < end && VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi))) {
        if (mbi.State == MEM_FREE && mbi.RegionSize > largest) largest = mbi.RegionSize;
        const uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (next <= a) break;
        a = next;
    }
    m.largestFreeMB = largest / 1048576.0;
    m.valid = true;
    return m;
}

DWORD WINAPI MemThread(LPVOID) {
    DWORD lastWarn = 0;
    for (;;) {
        MemSample m = SampleMemory();
        AcquireSRWLockExclusive(&g_memLock);
        g_mem = m;
        ReleaseSRWLockExclusive(&g_memLock);
        // Warn at once (not only in the 10 s block) when the address space is nearly used up.
        if (m.vaTotalMB > 0 && m.vaFreeMB < kLowVaMB && GetTickCount() - lastWarn > 30000) {
            lastWarn = GetTickCount();
            Log("perf: WARNING address space low: %.0f MB free of %.0f MB (largest free block %.0f MB, private %.0f MB)",
                m.vaFreeMB, m.vaTotalMB, m.largestFreeMB, m.privateMB);
        }
        Sleep(2000);
    }
}

// ---- game-state counts (game thread, report time only) ----
constexpr uintptr_t kActXLevel = 0xFC;     // Actor.XLevel
constexpr uintptr_t kObjClass = 0x30;      // UObject.Class
constexpr uintptr_t kLevelActors = 0x44;   // ULevel::Actors.Data (gamesync.cpp); ArrayNum at +4

bool RdU32(uintptr_t addr, uint32_t& out) {
    __try {
        out = *reinterpret_cast<const uint32_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool RdF(uintptr_t addr, float& out) {
    __try {
        out = *reinterpret_cast<const float*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct Counts {
    int objects = -1, actors = -1, pawns = -1, liveEnemies = -1, replicaPawns = 0;
};
Counts CountGameState() {
    Counts c;
    c.objects = ObjectCount();
    const LocalPlayer lp = ReadLocalPlayer();
    uint32_t level = 0;
    if (!lp.pawn || !RdU32(reinterpret_cast<uintptr_t>(lp.pawn) + kActXLevel, level) || !level) return c;
    uint32_t n = 0;
    if (RdU32(level + kLevelActors + 4, n) && n < 1000000) c.actors = static_cast<int>(n);
    static std::unordered_map<uint32_t, bool> enemyClass;  // class -> is a ShockAI
    static uint32_t cacheLevel = 0;
    if (cacheLevel != level) {
        cacheLevel = level;
        enemyClass.clear();
    }
    const int off = FindPropertyOffset(reinterpret_cast<void*>(static_cast<uintptr_t>(level)), "PawnList");
    uint32_t data = 0, num = 0;
    if (off < 0 || !RdU32(level + off, data) || !RdU32(level + off + 4, num) || !data || num > 4096) return c;
    c.pawns = static_cast<int>(num);
    c.liveEnemies = 0;
    for (uint32_t i = 0; i < num; ++i) {
        uint32_t p = 0, cls = 0;
        if (!RdU32(data + i * 4, p) || !p || !RdU32(p + kObjClass, cls)) continue;
        void* pawn = reinterpret_cast<void*>(static_cast<uintptr_t>(p));
        auto it = enemyClass.find(cls);
        if (it == enemyClass.end()) it = enemyClass.emplace(cls, IsA(pawn, "ShockAI")).first;
        if (!it->second || PuppetOwnerOf(pawn) >= 0) continue;
        if (IsEnemyReplica(pawn)) {
            ++c.replicaPawns;
            continue;
        }
        const int hpOff = FindPropertyOffset(pawn, "Health");
        float hp = 0.f;
        if (hpOff >= 0 && RdF(p + hpOff, hp) && hp > 0.f) ++c.liveEnemies;
    }
    return c;
}

// ---- report ----
void PushRoot() {
    if (g_depth >= kMaxDepth) return;
    g_rootIdx = g_depth++;
    g_stack[g_rootIdx] = StackEntry{Qpc(), 0};
}
void PopRoot(int64_t now) {
    if (g_rootIdx < 0 || g_rootIdx != g_depth - 1) {  // unbalanced (exception): drop it
        g_rootIdx = -1;
        g_depth = 0;
        return;
    }
    const int64_t el = now - g_stack[g_rootIdx].t0;
    AddSelf(g_root, el - g_stack[g_rootIdx].child);
    g_depth = g_rootIdx;
    g_rootIdx = -1;
}

std::string TopSections(bool thisFrame, size_t maxN, uint32_t frames) {
    std::vector<Section*> v;
    AcquireSRWLockShared(&g_secLock);
    for (Section* s = g_sections; s; s = s->next) {
        if (thisFrame ? (s->frameGen == g_gen && s->frame > 0) : (s->calls > 0 && !s->otherThread)) v.push_back(s);
    }
    ReleaseSRWLockShared(&g_secLock);
    std::sort(v.begin(), v.end(), [&](Section* a, Section* b) {
        return thisFrame ? a->frame > b->frame : a->total > b->total;
    });
    std::string out;
    char b[96];
    for (size_t i = 0; i < v.size() && i < maxN; ++i) {
        if (thisFrame)
            snprintf(b, sizeof(b), "%s%s %.1f", out.empty() ? "" : ", ", v[i]->name, Ms(v[i]->frame));
        else
            snprintf(b, sizeof(b), "%s%s %.2f (max %.1f)", out.empty() ? "" : ", ", v[i]->name,
                     Ms(v[i]->total) / (frames ? frames : 1), Ms(v[i]->max));
        out += b;
    }
    return out.empty() ? "-" : out;
}

void LogHitch(int64_t dt) {
    ++g_overHitch;
    // Level load: the map changed since the last check (refreshed every 30 frames, so a load shows
    // on the frame that contains it).
    std::string loadNote;
    const std::string map = CurrentMapName();
    const int64_t now = Qpc();
    if (map != g_mapSeen) {
        loadNote = "level load ('" + g_mapSeen + "' -> '" + map + "')";
        g_mapSeen = map;
        g_mapChangedAt = now;
    } else if (g_mapChangedAt && now - g_mapChangedAt < 30 * g_freq) {
        char b[64];
        snprintf(b, sizeof(b), "%.0f s after level load", static_cast<double>(now - g_mapChangedAt) / g_freq);
        loadNote = b;
    }
    if (g_hitchLines >= 5) {
        ++g_hitchQuiet;
        return;
    }
    ++g_hitchLines;
    std::string what = loadNote;
    char b[48];
    if (g_saveMsFrame > 0) {
        snprintf(b, sizeof(b), "%ssave %.0f ms", what.empty() ? "" : ", ", g_saveMsFrame);
        what += b;
    }
    if (g_loadMsFrame > 0) {
        snprintf(b, sizeof(b), "%sLoadGame %.0f ms", what.empty() ? "" : ", ", g_loadMsFrame);
        what += b;
    }
    const double outside = Ms(dt - g_lastMod - g_lastEngine);
    Log("perf: HITCH %.1f ms: engine tick %.1f, mod %.1f [%s], outside tick %.1f | %s", Ms(dt), Ms(g_lastEngine),
        Ms(g_lastMod), TopSections(true, 4, 1).c_str(), outside > 0 ? outside : 0.0,
        what.empty() ? "no level load/save" : what.c_str());
}

// Every 30 s: the mod's worst frame and the scopes with the slowest single call (cheap: no per-frame work beyond a
// compare in ModEnd). Logged only when something took long enough to matter.
void LogSlowest() {
    struct Row {
        const char* name;
        int64_t max, total;
        uint32_t calls;
        bool other;
    };
    std::vector<Row> v;
    AcquireSRWLockExclusive(&g_secLock);
    for (Section* s = g_sections; s; s = s->next) {
        if (s->calls30) v.push_back(Row{s->name, s->max30, s->total30, s->calls30, s->otherThread});
        s->total30 = s->max30 = 0;
        s->calls30 = 0;
    }
    ReleaseSRWLockExclusive(&g_secLock);
    std::sort(v.begin(), v.end(), [](const Row& a, const Row& b) { return a.max > b.max; });
    const double worst = Ms(g_worstMod30);
    const std::string scans = ScanStatsLine(true);
    if (worst >= 4.0 || (!v.empty() && Ms(v[0].max) >= 3.0)) {
        std::string top;
        char b[128];
        for (size_t i = 0; i < v.size() && i < 8; ++i) {
            snprintf(b, sizeof(b), "%s%s%s max %.1f ms (%u calls, %.0f ms)", top.empty() ? "" : ", ", v[i].name,
                     v[i].other ? " (other thread)" : "", Ms(v[i].max), v[i].calls, Ms(v[i].total));
            top += b;
        }
        Log("perf: slowest 30 s: worst mod frame %.1f ms at %02d:%02d:%02d.%03d [%s] | scopes: %s | scans: %s", worst,
            g_worstModAt.wHour, g_worstModAt.wMinute, g_worstModAt.wSecond, g_worstModAt.wMilliseconds,
            g_worstModTop.empty() ? "-" : g_worstModTop.c_str(), top.empty() ? "-" : top.c_str(), scans.c_str());
    }
    g_worstMod30 = 0;
    g_worstModTop.clear();
}

void Report(bool manual) {
    PERF_SCOPE("perf");
    const int64_t now = Qpc();
    const double secs = static_cast<double>(now - g_winStart) / g_freq;
    const uint32_t frames = g_frames;
    const char* tag = manual ? " (!perf)" : "";

    // Frames.
    if (frames) {
        float p95 = 0, p99 = 0;
        if (!g_frameMsList.empty()) {
            auto& v = g_frameMsList;
            const size_t i95 = std::min(v.size() - 1, static_cast<size_t>(v.size() * 0.95));
            std::nth_element(v.begin(), v.begin() + i95, v.end());
            p95 = v[i95];
            const size_t i99 = std::min(v.size() - 1, static_cast<size_t>(v.size() * 0.99));
            std::nth_element(v.begin() + i95, v.begin() + i99, v.end());
            p99 = v[i99];
        }
        const double avg = Ms(g_frameSum) / frames;
        char quiet[48] = "";
        if (g_hitchQuiet) snprintf(quiet, sizeof(quiet), " (%u hitch lines not shown)", g_hitchQuiet);
        char saves[80] = "";
        if (g_savesWin || g_loadsWin)
            snprintf(saves, sizeof(saves), ", saves %u (%.0f ms), LoadGame %u (%.0f ms)", g_savesWin, g_saveMsWin,
                     g_loadsWin, g_loadMsWin);
        Log("perf: frames %u over %.1f s%s, avg %.1f ms (%.1f fps), p95 %.1f, p99 %.1f, max %.1f ms, "
            "hitches>50ms: %u, >%.0fms: %u%s%s",
            frames, secs, tag, avg, avg > 0 ? 1000.0 / avg : 0.0, p95, p99, Ms(g_frameMax), g_over50, g_hitchMs,
            g_overHitch, quiet, saves);
    }

    // Mod cost per subsystem (game thread) + other-thread sections.
    {
        int64_t modTotal = 0;
        uint64_t scopes = 0;
        std::string other;
        AcquireSRWLockExclusive(&g_secLock);
        for (Section* s = g_sections; s; s = s->next) {
            scopes += s->calls;
            if (s->otherThread) {
                if (s->calls) {
                    char b[80];
                    snprintf(b, sizeof(b), "%s%s %.1f ms in %u (max %.1f)", other.empty() ? "" : ", ", s->name,
                             Ms(s->total), s->calls, Ms(s->max));
                    other += b;
                }
            } else {
                modTotal += s->total;
            }
        }
        ReleaseSRWLockExclusive(&g_secLock);
        const uint32_t f = frames ? frames : 1;
        const std::string top = TopSections(false, 10, f);
        // Overhead estimate: ~3 QPC-equivalents per scope plus 4 per frame.
        const double overhead = (static_cast<double>(scopes) * 3.0 + f * 4.0) * g_qpcCostMs / f;
        Log("perf: mod %.2f ms/frame avg (engine tick %.1f, outside tick %.1f): %s%s%s | perf overhead ~%.3f ms/frame",
            Ms(modTotal) / f, Ms(g_engineSum) / f, Ms(g_frameSum - g_modSum - g_engineSum) / f, top.c_str(),
            other.empty() ? "" : " | other threads: ", other.c_str(), overhead);
        if (!manual) {
            AcquireSRWLockExclusive(&g_secLock);
            for (Section* s = g_sections; s; s = s->next) {
                s->total = s->max = 0;
                s->calls = 0;
            }
            ReleaseSRWLockExclusive(&g_secLock);
        }
    }

    // Network.
    {
        PeerStats peers[kMaxPeers];
        uint64_t tbOut[256], tbIn[256];
        uint32_t tOut[256], tIn[256];
        AcquireSRWLockExclusive(&g_netLock);
        memcpy(peers, g_peers, sizeof(peers));
        memcpy(tbOut, g_typeBytesOut, sizeof(tbOut));
        memcpy(tbIn, g_typeBytesIn, sizeof(tbIn));
        memcpy(tOut, g_typeOut, sizeof(tOut));
        memcpy(tIn, g_typeIn, sizeof(tIn));
        if (!manual) {
            memset(g_typeBytesOut, 0, sizeof(g_typeBytesOut));
            memset(g_typeBytesIn, 0, sizeof(g_typeBytesIn));
            memset(g_typeOut, 0, sizeof(g_typeOut));
            memset(g_typeIn, 0, sizeof(g_typeIn));
            for (auto& p : g_peers) {
                if (p.gone) p = PeerStats{};
                p.bytesOut = p.bytesIn = 0;
                p.pktsOut = p.pktsIn = 0;
                p.rttMax = p.rtt;
            }
        }
        ReleaseSRWLockExclusive(&g_netLock);
        std::string line;
        char b[200];
        for (auto& p : peers) {
            if (!p.used) continue;
            char loss[24] = "n/a";
            if (p.loss >= 0) snprintf(loss, sizeof(loss), "%.1f%%", p.loss);
            char who[16];
            if (p.id >= 0) snprintf(who, sizeof(who), "player %d", p.id);
            else snprintf(who, sizeof(who), "peer");
            snprintf(b, sizeof(b), "%s%s%s: out %.1f KB/%u pkts, in %.1f KB/%u pkts, rtt %u ms (max %u), loss %s",
                     line.empty() ? "" : " | ", who, p.gone ? " (left)" : "", p.bytesOut / 1024.0, p.pktsOut,
                     p.bytesIn / 1024.0, p.pktsIn, p.rtt, p.rttMax, loss);
            line += b;
        }
        auto topTypes = [](const uint64_t* bytes, const uint32_t* n) {
            std::vector<int> idx;
            for (int i = 0; i < 256; ++i)
                if (bytes[i]) idx.push_back(i);
            std::sort(idx.begin(), idx.end(), [&](int a, int c) { return bytes[a] > bytes[c]; });
            std::string s;
            char t[64];
            for (size_t i = 0; i < idx.size() && i < 4; ++i) {
                snprintf(t, sizeof(t), "%smsg %d %.1f KB (%u)", s.empty() ? "" : ", ", idx[i], bytes[idx[i]] / 1024.0,
                         n[idx[i]]);
                s += t;
            }
            return s.empty() ? std::string("-") : s;
        };
        if (!line.empty())
            Log("perf: net %s | largest out: %s | largest in: %s", line.c_str(), topTypes(tbOut, tOut).c_str(),
                topTypes(tbIn, tIn).c_str());
    }

    // Memory.
    {
        AcquireSRWLockShared(&g_memLock);
        const MemSample m = g_mem;
        ReleaseSRWLockShared(&g_memLock);
        if (m.valid)
            Log("perf: mem working set %.0f MB (peak %.0f), private %.0f MB, address space %.0f of %.0f MB used, "
                "%.0f MB free (largest free block %.0f MB)%s",
                m.workingMB, m.peakWorkingMB, m.privateMB, m.vaTotalMB - m.vaFreeMB, m.vaTotalMB, m.vaFreeMB,
                m.largestFreeMB, m.vaFreeMB < kLowVaMB ? " - WARNING address space nearly full" : "");
    }

    // Game state.
    {
        const Counts c = CountGameState();
        unsigned tracked = 0, replicas = 0;
        RepPerfCounts(tracked, replicas);
        Log("perf: counts objects %d, actors %d, pawns %d, live enemies %d, puppets %u, rep: host tracks %u, "
            "replicas %u (%d replica pawns) | scale: %s",
            c.objects, c.actors, c.pawns, c.liveEnemies, static_cast<unsigned>(PuppetCount()), tracked, replicas,
            c.replicaPawns, ScalingSpawnSummary().c_str());
    }

    if (!manual) {
        g_winStart = now;
        g_frames = g_over50 = g_overHitch = g_hitchLines = g_hitchQuiet = 0;
        g_frameSum = g_frameMax = g_modSum = g_engineSum = 0;
        g_frameMsList.clear();
        g_saveMsWin = g_loadMsWin = 0;
        g_savesWin = g_loadsWin = 0;
    }
}
}  // namespace

// ================================ Section / Scope ===================================================
Section::Section(const char* n, bool any) : name(n), anyThread(any) {
    AcquireSRWLockExclusive(&g_secLock);
    next = g_sections;
    g_sections = this;
    ReleaseSRWLockExclusive(&g_secLock);
}

Scope::Scope(Section& s) {
    if (!g_enabled || !g_tid) return;
    if (GetCurrentThreadId() != g_tid) {
        if (!s.anyThread) return;
        s_ = &s;
        idx_ = -2;  // other thread: inclusive time under the lock
        t0_ = Qpc();
        return;
    }
    if (g_depth >= kMaxDepth) return;
    s_ = &s;
    idx_ = g_depth++;
    g_stack[idx_] = StackEntry{Qpc(), 0};
    prevSection_ = g_modSection;
    g_modSection = s.name;
    g_lastModSection = s.name;
    g_lastModSectionAt = PerfNowMs();
}

Scope::~Scope() {
    if (!s_) return;
    const int64_t now = Qpc();
    if (idx_ == -2) {
        const int64_t el = now - t0_;
        AcquireSRWLockExclusive(&g_secLock);
        s_->total += el;
        ++s_->calls;
        if (el > s_->max) s_->max = el;
        s_->total30 += el;
        ++s_->calls30;
        if (el > s_->max30) s_->max30 = el;
        s_->otherThread = true;
        ReleaseSRWLockExclusive(&g_secLock);
        return;
    }
    g_modSection = prevSection_;
    if (idx_ != g_depth - 1) {  // stale after ResetScopes: just unwind
        if (idx_ < g_depth) g_depth = idx_;
        return;
    }
    const int64_t el = now - g_stack[idx_].t0;
    g_depth = idx_;
    if (idx_ > 0) g_stack[idx_ - 1].child += el;
    AddSelf(*s_, el - g_stack[idx_].child);
}

// ================================ public API ========================================================
void Init() {
    InitClock();
    const std::wstring ini = ConfigPath();
    g_enabled = GetPrivateProfileIntW(L"Perf", L"Enabled", 1, ini.c_str()) != 0;
    g_intervalS = std::max(1, std::min(600, static_cast<int>(GetPrivateProfileIntW(L"Perf", L"IntervalSeconds", 10, ini.c_str()))));
    g_hitchMs = std::max(20, std::min(10000, static_cast<int>(GetPrivateProfileIntW(L"Perf", L"HitchMs", 100, ini.c_str()))));
    // Calibrate the cost of one QPC read (for the overhead estimate).
    const int64_t a = Qpc();
    for (int i = 0; i < 1000; ++i) Qpc();
    g_qpcCostMs = Ms(Qpc() - a) / 1001.0;
    Log("perf: [Perf] Enabled=%d IntervalSeconds=%d HitchMs=%.0f (QPC %.0f ns)", g_enabled, g_intervalS, g_hitchMs,
        g_qpcCostMs * 1e6);
    if (!g_enabled) return;
    g_frameMsList.reserve(4096);
    if (HANDLE t = CreateThread(nullptr, 0, MemThread, nullptr, 0, nullptr)) CloseHandle(t);
}

bool Enabled() { return g_enabled; }

void FrameBegin() {
    if (!g_enabled) return;
    const int64_t now = Qpc();
    if (!g_tid) {
        InitClock();
        g_tid = GetCurrentThreadId();
        g_winStart = now;
        g_mapSeen = CurrentMapName();
    } else if (g_frameStart) {
        const int64_t dt = now - g_frameStart;
        ++g_frames;
        g_frameSum += dt;
        g_modSum += g_lastMod;
        g_engineSum += g_lastEngine;
        if (dt > g_frameMax) g_frameMax = dt;
        const double ms = Ms(dt);
        if (g_frameMsList.size() < kMaxSamples) g_frameMsList.push_back(static_cast<float>(ms));
        if (ms > 50.0) ++g_over50;
        if (ms >= g_hitchMs) LogHitch(dt);
        else if (++g_mapCheckIn >= 30) {
            g_mapCheckIn = 0;
            g_mapSeen = CurrentMapName();
        }
    }
    g_depth = 0;  // nothing is open between frames
    g_rootIdx = -1;
    ++g_gen;
    g_saveMsFrame = g_loadMsFrame = 0;
    g_frameStart = now;
    if (now - g_winStart >= g_intervalS * g_freq) Report(false);
    if (!g_win30Start) g_win30Start = now;
    if (now - g_win30Start >= 30 * g_freq) {
        g_win30Start = now;
        LogSlowest();
    }
    g_modStart = Qpc();
    PushRoot();
}

void ModEnd() {
    if (!g_enabled || !g_tid) return;
    g_modEnd = Qpc();
    PopRoot(g_modEnd);
    g_lastMod = g_modEnd - g_frameStart;  // includes FrameBegin (and a report, if one ran)
    if (g_lastMod > g_worstMod30) {
        // a new worst of the 30 s window (a handful per window): its sections named while this frame's are known
        g_worstMod30 = g_lastMod;
        GetLocalTime(&g_worstModAt);
        g_worstModTop = Ms(g_lastMod) >= 2.0 ? TopSections(true, 4, 1) : std::string();
    }
}

void FrameEnd() {
    if (!g_enabled || !g_tid || !g_modEnd) return;
    g_lastEngine = Qpc() - g_modEnd;
}

void ResetScopes() {
    g_depth = 0;
    g_rootIdx = -1;
}

void NoteSave(double ms) {
    g_saveMsFrame += ms;
    g_saveMsWin += ms;
    ++g_savesWin;
}
void NoteLoad(double ms) {
    g_loadMsFrame += ms;
    g_loadMsWin += ms;
    ++g_loadsWin;
}

void NetSent(uintptr_t peer, uint8_t type, size_t bytes) {
    if (!g_enabled) return;
    AcquireSRWLockExclusive(&g_netLock);
    if (PeerStats* p = PeerSlot(peer)) {
        p->bytesOut += bytes;
        ++p->pktsOut;
    }
    g_typeBytesOut[type] += bytes;
    ++g_typeOut[type];
    ReleaseSRWLockExclusive(&g_netLock);
}

void NetRecv(uintptr_t peer, uint8_t type, size_t bytes) {
    if (!g_enabled) return;
    AcquireSRWLockExclusive(&g_netLock);
    if (PeerStats* p = PeerSlot(peer)) {
        p->bytesIn += bytes;
        ++p->pktsIn;
    }
    g_typeBytesIn[type] += bytes;
    ++g_typeIn[type];
    ReleaseSRWLockExclusive(&g_netLock);
}

void NetPeer(uintptr_t peer, int playerId, uint32_t rttMs, float lossPct) {
    if (!g_enabled) return;
    AcquireSRWLockExclusive(&g_netLock);
    if (PeerStats* p = PeerSlot(peer)) {
        p->id = playerId;
        p->rtt = rttMs;
        if (rttMs > p->rttMax) p->rttMax = rttMs;
        p->loss = lossPct;
    }
    ReleaseSRWLockExclusive(&g_netLock);
}

void NetPeerGone(uintptr_t peer) {
    AcquireSRWLockExclusive(&g_netLock);
    for (auto& p : g_peers)
        if (p.used && p.peer == peer) p.gone = true;
    ReleaseSRWLockExclusive(&g_netLock);
}

bool Command(const char* line) {
    if (strcmp(line, "perf") != 0) return false;
    if (!g_enabled || !g_tid) {
        Log("perf: off ([Perf] Enabled=0) or no frame yet");
        return true;
    }
    Report(true);
    return true;
}
}  // namespace perf
}  // namespace coop
