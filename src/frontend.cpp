// Native front-end integration: serves a patched copy of pausePC.swf and bridges the movie to the
// DLL (console-command hook in, FlashMovie.CallMethod* out). See frontend.h and re/menu.md.
#include "frontend.h"

#include <windows.h>
#include <shlobj.h>
#include <MinHook.h>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "config.h"
#include "engine.h"
#include "log.h"
#include "swfpatch.h"

namespace coop {
namespace {
// BioshockHD.exe (ChangeNumber 29852) RVAs, see re/menu.md.
constexpr uintptr_t kRvaOpenerGlobal = 0x18AEFA8;  // gameswf s_opener_function (tu_file* (*)(const char*))
constexpr uintptr_t kRvaOpenerFn = 0x4EA980;       // the game's opener (GFileManager reader -> tu_file)
constexpr uintptr_t kRvaRegisterSites[] = {0x4EABD6, 0x7D48B0};  // mov dword ptr [global], imm32

using Opener_t = void*(__cdecl*)(const char* path);
Opener_t g_origOpener = nullptr;
std::mutex g_buildMu;
bool g_built = false, g_buildFailed = false;
std::string g_patchedPathAnsi;
volatile LONG g_patchedServed = 0;

using Exec_t = int(__thiscall*)(void* self, const wchar_t* cmd, void* ar);
Exec_t g_origExec = nullptr;
bool g_execHooked = false, g_execHookFailed = false;
FrontEndCommandFn g_handler = nullptr;

bool NativeMenuEnabled() { return GetPrivateProfileIntW(L"Menu", L"NativeMenu", 1, ConfigPath().c_str()) != 0; }

// Safety net: counts launches where the patched movie was served but its start screen never
// reported "ready" (bad patch, crash). After two such launches the original movie is used until
// the counter is reset in coop.ini.
constexpr int kMaxFailures = 2;
// The count belongs to one version of the patch ([Menu] NativeMenuPatch): a new patch starts at 0.
uint32_t PatchHash();
std::wstring PatchTag() {
    wchar_t t[16];
    swprintf_s(t, L"%08x", PatchHash());
    return t;
}
int NativeMenuFailures() {
    wchar_t tag[32] = {};
    GetPrivateProfileStringW(L"Menu", L"NativeMenuPatch", L"", tag, 32, ConfigPath().c_str());
    if (PatchTag() != tag) return 0;
    return GetPrivateProfileIntW(L"Menu", L"NativeMenuFailures", 0, ConfigPath().c_str());
}
void SetNativeMenuFailures(int n) {
    WritePrivateProfileStringW(L"Menu", L"NativeMenuPatch", PatchTag().c_str(), ConfigPath().c_str());
    WritePrivateProfileStringW(L"Menu", L"NativeMenuFailures", std::to_wstring(n).c_str(), ConfigPath().c_str());
}

bool EndsWithI(const char* s, const char* suffix) {
    const size_t a = strlen(s), b = strlen(suffix);
    return a >= b && _stricmp(s + a - b, suffix) == 0;
}

bool ReadAll(const std::wstring& path, std::vector<uint8_t>& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(h, &size) && size.QuadPart > 0 && size.QuadPart < (256ll << 20);
    if (ok) {
        out.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        ok = ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) && got == out.size();
    }
    CloseHandle(h);
    return ok;
}

bool WriteAll(const std::wstring& path, const std::vector<uint8_t>& data) {
    const std::wstring tmp = path + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    bool ok = WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &put, nullptr) && put == data.size();
    CloseHandle(h);
    return ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

// Builds the patched movie from the player's own original (swfpatch.cpp). Any mismatch: false, original served.
bool ApplyPatch(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    std::string why;
    if (ApplyPausePatch(in, out, &why)) return true;
    Log("menu: %s; native menu disabled (the F10 menu still works)", why.c_str());
    return false;
}

uint32_t PatchHash() { return PausePatchHash(); }

std::wstring CacheDir() {
    wchar_t local[MAX_PATH];
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local))) return std::wstring();
    std::wstring dir = std::wstring(local) + L"\\BioShockCoop";
    CreateDirectoryW(dir.c_str(), nullptr);
    dir += L"\\cache";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

