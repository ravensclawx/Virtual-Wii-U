// Metal display and keyboard, touchscreen and pointer input. Main thread only, except Present.
#pragma once
#include <cstdint>
#include <string>
#include "app/input.h"
#include "gamepad/gamepad.h"

namespace app {

enum class ViewMode { Both = 0, Tv = 1, GamePad = 2 };

class Window {
public:
    Window();
    ~Window();
    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;

    bool Init(const std::string& title, ViewMode mode, bool hidden = false);
    void Shutdown();

    // Waits a few milliseconds for events and handles them. False once the person has asked to quit.
    bool PumpEvents();

    // Applies updated controller/key bindings and options.
    void SetInputConfig(const InputConfig& cfg);
    const InputConfig& GetInputConfig() const { return inputCfg_; }

    void SetCaptureActive(bool active);
    void SetUsbKeyboard(bool enabled);

    const gamepad::Input& Input() const { return input_; }
    // Edge-triggered hardware buttons; true once per press.
    bool TakeConsoleSync() { const bool p = consoleSync_; consoleSync_ = false; return p; }
    bool TakePadSync() { const bool p = padSync_; padSync_ = false; return p; }
    bool TakePadTv() { const bool p = padTv_; padTv_ = false; return p; }
    int TakeVolumeSteps() { const int v = volumeSteps_; volumeSteps_ = 0; return v; }

    void SetViewMode(ViewMode mode);     // which screens are shown; the window takes that shape, animated
    void Reshape();                      // fits the window to its screens at once (after the toolbar changes)
    ViewMode GetViewMode() const;
    bool Visible() const;
    void Show(bool visible);
    void* NativeWindow() const;          // NSWindow*

    // From the machine's thread: one frame. A screen is either a texture of the graphics chip's renderer or
    // pixels (RGBA, `width` x `height`); a screen with neither keeps what it showed.
    struct Screen {
        void* texture;                   // id<MTLTexture>, or null
        uint32_t width, height;          // the visible part of the texture, or the size of `pixels`
        const uint8_t* pixels;
        // Hardware display-pipe overlay blend (Latte D*OVL + D*GRPH_ALPHA / D*OVL_ALPHA)
        void* ovlTexture = nullptr;      // id<MTLTexture> for overlay plane, or null (solid black)
        uint32_t ovlWidth = 0, ovlHeight = 0;
        float grphScale = 1.0f;          // D*GRPH_ALPHA / 255
        float ovlScale = 0.0f;           // D*OVL_ALPHA / 255
        uint32_t alphaControl = 2u;      // D*OVL_ALPHA_CONTROL (mode [1:0], premult [8], inv [16])
        bool ovlEnabled = false;
        bool poweredOff = false; // Host display only.
    };
    void Present(Screen tv, Screen pad);

private:
    struct Impl;
    Impl* impl_;
    InputConfig inputCfg_;
    gamepad::Input input_{};
    bool consoleSync_ = false, padSync_ = false, padTv_ = false;
    bool usbKeyboard_ = false;
    bool prevPadSync_ = false, prevPadTv_ = false, prevVolDown_ = false, prevVolUp_ = false;
    uint32_t proButtons_ = 0;
    bool proSticks_ = false;
    uint32_t remoteButtons_ = 0;
    bool remoteStick_ = false, remoteTilted_ = false;
    int volumeSteps_ = 0;
    int shakePhase_ = 0;
};

} // namespace app
