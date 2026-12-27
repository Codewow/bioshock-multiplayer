#include "overlay.h"
#include "gamesync.h"

#include <windows.h>
#include <d3d11.h>
#include <intrin.h>
#include <dxgi.h>
#include <mutex>
#include <vector>
#include <cmath>
#include <string>
#include <vector>
#include <MinHook.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include "config.h"
#include "engine.h"
#include "hud.h"
#include "log.h"
#include "perf.h"
#include "input_isolation.h"
#include "menu.h"
#include "net.h"
#include "pvpmodes.h"
#include "story.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace coop {
namespace {
using Present_t = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
Present_t g_origPresent = nullptr;

struct UiModel {
    bool cameraValid = false;
    CameraView camera;
    LocalPlayer local;
    std::string map;
};
CRITICAL_SECTION g_modelLock;
UiModel g_model;

bool g_initialized = false;
bool g_failed = false;
bool g_visible = true;
HWND g_hwnd = nullptr;
WNDPROC g_origWndProc = nullptr;
ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
std::vector<OverlayDrawFn> g_drawCallbacks;

DWORD g_lastOsMouseTick = 0;  // last WM_MOUSEMOVE while the menu is open (OS cursor works)
ImVec2 g_virtualMouse(-1.f, -1.f);

bool IsInputMessage(UINT msg) {
    // WM_INPUT is not listed: the game must still read raw input so our GetRawInputData hook can
    // hand the mouse to the menu (the hook blanks the data for the game while the menu is open).
    return (msg >= WM_KEYFIRST && msg <= WM_KEYLAST) || (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST);
}

LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_CLOSE) GuestProgressFlush("window closed");
    // RunUnfocused: the engine stops rendering and ticking when it hears it lost focus. Hide those
    // notices so a co-op copy keeps running in the background (two copies side by side, tabbing out).
    if (Cfg().runUnfocused) {
        const bool deactivate = (msg == WM_ACTIVATEAPP && !wp) || (msg == WM_ACTIVATE && LOWORD(wp) == WA_INACTIVE) ||
                                msg == WM_KILLFOCUS || (msg == WM_NCACTIVATE && !wp);
        if (deactivate) {
            ClipCursor(nullptr);  // never keep the cursor trapped for another window
            if (msg == WM_NCACTIVATE) return DefWindowProcW(hwnd, msg, wp, lp);
            return 0;
        }
    }
    if (msg == WM_KEYDOWN && wp == VK_INSERT && !(lp & (1 << 30))) g_visible = !g_visible;
    // F10 toggles the multiplayer menu (on release). F10 is a Windows "system" key: swallow it so it
    // never starts the window's menu loop.
    if (wp == VK_F10 && (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYUP)) {
        if (msg == WM_KEYUP || msg == WM_SYSKEYUP) ToggleMenu();
        return 0;
    }
    // Horde ADAM shop: B opens/closes it between waves (on release), Esc closes it.
    if (!MenuVisible() && PvpModesShopAvailable() && wp == 'B' && (msg == WM_KEYDOWN || msg == WM_KEYUP)) {
        if (msg == WM_KEYUP) PvpModesShopToggle();
        return 0;
    }
    if (PvpModesShopVisible() && !MenuVisible() && msg == WM_KEYUP && wp == VK_ESCAPE) {
        PvpModesShopClose();
        return 0;
    }
    const bool menu = MenuVisible() || PvpModesShopVisible();
    if (MenuVisible() && msg == WM_KEYUP && wp == VK_ESCAPE) {
        // Close on release so the game never sees the Escape press.
        SetMenuVisible(false);
        return 0;
    }
    if (menu && msg == WM_MOUSEMOVE) g_lastOsMouseTick = GetTickCount();
    if (g_initialized) ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
    if (menu && IsInputMessage(msg)) {
        // Menu open: the game gets no input. Releases still pass so no key or button stays held,
        // and Alt+F4 still works.
        const bool release = msg == WM_KEYUP || msg == WM_SYSKEYUP || msg == WM_LBUTTONUP || msg == WM_RBUTTONUP ||
                             msg == WM_MBUTTONUP || msg == WM_XBUTTONUP;
        const bool altF4 = msg == WM_SYSKEYDOWN && wp == VK_F4;
        if (!release && !altF4) return 0;
    }
    return CallWindowProcW(g_origWndProc, hwnd, msg, wp, lp);
}

