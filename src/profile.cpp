// Separate profile for joining copies. The game takes its user folders only from SHGetFolderPathW:
// CSIDL_APPDATA (ini files, MEMORY\CurrentGame level state) and CSIDL_PERSONAL (SaveGames). For a
// joining copy both are redirected to %LOCALAPPDATA%\BioShockCoop\profiles\<name>\{AppData,Documents},
// so it can never write to the player's real saves (which may sync to the cloud). The real saves are
// copied in at startup so the joining copy can load the same game as the host.
#include "profile.h"

#include <windows.h>
#include <shlobj.h>
#include <algorithm>
#include <string>
#include <vector>

#include "config.h"
#include "iat_hook.h"
#include "log.h"

namespace coop {
namespace {
using SHGetFolderPathW_t = HRESULT(WINAPI*)(HWND, int, HANDLE, DWORD, LPWSTR);
SHGetFolderPathW_t g_orig = nullptr;
std::wstring g_appData, g_documents;  // redirected roots (empty = not active)

std::wstring Widen(const std::string& s) {
    std::wstring w(s.size(), L'\0');
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), static_cast<int>(w.size()));
    w.resize(n > 0 ? n : 0);
    return w;
}

std::wstring SafeName(const std::string& name) {
    std::wstring w = Widen(name.empty() ? std::string("Guest") : name);
    for (auto& c : w)
        if (!(iswalnum(c) || c == L'-' || c == L'_')) c = L'_';
    return w;
}

void MakeDirs(const std::wstring& path) {
    for (size_t i = 3; i <= path.size(); ++i)
        if (i == path.size() || path[i] == L'\\') CreateDirectoryW(path.substr(0, i).c_str(), nullptr);
}

// Copies every file in src (non-recursive) to dst, overwriting; keeps timestamps (CopyFileW does).
int MirrorFiles(const std::wstring& src, const std::wstring& dst, bool overwrite) {
    MakeDirs(dst);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((src + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int n = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (CopyFileW((src + L"\\" + fd.cFileName).c_str(), (dst + L"\\" + fd.cFileName).c_str(), overwrite ? FALSE : TRUE))
            ++n;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return n;
}

// Copies the `count` newest files of src that dst does not have yet.
int MirrorNewest(const std::wstring& src, const std::wstring& dst, size_t count) {
    MakeDirs(dst);
    struct F {
        FILETIME t;
        std::wstring name;
    };
    std::vector<F> files;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((src + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) files.push_back({fd.ftLastWriteTime, fd.cFileName});
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(files.begin(), files.end(), [](const F& a, const F& b) { return CompareFileTime(&a.t, &b.t) > 0; });
    int n = 0;
    for (size_t i = 0; i < files.size() && i < count; ++i)
        if (CopyFileW((src + L"\\" + files[i].name).c_str(), (dst + L"\\" + files[i].name).c_str(), TRUE)) ++n;
    return n;
}

HRESULT WINAPI HookSHGetFolderPathW(HWND hwnd, int csidl, HANDLE token, DWORD flags, LPWSTR out) {
    const int folder = csidl & 0xFF;
    const std::wstring* root = folder == CSIDL_APPDATA ? &g_appData : folder == CSIDL_PERSONAL ? &g_documents : nullptr;
    if (root && !root->empty() && out && root->size() < MAX_PATH) {
        wcscpy_s(out, MAX_PATH, root->c_str());
        return S_OK;
    }
    return g_orig(hwnd, csidl, token, flags, out);
}
}  // namespace

void InstallProfileRedirect() {
    // 2026-12-23: test hosts wrote 527 saves (2.9 GB) into the real, OneDrive-synced SaveGames folder.
    // -coopprofile=<name> gives any copy (host included) its own profile under that name.
    if (Cfg().netMode != NetMode::Join && !Cfg().separateProfile && Cfg().profile.empty()) return;
    HMODULE exe = GetModuleHandleW(nullptr);
    g_orig = reinterpret_cast<SHGetFolderPathW_t>(
        HookIat(exe, "SHELL32.dll", "SHGetFolderPathW", reinterpret_cast<void*>(&HookSHGetFolderPathW)));
    if (!g_orig) {
        Log("profile: could not hook SHGetFolderPathW; refusing to share the real profile, exiting");
        // A joining copy must never write into the real save folder.
        TerminateProcess(GetCurrentProcess(), 3);
        return;
    }
    wchar_t local[MAX_PATH], realApp[MAX_PATH], realDocs[MAX_PATH];
    if (FAILED(g_orig(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local)) ||
        FAILED(g_orig(nullptr, CSIDL_APPDATA, nullptr, 0, realApp)) ||
        FAILED(g_orig(nullptr, CSIDL_PERSONAL, nullptr, 0, realDocs))) {
        Log("profile: could not resolve user folders; exiting");
        TerminateProcess(GetCurrentProcess(), 3);
        return;
    }
    const std::wstring base = std::wstring(local) + L"\\BioShockCoop\\profiles\\" +
                              SafeName(Cfg().profile.empty() ? Cfg().playerName : Cfg().profile);
    g_appData = base + L"\\AppData";
    g_documents = base + L"\\Documents";
    // Settings: copy once (keep the profile's own changes afterwards).
    int ini = MirrorFiles(std::wstring(realApp) + L"\\BioshockHD\\Bioshock", g_appData + L"\\BioshockHD\\Bioshock", false);
    // Saves: only the 6 newest real saves, and only those the profile lacks (2026-12-23: copying all 527, 2.9 GB, from
    // the OneDrive folder on every launch). Joining copies get the host's game by sync save anyway. A test profile
    // (-coopprofile) copies none: its saves are its own.
    int saves = Cfg().profile.empty() ? MirrorNewest(std::wstring(realDocs) + L"\\BioshockHD\\BioShock\\SaveGames",
                                                     g_documents + L"\\BioshockHD\\BioShock\\SaveGames", 6)
                                      : 0;
    MakeDirs(g_documents + L"\\BioshockHD\\BioShock\\SaveGames");
    Log("profile: separate profile at %ls (%d settings files seeded, %d saves copied)", base.c_str(), ini, saves);
}

bool ProfileRedirectActive() { return !g_appData.empty(); }

std::wstring NewestSaveName() {
    std::wstring dir;
    if (!g_documents.empty()) {
        dir = g_documents;
    } else {
        wchar_t docs[MAX_PATH];
        if (FAILED(SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, 0, docs))) return L"";
        dir = docs;
    }
    dir += L"\\BioshockHD\\BioShock\\SaveGames";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*.bsb").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return L"";
    std::wstring best;
    FILETIME bestT{};
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring n = fd.cFileName;
        if (n.size() < 5 || _wcsnicmp(n.c_str(), L"BSCoopSync", 10) == 0) continue;
        if (best.empty() || CompareFileTime(&fd.ftLastWriteTime, &bestT) > 0) {
            best = n.substr(0, n.size() - 4);
            bestT = fd.ftLastWriteTime;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return best;
}
}  // namespace coop
