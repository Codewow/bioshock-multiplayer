// Per-frame glue on the game thread: starts the overlay once, publishes the local player to the
// network layer and refreshes the overlay model.
#include <map>
#include <windows.h>
#include <tlhelp32.h>
#include "steamstats.h"
#include "session.h"
#include "frontend.h"

#include <windows.h>
#include <psapi.h>
#include <string>

#include "ai.h"
#include "arena.h"
#include "autopilot.h"
#include "pullin.h"
#include "tkprops.h"
#include "grenades.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "combat.h"
#include "engine.h"
#include "gamesync.h"
#include "input_isolation.h"
#include "loadout.h"
#include "log.h"
#include "menu.h"
#include "net.h"
#include "overlay.h"
#include "perf.h"
#include "puppets.h"
#include "pvp.h"
#include "prefetch.h"
#include "pvpmatch.h"
#include "pvpmodes.h"
#include "rep.h"
#include "scaling.h"
#include "steamnet.h"
#include "browser.h"
#include "story.h"
#include "sisters.h"
#include "world.h"
#include "worldsync.h"

namespace coop {
namespace {
float g_lookAtSeconds = 0.f;
bool g_fakeRemote = false;  // !puppettest: a fake remote player circling the local one
float g_fakeAngle = 0.f;
FVector g_fakePos{};
int g_fakePose = 0;  // !puppettest spin|face|side|back: 0 circles; else holds still, facing the player / side-on / away
// !patrol [dist]: walks the local player back and forth along its facing (testing aid, lets a
// background copy move while someone else uses the keyboard).
bool g_patrol = false;
FVector g_patrolA{}, g_patrolB{};
float g_patrolT = 0.f;
int g_patrolDir = 1;
// !follow: the local player follows the first remote player (testing aid).
bool g_follow = false;
float g_followBlocked = 0.f;
void* g_lastSpawned = nullptr;

FVector ActorLocation(void* a) {
    FVector v{};
    int off = FindPropertyOffset(a, "Location");
    if (off >= 0) v = *reinterpret_cast<FVector*>(reinterpret_cast<uintptr_t>(a) + off);
    return v;
}

void LogActor(void* a) {
    if (!a) { Log("debug: no spawned actor"); return; }
    FVector v = ActorLocation(a);
    int offCtrl = FindPropertyOffset(a, "Controller");
    void* ctrl = offCtrl >= 0 ? *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(a) + offCtrl) : nullptr;
    int offPhys = FindPropertyOffset(a, "Physics");
    int phys = offPhys >= 0 ? *reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(a) + offPhys) : -1;
    int offHp = FindPropertyOffset(a, "Health");
    float hp = offHp >= 0 ? *reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(a) + offHp) : -1.f;
    Log("debug: actor %s at (%.0f, %.0f, %.0f) phys=%d health=%.1f(off %d) controller=%p %s (off %d)",
        ObjectName(a).c_str(), v.X, v.Y, v.Z, phys, hp, offHp, ctrl, ctrl ? ClassName(ctrl).c_str() : "-", offCtrl);
}

