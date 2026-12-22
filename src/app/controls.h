// The person's controls, turned into the emulated controllers' state: held keys (by SDL scancode, the vocabulary
// of the bindings in settings.ini) and the pointer, from whatever window the front end has, and the host's game
// controllers (SDL3 gamepads, read here: the gamepad subsystem is started by Controls itself if the front end has
// not, and needs no SDL window). Main thread only. The window gives it what it saw each turn of its event loop.
//
// Which emulated controller a host controller drives: the one in use (InputConfig::active) takes the keys and every
// host controller, unless another emulated controller names that host controller as its `device`; an emulated
// controller that names a device is driven by it even when it is not the one in use (so a GamePad and a Pro
// Controller can be played at once by two people). Rumble goes back to the host controllers that drive the
// emulated one; their motion sensors, if they have them, move the GamePad and the Wii Remote.
#pragma once
#include <cstdint>
#include "app/input.h"
#include "gamepad/gamepad.h"

namespace app {

// Where the pointer is, as the window sees it.
struct PointerState {
    bool overTv = false;        // over the TV picture
    bool overPad = false;       // over the GamePad picture
    int x = -1, y = -1;         // within the picture it is over, 0..999 from the top left; -1 when over neither
    bool left = false, right = false;  // buttons held
};

class Controls {
public:
    void SetConfig(const InputConfig& cfg);
    const InputConfig& Config() const { return cfg_; }

    // One turn: `keys` is indexed by SDL scancode (SDL_SCANCODE_COUNT entries), or null when the window is not
    // taking keys (not focused, a menu open, the USB keyboard holding them). Updates the Pro Controller's and
    // the Wii Remote's state; the GamePad's is returned by GamePad() (without touch: the window adds that).
    void Update(const bool* keys, const PointerState& pointer);
    const gamepad::Input& GamePad() const { return pad_; }

    // Edge-triggered GamePad buttons that are not in its input report: true once per press.
    bool TakePadSync() { const bool p = padSync_; padSync_ = false; return p; }
    bool TakePadTv() { const bool p = padTv_; padTv_ = false; return p; }
    int TakeVolumeSteps() { const int v = volumeSteps_; volumeSteps_ = 0; return v; }

    // Host controllers on or off (on at first): off, they drive nothing (for example while the input window
    // waits for a button to bind).
    void SetHostPadsEnabled(bool on) { padsOn_ = on; }
    // The GamePad's motion as last given from a host controller's sensors (GamePad axes, g and radians a second,
    // as gamepad::MotionSensed takes them); false when no host controller with sensors drives the GamePad.
    bool HostMotion(float acc[3], float rate[3]) const;

private:
    InputConfig cfg_;
    gamepad::Input pad_{};
    bool padSync_ = false, padTv_ = false;
    bool prevPadSync_ = false, prevPadTv_ = false, prevVolDown_ = false, prevVolUp_ = false;
    int volumeSteps_ = 0;
    uint32_t proButtons_ = 0;
    bool proSticks_ = false;
    uint32_t remoteButtons_ = 0;
    bool remoteStick_ = false, remoteTilted_ = false;
    int shakePhase_ = 0;
    bool padsOn_ = true;
    bool padMotion_ = false, remoteMotion_ = false;
    float motionAcc_[3] = {0, 0, 0}, motionRate_[3] = {0, 0, 0};
};

} // namespace app