// Builds (or reuses) the patched copy. Returns its ANSI path for the game's opener, or "".
std::string PatchedPath(const char* origPath) {
    std::lock_guard<std::mutex> l(g_buildMu);
    if (g_built) return g_patchedPathAnsi;
    if (g_buildFailed) return std::string();
    g_buildFailed = true;  // until proven otherwise

    wchar_t origW[MAX_PATH];
    if (!MultiByteToWideChar(CP_ACP, 0, origPath, -1, origW, MAX_PATH)) return std::string();
    wchar_t full[MAX_PATH];
    if (!GetFullPathNameW(origW, MAX_PATH, full, nullptr)) return std::string();
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(full, GetFileExInfoStandard, &fa)) {
        // The game hands the opener a path relative to its content root, not to the working
        // directory (Build\Final). The movie lives in <game>\ContentBaked\pc\FlashMovies.
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring root(exe);
        for (int up = 0; up < 3 && !root.empty(); ++up) root = root.substr(0, root.find_last_of(L'\\'));
        const wchar_t* name = wcsrchr(full, L'\\');
        std::wstring alt = root + L"\\ContentBaked\\pc\\FlashMovies" + (name ? name : L"\\PausePC.swf");
        if (!GetFileAttributesExW(alt.c_str(), GetFileExInfoStandard, &fa)) {
            Log("menu: cannot stat %ls or %ls", full, alt.c_str());
            return std::string();
        }
        wcsncpy_s(full, alt.c_str(), _TRUNCATE);
        Log("menu: front end movie found at %ls", full);
    }
    const std::wstring dir = CacheDir();
    if (dir.empty()) return std::string();
    // The copy must keep the movie's file name: the game localizes every text field from the
    // .lbf section named after the file the opener was given ([pausePC] key = field variable), so a
    // different name leaves default texts such as "DIRECTOR COMMENTARY" unlocalized.
    const char* base = strrchr(origPath, '\\');
    const char* base2 = strrchr(origPath, '/');
    if (base2 > base) base = base2;
    base = base ? base + 1 : origPath;
    wchar_t baseW[MAX_PATH];
    if (!*base || !MultiByteToWideChar(CP_ACP, 0, base, -1, baseW, MAX_PATH)) return std::string();
    const std::wstring movieDir = dir + L"\\FlashMovies";
    CreateDirectoryW(movieDir.c_str(), nullptr);
    const std::wstring outPath = movieDir + L"\\" + baseW;
    DeleteFileW((dir + L"\\PausePC_coop.swf").c_str());  // name used by the first version
    wchar_t key[128];
    swprintf_s(key, L"%u-%08lx%08lx-%08x", static_cast<unsigned>(fa.nFileSizeLow), fa.ftLastWriteTime.dwHighDateTime,
               fa.ftLastWriteTime.dwLowDateTime, PatchHash());
    const std::wstring keyPath = dir + L"\\PausePC_coop.key";
    std::vector<uint8_t> keyFile;
    const bool cached = ReadAll(keyPath, keyFile) &&
                        std::wstring(reinterpret_cast<wchar_t*>(keyFile.data()), keyFile.size() / 2) == key &&
                        GetFileAttributesW(outPath.c_str()) != INVALID_FILE_ATTRIBUTES;
    if (!cached) {
        std::vector<uint8_t> in, out;
        if (!ReadAll(full, in)) {
            Log("menu: cannot read %ls", full);
            return std::string();
        }
        if (!ApplyPatch(in, out)) return std::string();
        std::vector<uint8_t> k(reinterpret_cast<uint8_t*>(key), reinterpret_cast<uint8_t*>(key) + wcslen(key) * 2);
        if (!WriteAll(outPath, out) || !WriteAll(keyPath, k)) {
            Log("menu: cannot write %ls", outPath.c_str());
            return std::string();
        }
        Log("menu: built patched front end %ls (%zu -> %zu bytes)", outPath.c_str(), in.size(), out.size());
    }
    // The game's opener takes a narrow path: make sure ours survives the conversion.
    std::wstring usable = outPath;
    BOOL lossy = FALSE;
    char narrow[MAX_PATH * 2];
    int n = WideCharToMultiByte(CP_ACP, 0, usable.c_str(), -1, narrow, sizeof(narrow), nullptr, &lossy);
    if (n <= 0 || lossy) {
        wchar_t shortPath[MAX_PATH];
        if (!GetShortPathNameW(outPath.c_str(), shortPath, MAX_PATH)) return std::string();
        n = WideCharToMultiByte(CP_ACP, 0, shortPath, -1, narrow, sizeof(narrow), nullptr, &lossy);
        if (n <= 0 || lossy) {
            Log("menu: cache path is not representable in the ANSI code page; native menu disabled");
            return std::string();
        }
    }
    g_patchedPathAnsi = narrow;
    g_built = true;
    g_buildFailed = false;
    return g_patchedPathAnsi;
}