// Debug commands from coop_cmd.txt lines starting with '!'.
// SEH wrapper (no C++ objects here): UObject::StaticLoadObject(Class, Outer 0, Name, File, 0x2002, 0, 0).
void* SehStaticLoad(void* fn, void* cls, const wchar_t* name, const wchar_t* file, bool& faulted) {
    using Fn = void*(__cdecl*)(void*, void*, const wchar_t*, const wchar_t*, uint32_t, void*, void*);
    __try {
        return reinterpret_cast<Fn>(fn)(cls, nullptr, name, file, 0x2002, nullptr, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        faulted = true;
        return nullptr;
    }
}

void HandleCommand(const char* line) {
    // !fe <AS method> [int]: call the front-end movie (testing aid: drive the main menu without input, e.g.
    // `!fe CoopNav 1`, `!fe AcceptOrSelect`).
    if (strncmp(line, "fe ", 3) == 0) {
        char m[64] = {};
        int n = 0;
        const int got = sscanf_s(line + 3, "%63s %d", m, static_cast<unsigned>(sizeof(m)), &n);
        const std::wstring wm(m, m + strlen(m));
        const bool ok = got >= 2 ? FlashCallInt(wm.c_str(), n) : FlashCallVoid(wm.c_str());
        Log("fe: %s%s -> %d", m, got >= 2 ? (" " + std::to_string(n)).c_str() : "", ok);
        return;
    }
    if (perf::Command(line)) return;         // !perf (performance window now)
    if (steamnet::HandleCommand(line)) return;
    if (BrowserCommand(line)) return;        // !browser (server list)
    if (MenuCommand(line)) return;           // !menu <page> | join <row> (multiplayer menu, testing aid)
    if (PvpModesCommand(line)) return;       // !mode, !round, !pvpcfg, !team (PvP game modes)
    if (PvpMatchCommand(line)) return;       // !match <map> <mode> (PvP match on a fresh map)
    if (PrefetchCommand(line)) return;       // !prefetch (next-level file cache warming)
    if (ArenaCommand(line)) return;          // !arena (FFA/TDM level clearing, spawn points)
    if (LoadoutCommand(line)) return;        // !loadout (PvP-mode weapons/plasmids, real inventory back)
    if (HandleAiCommand(line)) return;
    if (HandleScalingCommand(line)) return;  // !scale (difficulty scaling)
    if (RepCommand(line)) return;            // !rep (enemy replication, M9)
    if (SistersCommand(line)) return;        // !sisters (Tenenbaum gift globals, test aid)
        if (StoryCommand(line)) return;          // !story (host-authoritative level scripts)
    if (PullInCommand(line)) return;         // !pullin (pull-in on lock)
    if (TkPropsCommand(line)) return;        // !tkprops (Telekinesis prop sync)
    if (GrenadesCommand(line)) return;       // !grenades (enemy grenade sync, Telekinesis catch)
    if (AutopilotCommand(line)) return;      // !autopilot (testing aid: plays the campaign by itself)
    if (HandleWorldSyncCommand(line)) {
    } else if (strncmp(line, "nearest ", 8) == 0) {
        LocalPlayer p = ReadLocalPlayer();
        for (auto& [d, a] : FindNearestActors(line + 8, p.location, 8)) {
            const FVector* l = reinterpret_cast<const FVector*>(reinterpret_cast<uintptr_t>(a) + 0x1D8);
            Log("debug: %6.0f uu  %s (%s) at (%.0f, %.0f, %.0f)", d, ObjectPath(a).c_str(), ClassName(a).c_str(),
                l->X, l->Y, l->Z);
        }
    } else if (strncmp(line, "use ", 4) == 0) {
        LocalPlayer p = ReadLocalPlayer();
        void* obj = FindObjectByPath(line + 4);
        if (obj && !FindFunctionObject(obj, L"OnUsed")) obj = nullptr;  // not usable
        bool ok = obj && p.controller && CallFunction(p.controller, L"DispatchOnUsedEvents", &obj, sizeof(obj));
        Log("debug: use %s -> %p %d", line + 4, obj, ok);
    } else if (strncmp(line, "actors ", 7) == 0) {  // !actors <Class> [label/name filter]: test aid
        char cls[64] = {}, filt[64] = {};
        sscanf_s(line + 7, "%63s %63s", cls, static_cast<unsigned>(sizeof(cls)), filt, static_cast<unsigned>(sizeof(filt)));
        LocalPlayer p = ReadLocalPlayer();
        int shown = 0;
        for (auto& [d, a] : FindNearestActors(cls, p.location, 2000)) {
            const std::string label = GetNameProp(a, "Label"), name = ObjectName(a);
            if (filt[0] && label.find(filt) == std::string::npos && name.find(filt) == std::string::npos) continue;
            const FVector l = ActorLocation(a);
            Log("actors: %s label=%s at (%.0f, %.0f, %.0f) dist %.0f", name.c_str(), label.c_str(), l.X, l.Y, l.Z, d);
            if (++shown >= 40) break;
        }
        Log("actors: %d shown", shown);
    } else if (strncmp(line, "goto ", 5) == 0) {
        FVector to{};
        LocalPlayer p = ReadLocalPlayer();
        if (p.pawn && sscanf_s(line + 5, "%f %f %f", &to.X, &to.Y, &to.Z) == 3) {
            bool ok = MoveActorTo(p.pawn, to, true);
            Log("debug: goto (%.0f, %.0f, %.0f) -> %d", to.X, to.Y, to.Z, ok);
        }
    } else if (strncmp(line, "combat", 6) == 0) {
        CombatCommand(line);
    } else if (PvpCommand(line)) {
    } else if (strncmp(line, "puppetkill ", 11) == 0) {  // test: kill a remote player's body
        void* a = PuppetActor(static_cast<uint8_t>(atoi(line + 11)));
        Log("puppetkill: %p -> %s", a, a && CombatKillPawn(a, "StandardBulletStimuliSet") ? "dead" : "still alive");
    } else if (strncmp(line, "puppets ", 8) == 0) {
        const bool on = strcmp(line + 8, "on") == 0;
        SetPuppetsEnabled(on);
        Log("debug: puppets %s", on ? "on" : "off");
    } else if (strcmp(line, "follow") == 0) {
        g_follow = !g_follow;
        g_patrol = false;
        g_followBlocked = 0.f;
        Log("debug: follow %s", g_follow ? "on" : "off");
    } else if (strncmp(line, "patrol", 6) == 0) {
        g_patrol = !g_patrol;
        LocalPlayer p = ReadLocalPlayer();
        float dist = line[6] == ' ' ? static_cast<float>(atof(line + 7)) : 400.f;
        if (dist < 50.f) dist = 400.f;
        constexpr float kU2R = 6.28318530718f / 65536.f;
        const float yaw = (p.rotation.Yaw & 0xFFFF) * kU2R;
        g_patrolA = p.location;
        g_patrolB = FVector{p.location.X + cosf(yaw) * dist, p.location.Y + sinf(yaw) * dist, p.location.Z};
        g_patrolT = 0.f;
        g_patrolDir = 1;
        Log("debug: patrol %s (%.0f uu)", g_patrol ? "on" : "off", dist);
    } else if (strncmp(line, "puppettest", 10) == 0) {
        const char* a = line + 10;
        while (*a == ' ') ++a;
        const int pose = !strcmp(a, "face") ? 1 : !strcmp(a, "side") ? 2 : !strcmp(a, "back") ? 3 : !strcmp(a, "spin") ? 0 : -1;
        if (pose < 0) g_fakeRemote = !g_fakeRemote;
        else g_fakeRemote = true, g_fakePose = pose;
        Log("debug: fake remote player %s (pose %d: 0 circling, 1 facing you, 2 side-on, 3 facing away)",
            g_fakeRemote ? "on" : "off", g_fakePose);
    } else if (strncmp(line, "containers nomaterial ", 22) == 0) {
        ContainersTestNoMaterial(strcmp(line + 22, "on") == 0);
    } else if (strncmp(line, "input", 5) == 0 && (line[5] == 0 || line[5] == ' ')) {
        InputDebugCommand(line + 5);
    } else if (strcmp(line, "menu on") == 0 || strcmp(line, "menu off") == 0) {  // test: the multiplayer menu (screenshots)
        SetMenuVisible(line[6] == 'n');
        Log("debug: multiplayer menu %s", line + 5);
    } else if (strncmp(line, "shot ", 5) == 0) {  // 2026-12-23: in-process screenshot (windows stay in the background)
        const std::string path = line + 5;
        OverlayRequestShot(std::wstring(path.begin(), path.end()));
        Log("debug: shot requested -> %s", path.c_str());
    } else if (strncmp(line, "fnprobe ", 8) == 0 || strncmp(line, "callfn ", 7) == 0) {
        // research / test aid (2026-12-23, 1-Medical DormantBot hack): "fnprobe <obj> <fn,fn,...>" logs which script
        // functions an object has (parm bytes); "callfn <obj> <fn>" calls one with zeroed parms (logged CHEAT).
        // <obj>: player, controller, or an actor name or Label.
        const bool call = line[0] == 'c';
        char who[128] = {}, fns[512] = {}, arg0[256] = {};
        if (sscanf_s(line + (call ? 7 : 8), "%127s %511s %31s", who, static_cast<unsigned>(sizeof(who)), fns, static_cast<unsigned>(sizeof(fns)), arg0,
                     static_cast<unsigned>(sizeof(arg0))) < 2) {
            Log("debug: usage !fnprobe <obj> <fn,fn,...> | !callfn <obj> <fn>");
            return;
        }
        LocalPlayer p = ReadLocalPlayer();
        void* obj = nullptr;
        if (_stricmp(who, "player") == 0) obj = p.pawn;
        else if (_stricmp(who, "controller") == 0) obj = p.controller;
        else
            for (void* a : FindObjectsOfClass("Actor", "", 200000))
                if (a && (_stricmp(ObjectName(a).c_str(), who) == 0 || _stricmp(GetNameProp(a, "Label").c_str(), who) == 0)) {
                    obj = a;
                    break;
                }
        if (!obj) {
            Log("debug: %s: no object '%s'", call ? "callfn" : "fnprobe", who);
            return;
        }
        std::string list = fns;
        size_t at = 0;
        while (at <= list.size()) {
            size_t e = list.find(',', at);
            if (e == std::string::npos) e = list.size();
            const std::string fn = list.substr(at, e - at);
            at = e + 1;
            if (fn.empty()) continue;
            const std::wstring w(fn.begin(), fn.end());
            const int sz = FunctionParmsSize(obj, w.c_str());
            if (!call) {
                if (sz >= 0) Log("debug: fnprobe %s (%s): %s() parms %d bytes", ObjectName(obj).c_str(), ClassName(obj).c_str(), fn.c_str(), sz);
                continue;
            }
            uint8_t parms[256] = {};
            // optional 3rd word: comma list of 4-byte parm slots: pawn, controller, an integer, or an actor name/Label
            {
                std::string al = arg0;
                size_t q = 0, slot = 0;
                while (q < al.size() && slot < 64) {
                    size_t e2 = al.find(',', q);
                    if (e2 == std::string::npos) e2 = al.size();
                    const std::string t = al.substr(q, e2 - q);
                    q = e2 + 1;
                    uint32_t v = 0;
                    if (_stricmp(t.c_str(), "pawn") == 0) v = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p.pawn));
                    else if (_stricmp(t.c_str(), "controller") == 0) v = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p.controller));
                    else if (!t.empty() && (isdigit(static_cast<unsigned char>(t[0])) || t[0] == '-')) v = static_cast<uint32_t>(strtol(t.c_str(), nullptr, 0));
                    else
                        for (void* a : FindObjectsOfClass("Actor", "", 200000))
                            if (a && (_stricmp(ObjectName(a).c_str(), t.c_str()) == 0 || _stricmp(GetNameProp(a, "Label").c_str(), t.c_str()) == 0)) {
                                v = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(a));
                                break;
                            }
                    memcpy(parms + 4 * slot++, &v, 4);
                }
            }
            const bool ok = sz >= 0 && sz <= 256 && CallFunction(obj, w.c_str(), parms, sizeof(parms));
            Log("debug: CHEAT callfn %s (%s).%s(%s) parms %d -> %d", ObjectName(obj).c_str(), ClassName(obj).c_str(), fn.c_str(), arg0, sz, ok);
            break;
        }
        if (!call) Log("debug: fnprobe %s done", ObjectName(obj).c_str());
    } else if (strcmp(line, "actor") == 0) {
        LogActor(g_lastSpawned);
    } else if (strcmp(line, "achlist") == 0) {
        SteamStatsListAchievements();
    } else if (strncmp(line, "flashm ", 7) == 0) {  // test aid: "flashm <Movie> <Method> [int]" on a named playing movie
        char mv[64] = {}, fn[64] = {};
        int n = 0;
        const int got = sscanf_s(line + 7, "%63s %63s %d", mv, static_cast<unsigned>(sizeof(mv)), fn, static_cast<unsigned>(sizeof(fn)), &n);
        const std::wstring wm(mv, mv + strlen(mv)), wf(fn, fn + strlen(fn));
        Log("debug: CHEAT flashm %s.%s%s -> %d", mv, fn, got >= 3 ? (" " + std::to_string(n)).c_str() : "",
            got >= 2 && FlashMovieCall(wm.c_str(), wf.c_str(), n, got >= 3));
    } else if (strncmp(line, "flash ", 6) == 0) {  // test aid: "flash <Function>" calls a function on the top Flash movie
        std::string fn = line + 6;
        const std::wstring w(fn.begin(), fn.end());
        Log("debug: CHEAT flash %s -> %d", fn.c_str(), FlashCallVoid(w.c_str()));
    } else if (strncmp(line, "face ", 5) == 0) {  // test aid: "face x y z" turns the view (and pawn) toward a point
        FVector t{};
        LocalPlayer p = ReadLocalPlayer();
        if (p.pawn && sscanf_s(line + 5, "%f %f %f", &t.X, &t.Y, &t.Z) == 3) {
            const float eyeZ = p.location.Z + 60.f;
            const float dx = t.X - p.location.X, dy = t.Y - p.location.Y, dz = t.Z - eyeZ;
            FRotator r{};
            r.Yaw = static_cast<int32_t>(atan2f(dy, dx) * 65536.f / 6.2831853f) & 0xFFFF;
            r.Pitch = static_cast<int32_t>(atan2f(dz, sqrtf(dx * dx + dy * dy)) * 65536.f / 6.2831853f) & 0xFFFF;
            SetActorRotation(p.pawn, FRotator{0, r.Yaw, 0});
            const bool ok = SetViewRotation(r);
            Log("debug: face (%.0f, %.0f, %.0f): yaw %d pitch %d -> %d", t.X, t.Y, t.Z, r.Yaw, r.Pitch, ok);
        }
    } else if (strncmp(line, "lookat", 6) == 0) {
        g_lookAtSeconds = 5.f;
        Log("debug: locking view onto first remote player for 5 s");
    } else if (strncmp(line, "dynload ", 8) == 0) {  // research: "dynload <ObjectClass> <Package.Object path>"
        char cls[64] = {}, path[256] = {};
        if (sscanf(line + 8, "%63s %255s", cls, path) == 2) {
            PROCESS_MEMORY_COUNTERS_EX m0{}, m1{};
            GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m0), sizeof(m0));
            const DWORD t0 = GetTickCount();
            std::wstring w(path, path + strlen(path));
            void* any = ReadLocalPlayer().pawn;
            void* r = DynamicLoadByPath(any, w.c_str(), cls);
            const DWORD t1 = GetTickCount();
            GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m1), sizeof(m1));
            Log("debug: dynload %s '%s' -> %p (%s) in %lu ms; private bytes %+.1f MB (now %.0f MB)", cls, path, r,
                r ? ObjectName(r).c_str() : "-", t1 - t0,
                (static_cast<double>(m1.PrivateUsage) - static_cast<double>(m0.PrivateUsage)) / 1048576.0,
                m1.PrivateUsage / 1048576.0);
        }
    } else if (strncmp(line, "staticload ", 11) == 0) {
        // research: "staticload <Pkg.Object> <file>": UObject::StaticLoadObject (RVA 0x6EC3A0, re/engine_core.md) with
        // an explicit file name, past DynamicLoadObject (which never opens a file in SeekFree mode).
        char name[256] = {}, file[300] = {};
        if (sscanf(line + 11, "%255s %299s", name, file) >= 1) {
            using Fn = void*(__cdecl*)(void*, void*, const wchar_t*, const wchar_t*, uint32_t, void*, void*);
            const Fn fn = reinterpret_cast<Fn>(ExeBase() + 0x6EC3A0);
            std::wstring wn(name, name + strlen(name)), wf(file, file + strlen(file));
            void* cls = FindLoadedClass("Class");
            PROCESS_MEMORY_COUNTERS_EX m0{}, m1{};
            GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m0), sizeof(m0));
            const DWORD t0 = GetTickCount();
            bool faulted = false;
            void* r = SehStaticLoad(reinterpret_cast<void*>(fn), cls, wn.c_str(), file[0] ? wf.c_str() : nullptr, faulted);
            const DWORD t1 = GetTickCount();
            GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m1), sizeof(m1));
            Log("debug: staticload '%s' file '%s' -> %p%s in %lu ms; private bytes %+.1f MB (now %.0f MB)", name,
                file[0] ? file : "-", r, faulted ? " (FAULTED)" : "", t1 - t0,
                (static_cast<double>(m1.PrivateUsage) - static_cast<double>(m0.PrivateUsage)) / 1048576.0,
                m1.PrivateUsage / 1048576.0);
        }
    } else if (strncmp(line, "objprops ", 9) == 0) {  // research: "objprops <Class> [depth]": first live instance
        char cls[64] = {}, sub[64] = {};
        int depth = 3;
        sscanf(line + 9, "%63s %d %63s", cls, &depth, sub);
        auto list = FindObjectsOfClass(cls, sub, 8);
        void* o = nullptr;
        for (void* x : list)
            if (ObjectName(x).find("Default__") == std::string::npos) o = x;
        Log("debug: objprops %s (%u found): %s %s", cls, static_cast<unsigned>(list.size()), o ? ObjectName(o).c_str() : "-",
            o ? DumpAllProps(o, depth).c_str() : "");
    } else if (strncmp(line, "objs ", 5) == 0) {  // research: "objs <Class>": every loaded object of the class
        char cls[64] = {};
        sscanf(line + 5, "%63s", cls);
        auto list = FindObjectsOfClass(cls, "", 400);
        std::string names;
        for (void* x : list) names += " " + ObjectPath(x);
        Log("debug: objs %s (%u):%s", cls, static_cast<unsigned>(list.size()), names.c_str());
    } else if (strncmp(line, "subclasses ", 11) == 0) {  // research: loaded classes derived from <Base>
        std::string out;
        int n = 0;
        for (auto& c : FindLoadedClasses("", 20000)) {
            void* cls = FindLoadedClass(c.substr(c.find('.') + 1).c_str());
            if (cls && ClassDerives(cls, line + 11)) {
                out += " " + c + (ClassIsAbstract(cls) == 1 ? "(abstract)" : "");
                ++n;
            }
        }
        Log("debug: %d loaded subclasses of %s:%s", n, line + 11, out.c_str());
    } else if (strncmp(line, "classes ", 8) == 0) {
        auto list = FindLoadedClasses(line + 8, 200);
        Log("debug: %u loaded classes matching '%s':", static_cast<unsigned>(list.size()), line + 8);
        for (auto& c : list) Log("  %s", c.c_str());
    } else if (strncmp(line, "spawn ", 6) == 0) {
        void* cls = FindLoadedClass(line + 6);
        if (!cls) {
            Log("debug: class '%s' is not loaded", line + 6);
            return;
        }
        CameraView cam = ReadCamera();
        LocalPlayer p = ReadLocalPlayer();
        if (!cam.valid) return;
        constexpr float kU2R = 6.28318530718f / 65536.f;
        const float yaw = (cam.rotation.Yaw & 0xFFFF) * kU2R;
        FVector at{p.location.X + cosf(yaw) * 200.f, p.location.Y + sinf(yaw) * 200.f, p.location.Z + 20.f};
        FRotator rot{0, (cam.rotation.Yaw + 32768) & 0xFFFF, 0};  // face the player
        void* a = SpawnActorOfClass(cls, at, rot);
        if (a) g_lastSpawned = a;
        Log("debug: spawn %s at (%.0f, %.0f, %.0f) -> %p %s", line + 6, at.X, at.Y, at.Z, a,
            a ? (ClassName(a) + "'" + ObjectName(a) + "'").c_str() : "(failed)");
    } else if (HandleGameSyncCommand(line)) {
    } else {
        Log("debug: unknown command '%s'", line);
    }
}

