#pragma once
// The UIC: the Renesas microcontroller that owns the buttons, sticks, sensors, power and battery. It talks to
// the system chip over SPI: commands of one byte, each followed by a reply of fixed length. Its settings memory
// (EEPROM, addresses 0x1000-0x17FF; the firmware's settings are at 0x1100-0x16FF) is read from
// uic_eeprom.bin.overlay when there is one, else from the dump uic_eeprom.bin, and written to the overlay only.
//
// SYNC (on the back) and TV (on the front) are handled by the UIC itself: it restarts the system chip in the
// mode asked for, which the firmware reads back with command 0x05.
//
// The UIC is the one chip of the GamePad that always has power (from the battery): it switches the system chip
// on and off, and keeps a little for it across that (UicKeep).
//
// ASSUMPTIONS about its power states, whose own program (the UMI_ part of the flash) is not run: after "01 03"
// (the firmware has set its Wi-Fi chip to listen for the console's wake packet) the system chip is off and is
// started in mode 14 (the firmware's stand-alone mode, where the Quick Start Menu lives) by POWER with start
// parameter 1, by the Wi-Fi chip's wake line with start parameter 0; after "01 04" (off) POWER starts mode 0.
// The firmware itself leaves mode 14 for mode 0 when it finds nothing to do there. Command 0x18 answers 0.
//
// ASSUMPTIONS (PHILOSOPHY.md rule 6): the version it reports is taken from the flash's contents (the firmware
// reprograms a UIC that reports another); its state at start; the settings memory when no dump exists; a
// battery level set by hand (the GamePad menu; pad.uic.battery). The motion sensors and the touch pressure are raw values set by hand.
#include "gamepad/services.h"
#include "soc/spi_device.h"
#include <cstdint>
#include <memory>
#include <string>

namespace gamepad {

struct UicInput {
    uint16_t buttons = 0;        // A=0x8000 B=0x4000 X=0x2000 Y=0x1000 LEFT=0x0800 RIGHT=0x0400 UP=0x0200 DOWN=0x0100
                                 // ZL=0x0080 ZR=0x0040 L=0x0020 R=0x0010 PLUS=0x0008 MINUS=0x0004 HOME=0x0002 SYNC=0x0001
    uint8_t extra_buttons = 0;   // L3=0x80 R3=0x40 TV=0x20 (report byte 0x50)
    uint8_t power_status = 0;
    uint8_t battery_level = 6;   // 1 (empty: the firmware switches off) .. 6 (full): uic.cpp, BatteryLevel
    uint8_t volume = 0xc0;       // the volume slider (0 = lowest, 0xff = highest)
    uint16_t lx = 0x800, ly = 0x800, rx = 0x800, ry = 0x800;   // 12 bits, 0x800 = centre
    bool touch_down = false;
    uint16_t tx = 0, ty = 0;     // where the finger is on the screen, in its pixels (0..853, 0..479); the panel's
                                 // raw reading is worked out from the stored calibration (uic.cpp, TouchRaw)
    int16_t acc[3] = { 0, 0, 0x1000 };   // accelerometer, raw (at rest, lying flat)
    int32_t gyro[3] = { 0, 0, 0 };       // gyroscope, raw, 24 bits
};

// What the UIC keeps in its own memory while the system chip is off or being restarted.
struct UicKeep {
    // The firmware's start data: command 0x19 stores 255 bytes, 0x1a gives them back (firmware 0x12440, 0x13402).
    // The Quick Start Menu puts the chosen title here before it restarts into mode 0, and the console asks for it.
    uint8_t startData[255] = {};
    // The second start parameter: 0x1b stores 4 bytes, 0x1c gives them back (0x1246a, 0x1345a).
    uint8_t subParam[4] = {};
    bool standby = false;        // "01 03" was the last power command: the Wi-Fi chip is left listening
};

class Uic final : public soc::SpiDevice {
public:
    // The modes the UIC starts the system chip in.
    enum { kModeNormal = 0, kModePairing = 5, kModeTvRemote = 9, kModeStandalone = 14 };

    // `dir`: the folder of the GamePad's dumps. `flash`: the flash chip's contents. `bootMode`: the mode the
    // system chip is being started in. `keep`: what outlives the system chip's power.
    Uic(Services& soc, const std::string& dir, const uint8_t* flash, int bootMode, UicKeep& keep);
    ~Uic() override;

    // The SPI side.
    void Select(bool active) override;
    void Send(uint8_t byte) override;
    uint8_t Receive() override;

    void PressSpecial(int mode) { rebootRequest = mode; }   // SYNC or TV

    UicInput input;              // what the person is doing, set before every slice of the processor's time
    int rebootRequest = -1;      // the mode the system chip is to be restarted in; -1: none
    bool poweredOff = false;     // the UIC has cut the system chip's power (commands 01 03 and 01 04)

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace gamepad