void PatchedPathInto(const char* path, char* out, size_t n) {
    strncpy_s(out, n, PatchedPath(path).c_str(), _TRUNCATE);
}

// SEH wrapper (no C++ objects here): a fault while building must never take the game down.
bool TryPatchedPath(const char* path, char* out, size_t n) {
    out[0] = 0;
    __try {
        PatchedPathInto(path, out, n);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = 0;
        return false;
    }
    return out[0] != 0;
}

void* __cdecl CoopOpener(const char* path) {
    if (path && EndsWithI(path, "PausePC.swf") && NativeMenuEnabled() && NativeMenuFailures() >= kMaxFailures) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            Log("menu: native menu skipped: the patched front end failed to come up %d times "
                "(set [Menu] NativeMenuFailures=0 in coop.ini to try again)", kMaxFailures);
        }
    } else if (path && EndsWithI(path, "PausePC.swf") && NativeMenuEnabled()) {
        char patched[MAX_PATH * 2];
        if (TryPatchedPath(path, patched, sizeof(patched))) {
            void* f = g_origOpener(patched);
            // tu_file::m_error at +0x24 (checked the same way by the game's caller).
            if (f && *reinterpret_cast<int*>(reinterpret_cast<uintptr_t>(f) + 0x24) == 0) {
                if (InterlockedExchange(&g_patchedServed, 1) == 0) SetNativeMenuFailures(NativeMenuFailures() + 1);
                Log("menu: serving patched front end for '%s'", path);
                return f;
            }
            Log("menu: could not open the patched front end; using the original");
        }
    }
    return g_origOpener(path);
}

volatile LONG g_gathererChoice = 0;
// New Game / load seen in the front end's console commands (2026-12-22, shared intro: gamesync.cpp).
volatile ULONGLONG g_newGameMs = 0, g_loadGameMs = 0;
// 2026-12-25 (guest drain at Fontaine): a console command the host's copy must not run for a while (the game's
// POPINPUTCONTEXT NullInput for a drain the host never pushed: the guest drained). Game thread only.
std::wstring g_swallowCmd;
ULONGLONG g_swallowUntil = 0;
int g_swallowLeft = 0;
int __fastcall HookExec(void* self, void* /*edx*/, const wchar_t* cmd, void* ar) {
    if (cmd) {
        const wchar_t* c = cmd;
        while (*c == L' ') ++c;
        if (g_swallowLeft > 0 && !g_swallowCmd.empty() && _wcsicmp(c, g_swallowCmd.c_str()) == 0) {
            if (GetTickCount64() < g_swallowUntil) {
                --g_swallowLeft;
                Log("menu: exec '%ls' dropped (another player's action; this copy never pushed it)", c);
                return 1;
            }
            g_swallowLeft = 0;
        }
        if (_wcsnicmp(c, L"CoopMenu", 8) == 0 && (c[8] == 0 || c[8] == L' ')) {
            char narrow[256];
            WideCharToMultiByte(CP_UTF8, 0, c[8] ? c + 9 : L"", -1, narrow, sizeof(narrow), nullptr, nullptr);
            if (_strnicmp(narrow, "trace", 5) == 0) {  // diagnostics from the patched movie
                Log("menu: movie %s", narrow);
                return 1;
            }
            Log("menu: front end command '%s'", narrow);
            if (g_handler) g_handler(narrow);
            return 1;
        }
        // The Harvest/Rescue prompt is up while the game has pushed the GathererChoice input context
        // (the autopilot presses the key only then; 14:22 a press without it did nothing).
        if (_wcsicmp(c, L"SELECTEDNEWGAME") == 0) {
            g_newGameMs = GetTickCount64();
            Log("menu: New Game selected in the front end");
        } else if (_wcsnicmp(c, L"LOADGAME ", 9) == 0 && !wcsstr(c, L"BSCoopSync")) {
            g_loadGameMs = GetTickCount64();
        }
        if (_wcsnicmp(c, L"PUSHINPUTCONTEXT GathererChoice", 31) == 0) g_gathererChoice = 1;
        else if (_wcsnicmp(c, L"POPINPUTCONTEXT GathererChoice", 30) == 0) g_gathererChoice = 0;
        // Diagnostics: the first few hundred console commands (the movie's own "Trace ..." lines,
        // PlayFrontEndSound, LeftMainMenu, ...), to see what the front end does at runtime.
        static volatile LONG budget = 400;
        if (_wcsicmp(c, L"GETINPUTCONTEXT") != 0 && budget > 0 && InterlockedDecrement(&budget) >= 0)
            Log("menu: exec '%ls'", c);
    }
    return g_origExec(self, cmd, ar);
}