void ApplyLookAt(float dt) {
    if (g_lookAtSeconds <= 0.f) return;
    g_lookAtSeconds -= dt;
    auto remotes = RemotePlayers();
    CameraView cam = ReadCamera();
    if (!cam.valid) return;
    FVector t;
    if (g_fakeRemote) t = g_fakePos;
    else if (!remotes.empty()) t = remotes.front().location;
    else if (g_lastSpawned) t = ActorLocation(g_lastSpawned);
    else return;
    const float dx = t.X - cam.location.X, dy = t.Y - cam.location.Y, dz = t.Z - cam.location.Z;
    constexpr float kR2U = 32768.f / 3.14159265f;
    FRotator r{};
    r.Yaw = static_cast<int32_t>(atan2f(dy, dx) * kR2U) & 0xFFFF;
    r.Pitch = static_cast<int32_t>(atan2f(dz, sqrtf(dx * dx + dy * dy)) * kR2U) & 0xFFFF;
    SetViewRotation(r);
}

void ApplyPatrol(float dt) {
    if (!g_patrol) return;
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn) return;
    const float dx = g_patrolB.X - g_patrolA.X, dy = g_patrolB.Y - g_patrolA.Y;
    const float len = sqrtf(dx * dx + dy * dy);
    if (len < 1.f) return;
    g_patrolT += g_patrolDir * dt * 250.f / len;  // ~250 uu/s, a walking pace
    if (g_patrolT >= 1.f || g_patrolT <= 0.f) {
        g_patrolT = g_patrolT >= 1.f ? 1.f : 0.f;
        g_patrolDir = -g_patrolDir;
    }
    // Keep the current height (gravity/stairs handled by the game's walking physics).
    FVector to{g_patrolA.X + dx * g_patrolT, g_patrolA.Y + dy * g_patrolT, p.location.Z};
    if (!MoveActorTo(p.pawn, to, false)) g_patrolDir = -g_patrolDir;  // blocked: turn around
    constexpr float kR2U = 32768.f / 3.14159265f;
    int32_t yaw = static_cast<int32_t>(atan2f(dy * g_patrolDir, dx * g_patrolDir) * kR2U) & 0xFFFF;
    SetActorRotation(p.pawn, FRotator{0, yaw, 0});
    SetViewRotation(FRotator{0, yaw, 0});
}