// Menu open: drive ImGui's mouse from the game's mouse device (DirectInput is usually exclusive,
// so the Windows cursor does not move) unless real WM_MOUSEMOVE messages are arriving.
void FeedMenuMouse() {
    ImGuiIO& io = ImGui::GetIO();
    const bool menu = MenuVisible() || PvpModesShopVisible();
    io.MouseDrawCursor = menu;
    if (!menu) {
        g_virtualMouse = ImVec2(-1.f, -1.f);
        return;
    }
    UiMouseInput mi = TakeUiMouseInput();
    if (g_virtualMouse.x < 0.f) g_virtualMouse = ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f);
    if (GetTickCount() - g_lastOsMouseTick < 500) return;  // OS cursor works: ImGui's Win32 backend has it
    g_virtualMouse.x += static_cast<float>(mi.dx);
    g_virtualMouse.y += static_cast<float>(mi.dy);
    if (g_virtualMouse.x < 0.f) g_virtualMouse.x = 0.f;
    if (g_virtualMouse.y < 0.f) g_virtualMouse.y = 0.f;
    if (g_virtualMouse.x > io.DisplaySize.x - 1.f) g_virtualMouse.x = io.DisplaySize.x - 1.f;
    if (g_virtualMouse.y > io.DisplaySize.y - 1.f) g_virtualMouse.y = io.DisplaySize.y - 1.f;
    io.AddMousePosEvent(g_virtualMouse.x, g_virtualMouse.y);
    if (mi.buttonsKnown)
        for (int b = 0; b < 3; ++b) io.AddMouseButtonEvent(b, mi.buttons[b]);
    if (mi.wheel) io.AddMouseWheelEvent(0.f, static_cast<float>(mi.wheel) / WHEEL_DELTA);
}

// ---- Occlusion read-back guard (Horde start hang, 2026-12-23) ------------------------------------------------
// The engine reads last frame's occlusion queries at exe+0x755518 with a loop that calls
// ID3D11DeviceContext::GetData(query, &u64, 8, 0) until it returns 0 (S_OK). The host hung there 4 times at a Horde
// start (1-Welcome x3, 1-Medical x1), with BS2 running and without it (04:30 rerun), the game thread spinning one core
// forever. A query that will never complete (not issued, or an error code) spins it endlessly. The guard: only for
// that caller, once the same query has failed for 250 ms, or at once on an error HRESULT, report "visible" (1 sample)
// and S_OK; the frame goes on and the next frame's queries are new. Logged with the HRESULT.
using GetData_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Asynchronous*, void*, UINT, UINT);
GetData_t g_origGetData = nullptr;
uintptr_t g_occlusionLoopRet = 0;
ID3D11Asynchronous* g_gdQuery = nullptr;
DWORD g_gdSince = 0;
unsigned g_gdRescues = 0;
HRESULT STDMETHODCALLTYPE HookGetData(ID3D11DeviceContext* ctx, ID3D11Asynchronous* q, void* data, UINT size, UINT flags) {
    const HRESULT hr = g_origGetData(ctx, q, data, size, flags);
    if (hr == S_OK || reinterpret_cast<uintptr_t>(_ReturnAddress()) != g_occlusionLoopRet) return hr;
    const DWORD now = GetTickCount();
    if (q != g_gdQuery) {
        g_gdQuery = q;
        g_gdSince = now;
    }
    if (FAILED(hr) || now - g_gdSince > 250) {
        static bool reasonLogged = false;
        if (hr == DXGI_ERROR_DEVICE_REMOVED && !reasonLogged && g_device) {
            reasonLogged = true;
            Log("gpu: D3D11 device removed, reason %08lx (887a0006 hung, 887a0007 reset, 887a0020 driver internal error)",
                static_cast<unsigned long>(g_device->GetDeviceRemovedReason()));
        }
        ++g_gdRescues;
        if (g_gdRescues <= 20 || (g_gdRescues & 255) == 0)
            Log("gpu: occlusion query %p did not complete (GetData hr %08lx after %lu ms); counted visible so the frame goes "
                "on (rescue %u)",
                static_cast<void*>(q), static_cast<unsigned long>(hr), static_cast<unsigned long>(now - g_gdSince), g_gdRescues);
        if (data && size == 8) *static_cast<unsigned long long*>(data) = 1;
        g_gdQuery = nullptr;
        return S_OK;
    }
    return hr;
}
void InstallOcclusionGuard(ID3D11DeviceContext* ctx) {
    if (g_origGetData || !ctx) return;
    if (!GetPrivateProfileIntW(L"Coop", L"OcclusionGuard", 1, ConfigPath().c_str())) {
        Log("gpu: occlusion guard off ([Coop] OcclusionGuard=0)");
        return;
    }
    const uintptr_t exe = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    // Only for the known build: the call at exe+0x755515 is "call dword ptr [edx+0x74]".
    const unsigned char* site = reinterpret_cast<const unsigned char*>(exe + 0x755515);
    if (site[0] != 0xFF || site[1] != 0x52 || site[2] != 0x74) {
        Log("gpu: occlusion guard not installed: exe+0x755515 is not the expected call");
        return;
    }
    g_occlusionLoopRet = exe + 0x755518;
    void* target = (*reinterpret_cast<void***>(ctx))[29];  // ID3D11DeviceContext::GetData
    if (MH_CreateHook(target, reinterpret_cast<void*>(&HookGetData), reinterpret_cast<void**>(&g_origGetData)) != MH_OK ||
        MH_EnableHook(target) != MH_OK) {
        g_origGetData = nullptr;
        Log("gpu: occlusion guard: could not hook GetData at %p", target);
        return;
    }
    Log("gpu: occlusion guard on (GetData %p, caller exe+0x755518)", target);
}

