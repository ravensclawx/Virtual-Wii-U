// The console's board: the dumps loaded into the chips, the chips wired to each other, power-on and power-off.
// The processors on it are run by console/scheduler.h. The program that hosts the board (the application)
// is known here only as a Host.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace espresso { class EspressoCore; }

namespace console {

class Bus;
class Starbuck;
class Console;

enum class GamepadMode { BuiltIn = 0, External = 1, None = 2, UsbWifi = 3 };
enum class BluetoothMode { BuiltIn = 0, UsbPassthrough = 1 };

struct Config {
    std::string root;                 // the folder that holds system/console and system/gamepad
    GamepadMode gamepad = GamepadMode::BuiltIn;
    std::string airAddress = "127.0.0.1";   // External: where the access point's end of the air listens (UDP)
    int airPort = 50320;
    uint32_t usbWifiLocation = 0;     // UsbWifi: USB location id (0 = auto-pick first supported adapter)
    BluetoothMode bluetooth = BluetoothMode::BuiltIn;
    uint32_t usbBtVidPid = 0;         // UsbPassthrough: (vid << 16) | pid (0 = auto-pick first openable BT adapter)
    double padOnAfter = 2.0;          // BuiltIn: the GamePad is switched on this many seconds after the console
    bool tvSurround = false;          // the television says (EDID) that it takes six-channel sound
    bool customNetwork = false;       // redirect online services to local Virtual Nintendo Network (127.0.0.1)
    bool startInStandby = false;      // begin in stand-by (red POWER lamp) until woken by POWER, GamePad, or controller
};

// What the board asks of the program around it. Every call comes on the console's thread.
class Host {
public:
    virtual ~Host() = default;
    virtual void StorageOpenFailed(const char* image) = 0;
    virtual void MissingBootKey(const char* file) = 0;

    // The console's power has come on: the board is wired and about to run; it stays valid until PowerOff. True:
    // the host has a loudspeaker for the television's sound and takes it through TvSound. A console that goes
    // to stand-by and is woken comes through here again, with a new board.
    virtual bool PowerOn(Console& board) = 0;
    // The television's sound: interleaved big-endian 16-bit samples, as the audio interface sends them: two
    // channels or six, in the order given in console/latte/dsp_interface.h (right before left).
    virtual void TvSound(const uint8_t* data, size_t bytes, int channels) = 0;
    // The console's power has gone (stand-by, or the run is over): the board is no longer there. In stand-by
    // Service and ShowScreens are still called; the GamePad stays as it is.
    virtual void PowerOff() = 0;

    virtual bool StopAsked() = 0;         // stop and save
    virtual bool Paused() = 0;
    virtual bool TakeSyncPress() = 0;     // one press of the console's red SYNC button, if one is waiting
    virtual bool TakeEjectPress() = 0;    // the same for its EJECT button
    virtual bool TakePowerPress() = 0;    // one press of the console's POWER button, if one is waiting
    virtual bool TakeDumpRequest() = 0;   // a state dump is wanted (host/statedump.h)
    // Every few milliseconds of host time, also while paused: whatever else the host has to do. `tb` is the
    // console's time in Espresso timebase ticks. True: stop.
    virtual bool Service(uint64_t tb) = 0;
    virtual bool HasScreens() = 0;        // false: no picture is shown
    virtual void ShowScreens() = 0;       // one frame of both screens
};

// The board as the scheduler and the host see it.
class Console {
public:
    Console(const Config& cfg, Bus& bus, Starbuck& starbuck, espresso::EspressoCore* const* espresso)
        : config(cfg), bus(bus), starbuck(starbuck), espresso(espresso) {}

    const Config& config;
    Bus& bus;
    Starbuck& starbuck;
    espresso::EspressoCore* const* espresso;   // the three cores
    std::atomic<uint64_t> sharedTb{0};         // shared Espresso 62.15625 MHz timebase across all 3 cores

    // Espresso resets its counters on a warm boot. Host pacing, input and performance counters need a
    // continuous clock across those resets.
    uint64_t ElapsedTb() const;
    uint64_t ElapsedSteps() const;

    bool GamepadOn() const { return padOn_; }   // the built-in GamePad was started
    bool prepareControllers = false;  // host provisioning requested during pairing
    void PressSync();                           // the console's red SYNC button
    void PressEject();                          // the console's EJECT button, while it runs
    void PressPower();                          // the console's POWER button, while it runs
    // The picture a display controller puts out, copied out of guest memory at its own size (RGBA). False
    // when the controller is off.
    bool ReadTvPicture(std::vector<uint8_t>& rgba, uint32_t& w, uint32_t& h);
    bool ReadGamepadPicture(std::vector<uint8_t>& rgba, uint32_t& w, uint32_t& h);
    // The GamePad picture for the GamePad host chip's video input (only asked for while its encoder runs).
    void FeedDrhPicture();

private:
    friend struct PowerCycle;
    uint64_t priorTb_ = 0, priorSteps_ = 0;
    bool padOn_ = false;
    std::vector<uint8_t> drhPicture_;
};

// Powers the console on and runs it until it halts or the host asks to stop. When the system software switches
// the console off (console/rtc.h) it stays in stand-by, the GamePad going on by itself, until something wakes it:
// the POWER button, the power controller's timer, or the GamePad's wake packet. Call on a thread with a large
// stack (the translators recurse). Returns the exit status.
int Run(const Config& cfg, Host& host);

}