void ApplyFollow(float dt) {
    if (!g_follow) return;
    LocalPlayer p = ReadLocalPlayer();
    auto remotes = RemotePlayers();
    if (!p.pawn || remotes.empty() || remotes.front().map != CurrentMapName()) return;
    const FVector& t = remotes.front().location;
    const float dx = t.X - p.location.X, dy = t.Y - p.location.Y, dz = t.Z - p.location.Z;
    const float d = sqrtf(dx * dx + dy * dy);
    constexpr float kR2U = 32768.f / 3.14159265f;
    if (d > 1.f) {
        const int32_t yaw = static_cast<int32_t>(atan2f(dy, dx) * kR2U) & 0xFFFF;
        SetActorRotation(p.pawn, FRotator{0, yaw, 0});
        SetViewRotation(FRotator{0, yaw, 0});
    }
    constexpr float kKeep = 150.f, kSpeed = 420.f, kJumpTo = 1500.f;
    if (d <= kKeep + 20.f) {
        g_followBlocked = 0.f;
        return;
    }
    if (d > kJumpTo || fabsf(dz) > 400.f || g_followBlocked > 0.75f) {
        // Too far, different floor or stuck: stop (Shift 12: no unchecked teleports to the other player).
        g_followBlocked = 0.f;
        return;
    }
    float step = kSpeed * dt;
    if (step > d - kKeep) step = d - kKeep;
    FVector to{p.location.X + dx / d * step, p.location.Y + dy / d * step, p.location.Z};
    if (MoveActorTo(p.pawn, to, false)) g_followBlocked = 0.f;
    else g_followBlocked += dt;
}