bool InitImGui(IDXGISwapChain* swap) {
    if (FAILED(swap->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&g_device)))) return false;
    g_device->GetImmediateContext(&g_context);
    InstallOcclusionGuard(g_context);
    DXGI_SWAP_CHAIN_DESC desc{};
    swap->GetDesc(&desc);
    g_hwnd = desc.OutputWindow;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // don't write imgui.ini into the game folder
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    ImGui::StyleColorsDark();
    ImGui::GetStyle().WindowRounding = 4.f;
    ImGui_ImplWin32_Init(g_hwnd);
    ImGui_ImplDX11_Init(g_device, g_context);
    g_origWndProc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&OverlayWndProc)));
    g_visible = Cfg().overlayStartVisible;
    Log("overlay: ImGui initialized (hwnd %p, %ux%u); window subclassed, RunUnfocused=%d", g_hwnd, desc.BufferDesc.Width,
        desc.BufferDesc.Height, Cfg().runUnfocused ? 1 : 0);
    return true;
}

// ---- HUD scale and fonts (hud.h) -------------------------------------------------------------------
float g_hudScale = 1.f;      // current scale (render thread)
float g_fontScale = 0.f;     // scale the atlas was built for (0 = not built)
float g_uiScaleIni = -1.f;   // [Overlay] UiScale
ImFont* g_bigFont = nullptr;

float ComputeHudScale(float height) {
    if (g_uiScaleIni < 0.f) {
        wchar_t b[32];
        GetPrivateProfileStringW(L"Overlay", L"UiScale", L"1.0", b, 32, ConfigPath().c_str());
        g_uiScaleIni = static_cast<float>(_wtof(b));
        if (!(g_uiScaleIni >= 0.25f && g_uiScaleIni <= 4.f)) g_uiScaleIni = 1.f;
    }
    float s = height > 0.f ? height / 1080.f : 1.f;
    s = s < 0.75f ? 0.75f : s > 3.f ? 3.f : s;
    return s * g_uiScaleIni;
}

