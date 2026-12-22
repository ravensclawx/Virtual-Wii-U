#pragma once
// The GamePad's system chip (DRC): an ARM926EJ-S core at 108 MHz with 4 MiB of RAM at address 0, a boot ROM
// mapped over the first page until the first soft reset, and its blocks from 0xF0000000 (the SD host at
// 0xE0010000). It runs the GamePad's own boot ROM and the firmware in its flash chip.
//
//   system control      0xF0000000   boot straps, soft reset (which swaps the boot ROM for RAM)
//   timers              0xF0000400   eight timers and the free-running microsecond counter
//   interrupt control   0xF0001200   mask and priority for each line, the line to serve at +0x1F0
//   DMA                 0xF0004000   SPI and the serial ports, and three memory copy units
//   SPI                 0xF0004400   the flash chip, the UIC and the NFC chip, chosen by three GPIO pins
//   serial ports        0xF0004C00   uart.h
//   GPIO and the rest   0xF0005000.. registers that are only kept
//   sound               0xF0005400   sound.h
//   I2C                 0xF0005800   i2c.h
//   video decoder       0xF0008480   video_decoder.h
//   screen              0xF0009400   lcd.h
//   SD host             0xE0010000   wifi.h
//
// The interrupt controller, the timers, the DMA block and the SPI controller are the chip family's, shared with
// the console's GamePad host chip (src/soc).
//
// ASSUMPTIONS (PHILOSOPHY.md rule 6): one instruction a clock period; the microsecond counter runs at 0.9973 of
// its nominal rate (from the firmware's own trim, see soc.cpp).
#include "gamepad/services.h"
#include "soc/spi_device.h"
#include <cstdint>
#include <cstdio>
#include <memory>

namespace gamepad {

class Nfc;
class Lcd;
class Sound;
class Wifi;

class Soc {
public:
    static constexpr uint32_t kRamSize = 0x00400000u;
    static constexpr uint32_t kRomSize = 0x1000u;

    // `bootRom`: the boot ROM's kRomSize bytes (or nullptr when using the Rule-6 flash boot stand-in).
    explicit Soc(const uint8_t* bootRom);
    ~Soc();

    // STAND-IN (PHILOSOPHY.md rule 6): load the LVC_ program blob straight from the active INDX volume
    // in flash into RAM at address 0, unmap the boot ROM, and start at 0.
    bool BootFromFlash(const uint8_t* flash, size_t size);

    // What the chips around the system chip are given of it.
    Services& Bus();
    // The chips on the SPI bus. Before the first Run.
    void Connect(soc::SpiDevice& flash, soc::SpiDevice& uic, Nfc& nfc);

    // Runs the processor and the blocks for `cycles` clock periods.
    void Run(int cycles);

    Lcd& Screen();
    int ScreenLight() const;      // the backlight, 0 to 255 (i2c.h)
    bool ScreenSaving() const;    // Power-Saving Mode is on in the screen driver chip
    bool Rumbling() const;        // the rumble motor's pin is high
    bool SensorBarOn() const;     // the Sensor Bar lights' pin is high
    Sound& Speaker();
    // The microphone: whether the firmware has its input running, and what it hears (48 kHz, one channel).
    // The camera: whether the firmware has it taking pictures, and what it sees (640 x 480, R G B x; null: dark).
    bool CameraOn() const;
    void Camera(const uint8_t* rgbx);
    bool MicrophoneOn() const;
    void Microphone(const int16_t* samples, int count);
    Wifi& Radio();

    // Debug only: one line on what the processor is doing (pad.state), and the end of a pad.pc.sample run.
    void PrintState(FILE* to, double seconds);
    void PrintSamples();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace gamepad
