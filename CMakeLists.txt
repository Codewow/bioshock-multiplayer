cmake_minimum_required(VERSION 3.20)
project(BioShockCoop C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
  message(FATAL_ERROR "BioShockCoop must be built as 32-bit (x86). Use the x86 toolchain (vcvars32).")
endif()

set(TP ${CMAKE_SOURCE_DIR}/third_party)

# --- MinHook (BSD-2) -------------------------------------------------------------
add_library(minhook STATIC
  ${TP}/minhook/src/hook.c
  ${TP}/minhook/src/buffer.c
  ${TP}/minhook/src/trampoline.c
  ${TP}/minhook/src/hde/hde32.c
)
target_include_directories(minhook PUBLIC ${TP}/minhook/include)

# --- Dear ImGui (MIT): core + Win32 + D3D11 backends -----------------------------
add_library(imgui STATIC
  ${TP}/imgui/imgui.cpp
  ${TP}/imgui/imgui_draw.cpp
  ${TP}/imgui/imgui_tables.cpp
  ${TP}/imgui/imgui_widgets.cpp
  ${TP}/imgui/backends/imgui_impl_win32.cpp
  ${TP}/imgui/backends/imgui_impl_dx11.cpp
)
target_include_directories(imgui PUBLIC ${TP}/imgui ${TP}/imgui/backends)
# We never want the overlay to open URLs/programs.
target_compile_definitions(imgui PUBLIC IMGUI_DISABLE_DEFAULT_SHELL_FUNCTIONS UNICODE _UNICODE)

# --- ENet (MIT) ------------------------------------------------------------------
add_library(enet STATIC
  ${TP}/enet/callbacks.c
  ${TP}/enet/compress.c
  ${TP}/enet/host.c
  ${TP}/enet/list.c
  ${TP}/enet/packet.c
  ${TP}/enet/peer.c
  ${TP}/enet/protocol.c
  ${TP}/enet/win32.c
)
target_include_directories(enet PUBLIC ${TP}/enet/include)
target_compile_definitions(enet PRIVATE _WINSOCK_DEPRECATED_NO_WARNINGS _CRT_SECURE_NO_WARNINGS)
target_link_libraries(enet PUBLIC ws2_32 winmm)

# --- The proxy DLL ---------------------------------------------------------------
add_library(dinput8 SHARED
  src/dllmain.cpp
  src/proxy_dinput8.cpp
  src/log.cpp
  src/log_sanitize.cpp
  src/swfpatch.cpp
  src/perf.cpp
  src/config.cpp
  src/iat_hook.cpp
  src/steamstats.cpp
  src/instance.cpp
  src/sigscan.cpp
  src/engine.cpp
  src/net.cpp
  src/wire_policy.cpp
  src/player_cap.cpp
  src/statebatch.cpp
  src/steamnet.cpp
  src/overlay.cpp
  src/session.cpp
  src/world.cpp
  src/scripthook.cpp
  src/profile.cpp
  src/input_isolation.cpp
  src/puppets.cpp
  src/worldsync.cpp
  src/doors.cpp
  src/containers.cpp
  src/ai.cpp
  src/menu.cpp
  src/combat.cpp
  src/gamesync.cpp
  src/pvp.cpp
  src/pvpmodes.cpp
  src/pvpmatch.cpp
  src/prefetch.cpp
  src/arena.cpp
  src/loadout.cpp
  src/server.cpp
  src/frontend.cpp
  src/scaling.cpp
  src/rep.cpp
  src/story.cpp
  src/guestkit.cpp
  src/sisters.cpp
  src/autopilot.cpp
  src/autocombat.cpp
  src/vending.cpp
  src/pullin.cpp
  src/tkprops.cpp
  src/grenades.cpp
  src/serverlist.cpp
  src/serverlist_net.cpp
  src/browser.cpp
  src/dinput8.def
)
target_compile_definitions(dinput8 PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(dinput8 PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(dinput8 PRIVATE minhook imgui enet d3d11 dxgi kernel32 user32 shell32 iphlpapi winhttp)
# Map file: resolves dinput8+RVA addresses from hang traces and crash logs.
target_link_options(dinput8 PRIVATE "/MAP:${CMAKE_BINARY_DIR}/dinput8.map")
set_target_properties(dinput8 PROPERTIES OUTPUT_NAME "dinput8")

# --- Offline tests (not built by default: cmake --build <dir> --target coop_tests) ----------------
add_executable(coop_tests EXCLUDE_FROM_ALL tests/coop_tests.cpp src/log_sanitize.cpp src/wire_policy.cpp src/swfpatch.cpp src/guestkit.cpp src/serverlist.cpp src/player_cap.cpp src/statebatch.cpp)
target_compile_definitions(coop_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(coop_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(coop_tests PRIVATE kernel32 shell32)

# --- Local adversarial test client (not built by default: --target netfuzz). Loopback / LAN test copies only. ----
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tools/netfuzz.cpp")
  add_executable(netfuzz EXCLUDE_FROM_ALL tools/netfuzz.cpp)
  target_compile_definitions(netfuzz PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
  target_link_libraries(netfuzz PRIVATE enet)
endif()

# --- Synthetic test clients (test-only, loopback only; never part of the DLL: cmake --build <dir> --target synthclient)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tools/synthclient/synthclient.cpp")
  add_executable(synthclient EXCLUDE_FROM_ALL tools/synthclient/synthclient.cpp src/statebatch.cpp)
  target_compile_definitions(synthclient PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
  target_compile_options(synthclient PRIVATE /W4 /permissive- /utf-8)
  target_link_libraries(synthclient PRIVATE enet)
endif()