// Before ImGui_ImplDX11_NewFrame. ImGui 1.92+ rasterizes glyphs at any size on demand (the DX11 backend
// supports ImGuiBackendFlags_RendererHasTextures), so the scale is just style.FontScaleMain plus the
// style sizes; text stays crisp at every resolution. A TrueType font (Segoe UI, else Arial) replaces
// the 13 px bitmap font once; without one the built-in font is used.
void UpdateHudFonts() {
    RECT rc{};
    const float h = g_hwnd && GetClientRect(g_hwnd, &rc) ? static_cast<float>(rc.bottom - rc.top) : 0.f;
    const float s = ComputeHudScale(h);
    g_hudScale = s;
    ImGuiIO& io = ImGui::GetIO();
    static bool fontLoaded = false;
    static std::string fontName = "built-in";
    if (!fontLoaded) {
        fontLoaded = true;
        wchar_t win[MAX_PATH];
        GetWindowsDirectoryW(win, MAX_PATH);
        for (const wchar_t* f : {L"\\Fonts\\segoeui.ttf", L"\\Fonts\\arial.ttf"}) {
            std::wstring p = std::wstring(win) + f;
            if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
            std::string path;
            for (wchar_t c : p) path += static_cast<char>(c < 128 ? c : '?');
            ImFont* font = io.Fonts->AddFontFromFileTTF(path.c_str(), 15.f);
            if (font) {
                io.FontDefault = font;
                g_bigFont = font;
                fontName = path;
            }
            break;
        }
    }
    if (g_fontScale > 0.f && fabsf(s - g_fontScale) < 0.01f) return;
    ImGuiStyle st;
    ImGui::StyleColorsDark(&st);
    st.WindowRounding = 4.f;
    st.ScaleAllSizes(s);
    st.FontSizeBase = 15.f;
    st.FontScaleMain = s;
    ImGui::GetStyle() = st;
    Log("overlay: HUD scale %.2f (window height %.0f, UiScale %.2f): font %s, %.0f px", s, h, g_uiScaleIni,
        fontName.c_str(), 15.f * s);
    g_fontScale = s;
}

// Projects a world point to screen pixels. UE axes: X forward, Y right, Z up; 65536 units = 360 deg.
bool WorldToScreen(const CameraView& cam, const FVector& p, float w, float h, ImVec2& out) {
    constexpr float kU2R = 6.28318530718f / 65536.f;
    int pitchU = cam.rotation.Pitch & 0xFFFF;
    if (pitchU > 32767) pitchU -= 65536;
    const float pitch = pitchU * kU2R, yaw = (cam.rotation.Yaw & 0xFFFF) * kU2R;
    const float cp = cosf(pitch), sp = sinf(pitch), cy = cosf(yaw), sy = sinf(yaw);
    const float fwd[3] = {cp * cy, cp * sy, sp};
    const float right[3] = {-sy, cy, 0.f};
    const float up[3] = {-sp * cy, -sp * sy, cp};
    const float d[3] = {p.X - cam.location.X, p.Y - cam.location.Y, p.Z - cam.location.Z};
    const float z = d[0] * fwd[0] + d[1] * fwd[1] + d[2] * fwd[2];
    if (z < 1.f) return false;
    const float x = d[0] * right[0] + d[1] * right[1] + d[2] * right[2];
    const float y = d[0] * up[0] + d[1] * up[1] + d[2] * up[2];
    const float scale = (w * 0.5f) / tanf(cam.fovDegrees * 0.5f * 3.14159265f / 180.f);
    out = ImVec2(w * 0.5f + x * scale / z, h * 0.5f - y * scale / z);
    return true;
}