struct FStr {
    const wchar_t* data;
    int num, max;
    explicit FStr(const std::wstring& s)
        : data(s.c_str()), num(static_cast<int>(s.size()) + 1), max(static_cast<int>(s.size()) + 1) {}
};

void* PlayingMovie(const wchar_t* movieName);
void* PauseMovie() { return PlayingMovie(L"Pause"); }
void* FlashController() {
    LocalPlayer p = ReadLocalPlayer();
    if (!p.controller) return nullptr;
    void* level = GetObjectProp(p.controller, "Level");
    if (!level) return nullptr;
    struct {
        void* ret;
    } g{};
    if (!CallFunction(level, L"GetFlashGUIController", &g, sizeof(g))) return nullptr;
    return g.ret;
}
void* PlayingMovie(const wchar_t* movieName) {
    LocalPlayer p = ReadLocalPlayer();
    if (!p.controller) return nullptr;
    static int offLevel = -2;
    if (offLevel == -2) offLevel = FindPropertyOffset(p.controller, "Level");
    if (offLevel < 0) return nullptr;
    void* level = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(p.controller) + offLevel);
    if (!level) return nullptr;
    struct {
        void* ret;
    } g{};
    if (!CallFunction(level, L"GetFlashGUIController", &g, sizeof(g)) || !g.ret) return nullptr;
    struct {
        FNameValue name;
        void* ret;
    } m{};
    if (!LookupName(movieName, m.name)) return nullptr;
    if (!CallFunction(g.ret, L"GetPlayingMovie", &m, sizeof(m))) return nullptr;
    return m.ret;
}
}  // namespace

void SwallowConsoleCommand(const wchar_t* cmd, unsigned ms, int count) {
    g_swallowCmd = cmd ? cmd : L"";
    g_swallowUntil = GetTickCount64() + ms;
    g_swallowLeft = count;
}


void InstallFrontEndRedirect() {
    const uintptr_t base = ExeBase();
    const uintptr_t global = base + kRvaOpenerGlobal, fn = base + kRvaOpenerFn;
    for (uintptr_t rva : kRvaRegisterSites) {
        const uint8_t* ins = reinterpret_cast<const uint8_t*>(base + rva);
        if (ins[0] != 0xC7 || ins[1] != 0x05 || *reinterpret_cast<const uintptr_t*>(ins + 2) != global ||
            *reinterpret_cast<const uintptr_t*>(ins + 6) != fn) {
            Log("menu: opener registration at rva %#x does not match; native menu disabled", static_cast<unsigned>(rva));
            return;
        }
    }
    g_origOpener = reinterpret_cast<Opener_t>(fn);
    const uintptr_t ours = reinterpret_cast<uintptr_t>(&CoopOpener);
    for (uintptr_t rva : kRvaRegisterSites) {
        auto* imm = reinterpret_cast<uintptr_t*>(base + rva + 6);
        DWORD old = 0;
        if (!VirtualProtect(imm, 4, PAGE_EXECUTE_READWRITE, &old)) {
            Log("menu: VirtualProtect failed at rva %#x", static_cast<unsigned>(rva));
            return;  // the other site (if already patched) still points at a valid opener
        }
        *imm = ours;
        VirtualProtect(imm, 4, old, &old);
        FlushInstructionCache(GetCurrentProcess(), imm, 4);
    }
    // In case the registration already ran (it should not have this early).
    auto* g = reinterpret_cast<volatile uintptr_t*>(global);
    InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(g), static_cast<LONG>(ours), static_cast<LONG>(fn));
    Log("menu: gameswf file opener redirected (front end patch %s)", NativeMenuEnabled() ? "enabled" : "off in coop.ini");
}