// Hang watchdog (3-Arcadia 13:02: the guest stopped responding, CPU rising, log silent): when the
// game thread has not reached SessionFrame for 15 s, suspend it once, log EIP and the return
// addresses on its stack that fall in the game or this DLL (resolve coop+RVA with build/dinput8.map),
// then resume it. Once per hang.
namespace {
volatile LONG g_frameTick = 0;
HANDLE g_gameThread = nullptr;
bool HangAddr(uintptr_t a, uintptr_t exe, uintptr_t dll, char* out, size_t n) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)) || mbi.Type != MEM_IMAGE) return false;
    const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
    if (base != exe && base != dll) return false;
    snprintf(out, n, "%s+0x%x", base == exe ? "game" : "coop", static_cast<unsigned>(a - base));
    return true;
}
// Any module: the file's base name (never a path) + offset, "?" outside images.
std::string HangAddrAny(uintptr_t a, uintptr_t exe, uintptr_t dll) {
    char b[96];
    if (HangAddr(a, exe, dll, b, sizeof(b))) return b;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)) || mbi.Type != MEM_IMAGE) return "?";
    wchar_t w[MAX_PATH] = {};
    if (!GetModuleFileNameW(static_cast<HMODULE>(mbi.AllocationBase), w, MAX_PATH)) return "?";
    const wchar_t* f = wcsrchr(w, L'\\');
    f = f ? f + 1 : w;
    char nb[64] = {};
    WideCharToMultiByte(CP_UTF8, 0, f, -1, nb, sizeof(nb) - 1, nullptr, nullptr);
    snprintf(b, sizeof(b), "%s+0x%x", nb, static_cast<unsigned>(a - reinterpret_cast<uintptr_t>(mbi.AllocationBase)));
    return b;
}
std::string HangChain(const CONTEXT& ctx, uintptr_t exe, uintptr_t dll, int frames) {
    std::string chain;
    uintptr_t fp = ctx.Ebp;
    for (int f = 0; f < frames && fp; ++f) {
        uintptr_t fr[2] = {};
        if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(fp), fr, sizeof(fr), nullptr)) break;
        chain += " " + HangAddrAny(fr[1], exe, dll);
        if (fr[0] <= fp) break;  // the chain must go up the stack
        fp = fr[0];
    }
    return chain;
}
// 2026-12-24 (4-Recreation SurviveOutburst, 2nd guest hang at game+0x866638 with 18 of 20 samples outside the game):
// the game thread looks parked in a lock wait, so log every other thread whose stack touches the game or this DLL:
// the one holding the lock should be among them.
void HangOtherThreads(uintptr_t exe, uintptr_t dll) {
    const DWORD me = GetCurrentThreadId(), game = GetThreadId(g_gameThread), pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te{sizeof(te)};
    int total = 0, shown = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == me || te.th32ThreadID == game) continue;
        ++total;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        if (!h) continue;
        if (SuspendThread(h) != static_cast<DWORD>(-1)) {
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            std::string eip, chain;
            if (GetThreadContext(h, &ctx)) {
                eip = HangAddrAny(ctx.Eip, exe, dll);
                chain = HangChain(ctx, exe, dll, 12);
            }
            ResumeThread(h);
            const std::string all = eip + chain;
            if (shown < 12 && (all.find("game+") != std::string::npos || all.find("coop+") != std::string::npos)) {
                ++shown;
                Log("hang: thread %lu eip %s | chain:%s", te.th32ThreadID, eip.c_str(), chain.c_str());
            }
        }
        CloseHandle(h);
    }
    CloseHandle(snap);
    Log("hang: %d other thread(s), %d shown (stack touches game or coop)", total, shown);
}
// 2026-12-24 (coordinator): the 3-Arcadia guest hang spun at game+0x866638/0x866685 with no debugger here. At 20 s
// without a frame: 20 EIP samples 100 ms apart (counted), an EBP-chain walk (16 frames) and the breadcrumbs (last mod
// section and its age, last script function the game dispatched, last function the mod called).
void HangNameInto(void* o, char* out, size_t n) {
    const std::string s = ObjectName(o);
    snprintf(out, n, "%s", s.c_str());
}
bool HangNameSafe(void* o, char* out, size_t n) {
    __try {
        HangNameInto(o, out, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
std::string HangName(void* o) {
    if (!o) return "-";
    char b[128] = {};
    return HangNameSafe(o, b, sizeof(b)) ? std::string(b) : std::string("?");
}
void HangSample(uintptr_t exe, uintptr_t dll) {
    std::map<std::string, int> eips;
    std::string chain;
    for (int i = 0; i < 20; ++i) {
        if (SuspendThread(g_gameThread) == static_cast<DWORD>(-1)) return;
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (GetThreadContext(g_gameThread, &ctx)) {
            ++eips[HangAddrAny(ctx.Eip, exe, dll)];
            if (i == 0) chain = HangChain(ctx, exe, dll, 16);
        }
        ResumeThread(g_gameThread);
        Sleep(100);
    }
    std::string hist;
    for (auto& [k, v] : eips) hist += " " + k + " x" + std::to_string(v);
    const char* sec = g_lastModSection;
    Log("hang: EIP samples (20 over 2 s):%s | EBP chain:%s", hist.c_str(), chain.empty() ? " -" : chain.c_str());
    Log("hang: breadcrumbs: last mod section '%s' %.0f ms before now; last script dispatch %s.%s; last mod call %s.%s",
        sec ? sec : "-", PerfNowMs() - g_lastModSectionAt, HangName(g_lastScriptSelf).c_str(), HangName(g_lastScriptFunc).c_str(),
        HangName(g_lastCallObj).c_str(), HangName(g_lastCallFunc).c_str());
    HangOtherThreads(exe, dll);
}
DWORD WINAPI HangWatchThread(LPVOID) {
    LONG last = -1;
    int still = 0;
    bool logged = false;
    const uintptr_t exe = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    HMODULE me = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&HangWatchThread), &me);
    const uintptr_t dll = reinterpret_cast<uintptr_t>(me);
    for (;;) {
        Sleep(1000);
        const LONG now = g_frameTick;
        if (now != last) {
            last = now;
            still = 0;
            logged = false;
            continue;
        }
        if (++still < 15 || !g_gameThread) continue;
        if (still == 20) HangSample(exe, dll);
        if (still == 60)
            Log("HANG: game thread stuck 60 s without a frame: this copy will not recover; the test harness relaunches from the last save");
        // Matrix Horde starts (1-Welcome 22:58, 1-Medical 00:41): the game thread spun (one core busy) inside
        // ProcessEvent called from HookTick. Log the mod section, then sample again at 30 s and 60 s.
        if (logged && still != 30 && still != 60) continue;
        logged = true;
        if (SuspendThread(g_gameThread) == static_cast<DWORD>(-1)) continue;
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        std::string trace = "eip(other)";
        char b[48];
        if (GetThreadContext(g_gameThread, &ctx)) {
            if (HangAddr(ctx.Eip, exe, dll, b, sizeof(b))) trace = b;
            int found = 0;
            for (uintptr_t sp = ctx.Esp; sp < ctx.Esp + 0x6000 && found < 32; sp += 4) {
                uintptr_t v = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(sp), &v, 4, nullptr)) break;
                if (HangAddr(v, exe, dll, b, sizeof(b))) {
                    trace += " ";
                    trace += b;
                    ++found;
                }
            }
        }
        ResumeThread(g_gameThread);
        const char* sec = g_modSection;
        Log("hang: game thread has not reached a frame for %d s (mod section '%s'): %s", still, sec ? sec : "-", trace.c_str());
    }
}
}  // namespace