void DrawFrame() {
    PERF_SCOPE_ANY("overlay-draw");
    UiModel m;
    EnterCriticalSection(&g_modelLock);
    m = g_model;
    LeaveCriticalSection(&g_modelLock);
    NetStatus ns = GetNetStatus();
    std::vector<PlayerState> remotes = RemotePlayers();
    ImGuiIO& io = ImGui::GetIO();

    // Markers over remote players in the same map (always shown, even when the panel is hidden).
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const bool endGame = StoryEndGameActive();  // shift 20: no tags over the ending movie / credits
    for (auto& r : remotes) {
        if (endGame || !m.cameraValid || r.map != m.map || !PvpModesShowMarker(r.id)) continue;
        ImVec2 s;
        if (!WorldToScreen(m.camera, r.location, io.DisplaySize.x, io.DisplaySize.y, s)) continue;
        const float dx = r.location.X - m.camera.location.X, dy = r.location.Y - m.camera.location.Y,
                    dz = r.location.Z - m.camera.location.Z;
        const float dist = sqrtf(dx * dx + dy * dy + dz * dz);
        ImU32 col = r.ageMs > 1000 ? IM_COL32(160, 160, 160, 200) : IM_COL32(80, 220, 255, 230);
        uint32_t teamCol = 0;
        if (r.ageMs <= 1000 && PvpModesTagColor(r.id, &teamCol)) col = teamCol;  // TDM team colour
        const float hs = g_hudScale;
        dl->AddCircle(s, 10.f * hs, col, 16, 2.5f * hs);
        char label[96];
        snprintf(label, sizeof(label), "%s  %.0f uu", r.name.c_str(), dist);
        ImVec2 ts = ImGui::CalcTextSize(label);
        const float up = 18.f * hs + ts.y;
        dl->AddText(ImVec2(s.x - ts.x * 0.5f + hs, s.y - up + hs), IM_COL32(0, 0, 0, 200), label);
        dl->AddText(ImVec2(s.x - ts.x * 0.5f, s.y - up), col, label);
    }

    DrawMenu();
    DrawSessionBanner();
    for (OverlayDrawFn fn : g_drawCallbacks) fn(g_visible);
    if (!g_visible) return;
    ImGui::SetNextWindowPos(ImVec2(10.f * g_hudScale, 140.f * g_hudScale), ImGuiCond_Once);
    ImGui::SetNextWindowBgAlpha(0.75f);
    ImGui::Begin("BioShock Co-op", nullptr,
                 ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
    ImGui::Text("You: %s  (id %u)", ns.name.c_str(), ns.localId);
    ImGui::Text("Net: %s - %s", ns.mode.c_str(), ns.state.c_str());
    if (ns.mode == "join") ImGui::Text("Ping: %u ms", ns.pingMs);
    ImGui::Text("Peers: %u   pkts in/out: %llu / %llu", ns.peers, ns.packetsIn, ns.packetsOut);
    ImGui::Separator();
    ImGui::Text("Map: %s", m.map.empty() ? "(none)" : m.map.c_str());
    if (m.local.pawn)
        ImGui::Text("Pos: %.0f  %.0f  %.0f   phys %u", m.local.location.X, m.local.location.Y, m.local.location.Z,
                    m.local.physics);
    ImGui::Separator();
    if (remotes.empty()) ImGui::TextDisabled("No other players");
    for (auto& r : remotes) {
        ImGui::Text("[%u] %s", r.id, r.name.c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("%s  (%.0f, %.0f, %.0f)  %ums ago", r.map.c_str(), r.location.X, r.location.Y,
                            r.location.Z, r.ageMs);
    }
    ImGui::Separator();
    ImGui::TextDisabled("Insert: toggle panel   F10: multiplayer menu");
    ImGui::End();
}

// 2026-12-23 (user: test windows stay in the background, never focused): "!shot <path>" copies the back buffer (with
// the overlay) in Present and writes a 32-bit BMP. No foreground window or screen capture needed.
std::mutex g_shotMu;
std::wstring g_shotPath;
void CaptureBackBuffer(IDXGISwapChain* swap, const std::wstring& path) {
    ID3D11Texture2D* back = nullptr;
    if (FAILED(swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back)))) return;
    D3D11_TEXTURE2D_DESC d{};
    back->GetDesc(&d);
    D3D11_TEXTURE2D_DESC sd = d;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    ID3D11Texture2D* st = nullptr;
    bool ok = false;
    if (d.SampleDesc.Count == 1 && SUCCEEDED(g_device->CreateTexture2D(&sd, nullptr, &st))) {
        g_context->CopyResource(st, back);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(g_context->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
            const bool rgba = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            const bool bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
            if (rgba || bgra) {
                std::vector<uint8_t> px(static_cast<size_t>(d.Width) * d.Height * 4);
                for (UINT y = 0; y < d.Height; ++y) {
                    const uint8_t* src = static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch;
                    uint8_t* dst = px.data() + static_cast<size_t>(y) * d.Width * 4;
                    for (UINT x = 0; x < d.Width; ++x) {
                        dst[x * 4 + 0] = rgba ? src[x * 4 + 2] : src[x * 4 + 0];
                        dst[x * 4 + 1] = src[x * 4 + 1];
                        dst[x * 4 + 2] = rgba ? src[x * 4 + 0] : src[x * 4 + 2];
                        dst[x * 4 + 3] = 255;
                    }
                }
                BITMAPFILEHEADER fh{};
                BITMAPINFOHEADER ih{};
                ih.biSize = sizeof(ih);
                ih.biWidth = static_cast<LONG>(d.Width);
                ih.biHeight = -static_cast<LONG>(d.Height);
                ih.biPlanes = 1;
                ih.biBitCount = 32;
                ih.biCompression = BI_RGB;
                fh.bfType = 0x4D42;
                fh.bfOffBits = sizeof(fh) + sizeof(ih);
                fh.bfSize = fh.bfOffBits + static_cast<DWORD>(px.size());
                HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (f != INVALID_HANDLE_VALUE) {
                    DWORD w = 0;
                    ok = WriteFile(f, &fh, sizeof(fh), &w, nullptr) && WriteFile(f, &ih, sizeof(ih), &w, nullptr) &&
                         WriteFile(f, px.data(), static_cast<DWORD>(px.size()), &w, nullptr);
                    CloseHandle(f);
                }
            }
            g_context->Unmap(st, 0);
        }
        st->Release();
    }
    back->Release();
    Log("overlay: shot %ux%u format %d -> %ls: %s", d.Width, d.Height, static_cast<int>(d.Format), path.c_str(), ok ? "written" : "FAILED");
}
void ServeShotRequest(IDXGISwapChain* swap) {
    std::wstring shot;
    {
        std::lock_guard<std::mutex> l(g_shotMu);
        shot.swap(g_shotPath);
    }
    if (!shot.empty()) CaptureBackBuffer(swap, shot);
}
}  // namespace
void OverlayRequestShot(const std::wstring& path) {
    std::lock_guard<std::mutex> l(g_shotMu);
    g_shotPath = path;
}
namespace {

HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* swap, UINT sync, UINT flags) {
    if (!g_initialized && !g_failed) {
        if (InitImGui(swap)) {
            g_initialized = true;
        } else {
            g_failed = true;
            Log("overlay: init failed; overlay disabled");
        }
    }
    // A removed device (887a0005, driver error 887a0020 under heavy GPU load: 12-26 02:54 and 10:14, then a crash in
    // d3d11.dll+0x1b076f) gets no overlay draw: the mod issues nothing more on it, the game's own Present goes on.
    static bool s_removedLogged = false;
    const HRESULT removed = g_initialized && g_device ? g_device->GetDeviceRemovedReason() : S_OK;
    if (FAILED(removed) && !s_removedLogged) {
        s_removedLogged = true;
        Log("overlay: D3D11 device removed (reason %08lx): overlay drawing stopped", static_cast<unsigned long>(removed));
    }
    if (g_initialized && SUCCEEDED(removed)) {
        __try {
            UpdateHudFonts();
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            FeedMenuMouse();
            ImGui::NewFrame();
            DrawFrame();
            ImGui::Render();
            ID3D11Texture2D* back = nullptr;
            if (SUCCEEDED(swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back)))) {
                ID3D11RenderTargetView* rtv = nullptr;
                if (SUCCEEDED(g_device->CreateRenderTargetView(back, nullptr, &rtv))) {
                    g_context->OMSetRenderTargets(1, &rtv, nullptr);
                    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
                    rtv->Release();
                }
                back->Release();
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            static int reported = 0;
            if (reported++ < 10) Log("overlay: exception %08lx in Present", GetExceptionCode());
        }
        ServeShotRequest(swap);
    }
    return g_origPresent(swap, sync, flags);
}

