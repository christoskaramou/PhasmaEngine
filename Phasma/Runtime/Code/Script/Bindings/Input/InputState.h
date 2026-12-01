#pragma once

#include <cstdint>

namespace pe::InputState
{
    struct MouseDelta
    {
        int x = 0;
        int y = 0;
    };

    struct TouchState
    {
        float dx = 0.0f; // primary-finger normalized move this frame (fraction of surface)
        float dy = 0.0f;
        float pinch = 0.0f; // two-finger spread change this frame (fraction of surface diagonal)
        int fingers = 0;    // fingers currently down
    };

    void BeginFrame();
    void AddMouseMotion(int xrel, int yrel);
    void AddMouseWheel(int x, int y);
    MouseDelta ConsumeMouseDelta();
    MouseDelta PeekMouseDelta();
    MouseDelta GetMouseWheel();
    void ResetMouseDelta();

    bool SetRelativeMouse(bool enabled);

    // Touch (Android). Fed from SDL_FINGER* events; coordinates are normalized [0,1].
    void OnFingerDown(long long fingerId, float x, float y);
    void OnFingerUp(long long fingerId, float x, float y);
    void OnFingerMotion(long long fingerId, float x, float y, float dx, float dy);
    TouchState ConsumeTouchState();
    int GetTouchFingerCount();
    // The index-th finger down (at most two are tracked): its id and normalized [0,1] position; false past the last.
    bool GetTouch(int index, long long &id, float &x, float &y);
    void SetMouseCapturedByUi(bool captured);
    void SetKeyboardCapturedByUi(bool captured);
    bool IsMouseCapturedByUi();
    bool IsKeyboardCapturedByUi();
    bool IsKeyDown(const char *name);
    bool IsLeftMouseDown();
    // input.get_mouse_position: window pixels, 0, 0 while the runtime UI holds the mouse.
    MouseDelta GetMousePosition();
    // input.vibrate: a haptic pulse of ms milliseconds (12 when ms <= 0); false where there is no vibrator.
    bool Vibrate(int ms);

    // Gamepad (SDL_GameController).
    struct GamepadSnapshot
    {
        bool connected = false;
        uint32_t buttons = 0; // bits 0..13 match phasma::GamepadButton
        float lx = 0.0f, ly = 0.0f;
        float rx = 0.0f, ry = 0.0f;
        float lt = 0.0f, rt = 0.0f;
    };

    void InitGamepads();
    void ShutdownGamepads();
    void OnControllerDeviceAdded(int deviceIndex);
    void OnControllerDeviceRemoved(int instanceId);
    bool GetGamepad(GamepadSnapshot &out);
    bool Rumble(float lowFreq, float highFreq, int ms);
} // namespace pe::InputState