void SessionFrame(float dt) {
    PERF_SCOPE("session");
    InterlockedIncrement(&g_frameTick);
    if (!g_gameThread) {
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_gameThread,
                        THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
        if (HANDLE t = CreateThread(nullptr, 0, HangWatchThread, nullptr, 0, nullptr)) CloseHandle(t);
    }
    const bool frozen = TravelFrozen();  // own ServerTravel running: no game-state work until the new map runs
    if (!frozen) {
        ApplyLookAt(dt);
        ApplyFollow(dt);
        ApplyPatrol(dt);
        { PERF_SCOPE("autopilot"); UpdateAutopilot(dt); }  // before the local state is published
    }
    static bool overlayStarted = false;
    if (!overlayStarted) {
        overlayStarted = true;
        StartOverlay();
        InstallXInputIsolation();
    }
    LocalPlayer p = ReadLocalPlayer();
    {
        static std::string lastMap;
        std::string m = CurrentMapName();
        if (m != lastMap) {
            Log("session: map '%s' -> '%s' (pawn %p)", lastMap.c_str(), m.c_str(), p.pawn);
            lastMap = m;
        }
    }
    if (p.pawn) {
        PlayerState s;
        s.map = CurrentMapName();
        s.location = p.location;
        s.rotation = p.rotation;
        // The pawn's own pitch is always level: send where the camera looks (remote bodies aim with it).
        if (const CameraView cv = ReadCamera(); cv.valid) s.rotation.Pitch = cv.rotation.Pitch;
        s.physics = p.physics;
        const uintptr_t pawn = reinterpret_cast<uintptr_t>(p.pawn);
        static const int offVel = FindPropertyOffset(p.pawn, "Velocity");
        static const int offCrouch = FindPropertyOffset(p.pawn, "bIsCrouched");  // Pawn, bit 0x20
        if (offVel >= 0) s.velocity = *reinterpret_cast<FVector*>(pawn + offVel);
        if (offCrouch >= 0 && (*reinterpret_cast<uint32_t*>(pawn + offCrouch) & 0x20)) s.flags |= kPlayerCrouched;
        static const int offHp = FindPropertyOffset(p.pawn, "Health");
        if (offHp >= 0 && *reinterpret_cast<float*>(pawn + offHp) <= 0.f) s.flags |= kPlayerDead;
        // The dying player's own side of "puppet: player N died" on the others (coverage origin, 2026-12-26)
        static bool s_wasDead = false;
        const bool dead = (s.flags & kPlayerDead) != 0;
        if (dead != s_wasDead) {
            s_wasDead = dead;
            if (dead) Log("session: I died -> dead flag sent to the others");
        }
        PublishLocalState(s);
    }
    auto remotes = RemotePlayers();
    if (g_fakeRemote && p.pawn) {
        if (g_fakePose == 0) g_fakeAngle += dt * 0.8f;
        else g_fakeAngle = (p.rotation.Yaw & 0xFFFF) * (6.28318530718f / 65536.f);  // in front of the camera
        static const float kPoseYaw[4] = {1.5708f, 3.14159f, 1.5708f, 0.f};  // relative to the direction out from the player
        PlayerState f;
        f.id = 200;
        f.name = "Puppet test";
        f.map = CurrentMapName();
        f.location = FVector{p.location.X + cosf(g_fakeAngle) * 250.f, p.location.Y + sinf(g_fakeAngle) * 250.f,
                             p.location.Z};
        f.rotation = FRotator{0, static_cast<int32_t>((g_fakeAngle + kPoseYaw[g_fakePose]) * 10430.38f) & 0xFFFF, 0};
        g_fakePos = f.location;
        remotes.push_back(f);
    }
    if (p.pawn && !frozen) { PERF_SCOPE("puppets"); UpdatePuppets(remotes, CurrentMapName(), dt); }
    if (!frozen) { PERF_SCOPE("ai"); UpdateAi(dt); }
    { PERF_SCOPE("net-rx"); PumpNetMessages(); }  // message handlers of every module (fragile ones dropped while frozen)
    if (!frozen) {
        { PERF_SCOPE("scaling"); UpdateScaling(dt); }  // after messages: uses the host parameters received this frame
        { PERF_SCOPE("world"); UpdateWorld(); }
        { PERF_SCOPE("worldsync"); UpdateWorldSync(dt); }  // doors + containers (scoped inside)
    }
    { PERF_SCOPE("story"); UpdateStory(dt); }
    if (!frozen) { PERF_SCOPE("sisters"); UpdateSisters(); }
    { PERF_SCOPE("overlay-model"); UpdateOverlayModel(); }
}
}  // namespace

