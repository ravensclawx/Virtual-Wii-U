// The picture of the two screens (a Qt window drawn with Vulkan), and the keyboard, touchscreen and pointer
// input that reaches it. Main thread only, except Present and Visible. The main window (app/gui/main_window.h)
// puts the view in its central area and gives it the keys it sees.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include "app/controls.h"
#include "app/input.h"
#include "gamepad/gamepad.h"

class QWindow;
class QImage;

namespace app {

enum class ViewMode { Both = 0, Tv = 1, GamePad = 2 };

class Window {
public:
    Window();
    ~Window();
    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;

    // Makes the view (not yet shown: the main window embeds it). False without a Vulkan device that can show one.
    bool Init(ViewMode mode);
    void Shutdown();
    QWindow* View() const;

    // A turn of the main thread's loop (every few milliseconds): draws a new picture, and turns the keys held and
    // the pointer into the emulated controllers' state.
    void Tick();
    // Whether the main window has the keyboard (its own window or the view is the focus window).
    void SetFocused(bool focused);
    // A key on the main window, by SDL scancode (app/gui/keys.h). `ctrl`: the program's own modifier is held.
    // Handles F11 / Alt+Enter (full screen), Escape (leaves it), F12 (the console's SYNC button) and the USB
    // keyboard; every other key is held for the controllers until released.
    void Key(int scancode, bool down, bool ctrl, bool alt);
    void ReleaseKeys();

    // Applies updated controller/key bindings and options.
    void SetInputConfig(const InputConfig& cfg);
    const InputConfig& GetInputConfig() const { return controls_.Config(); }

    void SetCaptureActive(bool active);   // the Input window is listening for a key: the controllers get none
    // Files dropped on the view since the last call.
    std::vector<std::string> TakeDroppedFiles();
    // Full screen is the main window's; the view is told so (no margins, no corners) and asks for it with this.
    bool FullScreen() const;
    void SetFullScreen(bool on);                              // asks the main window (the hook)
    void SetFullScreenHook(std::function<void(bool)> hook);
    void FullScreenChanged(bool on);                          // the main window went into or out of full screen
    void SetUsbKeyboard(bool enabled);

    const gamepad::Input& Input() const { return input_; }
    // Edge-triggered hardware buttons; true once per press.
    bool TakeConsoleSync() { const bool p = consoleSync_; consoleSync_ = false; return p; }
    bool TakePadSync() { return controls_.TakePadSync(); }
    bool TakePadTv() { return controls_.TakePadTv(); }
    int TakeVolumeSteps() { return controls_.TakeVolumeSteps(); }

    void SetViewMode(ViewMode mode);     // which screens are shown
    // The on-screen display over the picture: a line of figures (frames a second, speed), and notices (shaders
    // compiled, pipelines built, host::osd::Notify).
    void SetOsd(bool statistics, bool notices);
    ViewMode GetViewMode() const;
    // The height the view needs at `width` to show the screens of `mode` with its margins (both in points).
    static double FitHeight(ViewMode mode, double width);
    // The view's first size, for a window that fits on a screen of `w` x `h` points.
    static void FirstSize(ViewMode mode, double w, double h, int& width, int& height);
    bool Visible() const;                 // any thread

    // Draws now and reads the picture back (the control pipe's uishot). A null image when nothing is shown.
    QImage Grab();

    // From the machine's thread: one frame. A screen is either a texture of the graphics chip's renderer or
    // pixels (RGBA, `width` x `height`); a screen with neither keeps what it showed.
    struct Screen {
        void* texture;                   // a renderer texture, or null
        uint32_t width, height;          // the visible part of the texture, or the size of `pixels`
        const uint8_t* pixels;
        // Hardware display-pipe overlay blend (Latte D*OVL + D*GRPH_ALPHA / D*OVL_ALPHA)
        void* ovlTexture = nullptr;      // a renderer texture for the overlay plane, or null (solid black)
        uint32_t ovlWidth = 0, ovlHeight = 0;
        float grphScale = 1.0f;          // D*GRPH_ALPHA / 255
        float ovlScale = 0.0f;           // D*OVL_ALPHA / 255
        uint32_t alphaControl = 2u;      // D*OVL_ALPHA_CONTROL (mode [1:0], premult [8], inv [16])
        bool ovlEnabled = false;
        bool poweredOff = false; // Host display only.
    };
    void Present(Screen tv, Screen pad);

    struct Impl;
private:
    Impl* impl_;
    Controls controls_;
    gamepad::Input input_{};
    bool held_[512] = {};                // keys held, by SDL scancode
    bool focused_ = false;
    bool consoleSync_ = false;
    bool usbKeyboard_ = false;
};

} // namespace app
