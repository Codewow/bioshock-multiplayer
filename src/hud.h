#pragma once
// HUD scale shared by every in-game overlay (overlay.cpp owns the ImGui fonts).
//
// HudScale() = window height / 1080, clamped to 0.75..3, times coop.ini [Overlay] UiScale (default 1).
// The ImGui font is 15 px x HudScale() (style.FontScaleMain; ImGui 1.92+ rasterizes glyphs at any size,
// so text is crisp at every resolution) and the style sizes are scaled too: every ImGui window,
// CalcTextSize and AddText already comes out at the right size. Fixed pixel offsets (margins, window
// positions, circle radii) must be multiplied by HudScale() by the caller. Render thread only.
struct ImFont;

namespace coop {
float HudScale();
// Font and pixel size for big countdown numbers and banners (any size is crisp).
ImFont* HudBigFont();
float HudBigSize();
// Projects a world point with the current camera: screen pixels and distance from the camera.
// False when there is no camera yet or the point is behind it.
bool HudProject(const float world[3], float& sx, float& sy, float& dist);
// A world point in camera space: right, up and forward components (uu), also when it is behind the
// camera (edge-of-screen arrows). False when there is no camera yet.
bool HudCameraSpace(const float world[3], float& right, float& up, float& forward);
}  // namespace coop