void StartSession() {
    SetCommandHandler(&HandleCommand);
    // Level-change gate: remote bodies go before any map change (they come back once the new level runs).
    AddLevelChangeHook([] {
        DespawnPuppetsForSave(0);
        ForgetPuppetClassCaches();  // class pointers can be reused by the next level (7-BossFight crash 10:29:58)
    });
    StartWorldSync();
    steamnet::Start();  // before StartNet: a Steam session waits for it to initialise
    StartNet();
    AddFrameCallback(&SessionFrame);
    StartMenu();
    StartBrowser();  // server list: Steam lobbies, LAN discovery, master server (no messages)
    StartCombat();
    InitGameSync();
    StartPrefetch();  // after InitGameSync: its CreateFileW IAT hook chains after gamesync's
    StartPvp();
    StartPvpModes();  // PvP game modes: messages 90-91, round system (after StartPvp)
    StartArena();     // FFA/TDM arena: messages 85-88, level clearing, spawn points, fast respawn
    StartLoadout();   // PvP-mode loadout for the own player (no messages)
    StartPvpMatch();  // PvP match setup: map + mode picker, fresh map, automatic start (no messages)
    StartReplication();  // M9 enemy replication: messages 112-127 + its frame callback
    StartScaling();  // registers message 128 and the overlay panel (before the first frame)
    StartStory();    // story sync: messages 160-164 (host-authoritative level scripts)
    StartSisters();  // Little Sisters: messages 176-177 (first player decides, shared ADAM)
    StartAutopilot();  // testing aid, no messages ([Coop] Autopilot=0)
    StartPullIn();     // pull-in on lock (message 178)
    StartTkProps();    // Telekinesis prop sync (message 179)
    StartGrenades();   // enemy grenade sync + Telekinesis catch (message 180)
}
}  // namespace coop