bool EnsureFrontEndExecHook() {
    if (g_execHooked) return true;
    if (g_execHookFailed) return false;
    const uintptr_t fn = ViewportExecAddress();
    if (!fn) return false;
    g_execHookFailed = true;
    MH_STATUS s = MH_Initialize();
    if (s != MH_OK && s != MH_ERROR_ALREADY_INITIALIZED) return false;
    void* target = reinterpret_cast<void*>(fn);
    s = MH_CreateHook(target, reinterpret_cast<void*>(&HookExec), reinterpret_cast<void**>(&g_origExec));
    if (s == MH_OK) s = MH_EnableHook(target);
    if (s != MH_OK) {
        Log("menu: could not hook UViewport::Exec at %p (MinHook %d); native menu items will do nothing", target, s);
        return false;
    }
    g_execHooked = true;
    g_execHookFailed = false;
    Log("menu: UViewport::Exec hooked at %p", target);
    return true;
}

void SetFrontEndCommandHandler(FrontEndCommandFn fn) { g_handler = fn; }

bool FrontEndPatched() { return g_patchedServed != 0; }

void FrontEndReady() {
    static bool done = false;
    if (done) return;
    done = true;
    if (NativeMenuFailures() != 0) SetNativeMenuFailures(0);
}

bool FlashMoviePlaying() { return PauseMovie() != nullptr; }
bool NamedMoviePlaying(const wchar_t* movieName) { return PlayingMovie(movieName) != nullptr; }
uint64_t FrontEndNewGameAtMs() { return g_newGameMs; }
uint64_t FrontEndLoadGameAtMs() { return g_loadGameMs; }
// FlashGUIController.GetPCOptions().DifficultyValue (0 easy .. 3 extreme; set by the front end's difficulty events).
void* PcOptions() {
    void* fc = FlashController();
    if (!fc) return nullptr;
    struct {
        void* ret;
    } o{};
    if (!CallFunction(fc, L"GetPCOptions", &o, sizeof(o))) return nullptr;
    return o.ret;
}
int ReadDifficulty() {
    void* o = PcOptions();
    const int off = o ? FindPropertyOffset(o, "DifficultyValue") : -1;
    if (off < 0) return -1;
    return *reinterpret_cast<int*>(reinterpret_cast<uintptr_t>(o) + off);
}
bool WriteDifficulty(int v) {
    void* o = PcOptions();
    const int off = o ? FindPropertyOffset(o, "DifficultyValue") : -1;
    if (off < 0) return false;
    *reinterpret_cast<int*>(reinterpret_cast<uintptr_t>(o) + off) = v;
    return true;
}
bool GathererChoicePromptUp() { return g_gathererChoice != 0; }

bool FlashCallVoid(const wchar_t* method) {
    void* movie = PauseMovie();
    if (!movie) return false;
    std::wstring m(method);
    FStr parms(m);
    return CallFunction(movie, L"CallMethodVoid", &parms, sizeof(parms));
}

// Test aid (2026-12-26, Power to the People / Gatherer's Garden by a guest): a method of a named playing movie
// ("CraftingStation"), void or with one int.
bool FlashMovieCall(const wchar_t* movieName, const wchar_t* method, int a, bool withInt) {
    void* movie = PlayingMovie(movieName);
    if (!movie) return false;
    std::wstring m(method);
    if (!withInt) {
        FStr parms(m);
        return CallFunction(movie, L"CallMethodVoid", &parms, sizeof(parms));
    }
    struct {
        FStr method;
        int a;
    } parms{FStr(m), a};
    return CallFunction(movie, L"CallMethodInt", &parms, sizeof(parms));
}

bool FlashCallInt(const wchar_t* method, int a) {
    void* movie = PauseMovie();
    if (!movie) return false;
    std::wstring m(method);
    struct {
        FStr method;
        int a;
    } parms{FStr(m), a};
    return CallFunction(movie, L"CallMethodInt", &parms, sizeof(parms));
}

bool FlashCallStrStrInt(const wchar_t* method, const std::wstring& a, const std::wstring& b, int c) {
    void* movie = PauseMovie();
    if (!movie) return false;
    std::wstring m(method);
    struct {
        FStr method, a, b;
        int c;
    } parms{FStr(m), FStr(a), FStr(b), c};
    return CallFunction(movie, L"CallMethodStringStringInt", &parms, sizeof(parms));
}
}  // namespace coop
