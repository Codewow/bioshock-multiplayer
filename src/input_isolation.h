#pragma once

namespace coop {
// With multiple instances allowed (and [Testing] BackgroundInput=0), only the foreground copy
// receives keyboard, mouse and gamepad input. Call once from DllMain after LoadConfig.
void InstallInputIsolation();
// Game thread, any time after startup (loads/hooks XInput).
void InstallXInputIsolation();
// Called by the dinput8 proxy with each IDirectInput8 the game creates.
void OnDirectInputCreated(void* directInput8);

// UI input capture (multiplayer menu). While on, the game sees no keyboard/mouse/gamepad input
// through DirectInput, raw input, Get(Async)KeyState or XInput. Any thread.
void SetUiInputCapture(bool on);
bool UiInputCaptured();
// Mouse movement/buttons the game's mouse device produced while captured (DirectInput, or raw
// input if the game never polled a DirectInput mouse). Taking resets the deltas.
struct UiMouseInput {
    long dx = 0, dy = 0, wheel = 0;
    bool buttons[3] = {};
    bool buttonsKnown = false;  // buttons[] reflect real device state
    bool valid = false;         // anything arrived since the last take
};
UiMouseInput TakeUiMouseInput();

// Test aid (2026-12-24, hack UI clicks): "!input stats" logs which DirectInput reads the game makes (state or
// buffered, per device) and how often; "!input inject mouse<0-2>|key <scancodeHex> [polls]" presses that button
// or key at the DirectInput layer for that many reads of the device (works with the window in the background).
void InputDebugCommand(const char* args);
void InjectMouseEdge(int button, bool down);  // test: one DirectInput mouse button edge on the next read
// press and release as one click, the button-up holdMs real milliseconds later (one queued pair)
void InjectMouseClick(int button, unsigned holdMs);
}  // namespace coop