// Gets IDXGISwapChain::Present from a throwaway device/swapchain on a hidden window.
void* FindPresentAddress() {
    WNDCLASSEXW wc{sizeof(wc), CS_CLASSDC, DefWindowProcW, 0, 0, GetModuleHandleW(nullptr), nullptr, nullptr, nullptr,
                   nullptr, L"CoopDummyDX", nullptr};
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowW(L"CoopDummyDX", L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr,
                              wc.hInstance, nullptr);
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    IDXGISwapChain* swap = nullptr;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    void* present = nullptr;
    if (SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                                D3D11_SDK_VERSION, &sd, &swap, &dev, nullptr, &ctx))) {
        present = (*reinterpret_cast<void***>(swap))[8];
        swap->Release();
        dev->Release();
        ctx->Release();
    }
    DestroyWindow(hwnd);
    UnregisterClassW(L"CoopDummyDX", wc.hInstance);
    return present;
}
}  // namespace

void StartOverlay() {
    InitializeCriticalSection(&g_modelLock);
    if (!Cfg().overlayEnabled) return;
    void* present = FindPresentAddress();
    if (!present) {
        Log("overlay: could not find IDXGISwapChain::Present");
        return;
    }
    MH_STATUS s = MH_Initialize();
    if (s != MH_OK && s != MH_ERROR_ALREADY_INITIALIZED) {
        Log("overlay: MH_Initialize failed (%d)", s);
        return;
    }
    if (MH_CreateHook(present, reinterpret_cast<void*>(&HookPresent), reinterpret_cast<void**>(&g_origPresent)) !=
            MH_OK ||
        MH_EnableHook(present) != MH_OK) {
        Log("overlay: failed to hook Present at %p", present);
        return;
    }
    Log("overlay: Present hooked at %p", present);
}

void AddOverlayDrawCallback(OverlayDrawFn fn) {
    if (fn) g_drawCallbacks.push_back(fn);
}

bool OverlayPanelVisible() { return g_visible; }
void SetOverlayPanelVisible(bool on) { g_visible = on; }

void UpdateOverlayModel() {
    UiModel m;
    m.local = ReadLocalPlayer();
    m.camera = ReadCamera();
    m.cameraValid = m.camera.valid;
    m.map = CurrentMapName();
    EnterCriticalSection(&g_modelLock);
    g_model = m;
    LeaveCriticalSection(&g_modelLock);
}
float HudScale() { return g_hudScale; }
ImFont* HudBigFont() { return g_bigFont ? g_bigFont : ImGui::GetFont(); }
float HudBigSize() { return 96.f * g_hudScale; }
bool HudProject(const float world[3], float& sx, float& sy, float& dist) {
    CameraView cam;
    EnterCriticalSection(&g_modelLock);
    const bool ok = g_model.cameraValid;
    cam = g_model.camera;
    LeaveCriticalSection(&g_modelLock);
    if (!ok) return false;
    const FVector p{world[0], world[1], world[2]};
    ImVec2 s;
    const ImGuiIO& io = ImGui::GetIO();
    if (!WorldToScreen(cam, p, io.DisplaySize.x, io.DisplaySize.y, s)) return false;
    const float dx = p.X - cam.location.X, dy = p.Y - cam.location.Y, dz = p.Z - cam.location.Z;
    dist = sqrtf(dx * dx + dy * dy + dz * dz);
    sx = s.x;
    sy = s.y;
    return true;
}

bool HudCameraSpace(const float world[3], float& right, float& up, float& forward) {
    CameraView cam;
    EnterCriticalSection(&g_modelLock);
    const bool ok = g_model.cameraValid;
    cam = g_model.camera;
    LeaveCriticalSection(&g_modelLock);
    if (!ok) return false;
    constexpr float kU2R = 6.28318530718f / 65536.f;
    int pitchU = cam.rotation.Pitch & 0xFFFF;
    if (pitchU > 32767) pitchU -= 65536;
    const float pitch = pitchU * kU2R, yaw = (cam.rotation.Yaw & 0xFFFF) * kU2R;
    const float cp = cosf(pitch), sp = sinf(pitch), cy = cosf(yaw), sy = sinf(yaw);
    const float d[3] = {world[0] - cam.location.X, world[1] - cam.location.Y, world[2] - cam.location.Z};
    forward = d[0] * cp * cy + d[1] * cp * sy + d[2] * sp;
    right = d[0] * -sy + d[1] * cy;
    up = d[0] * -sp * cy + d[1] * -sp * sy + d[2] * cp;
    return true;
}
}  // namespace coop
