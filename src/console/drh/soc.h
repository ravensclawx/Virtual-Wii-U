#pragma once
// The GamePad host chip (DRH): the small ARM926 system inside the console that runs Nintendo's own firmware
// (drh_fw.bin), talks to the GamePad over its own Wi-Fi chip and to the console over USB.
//
// Everything here was worked out from that firmware: its code, and what it does when it runs. Each register
// block says at its own place where the knowledge comes from and what is still a guess: the blocks this chip
// shares with the GamePad's chip in src/soc, the flash in flash.h, the Wi-Fi chip in wifi.h, the rest in soc.cpp.
//
// STAND-INS inside this model (rule 6 of PHILOSOPHY.md), all at hardware boundaries:
//   - the serial flash's contents are assembled from the update file (no bootloader, no settings area);
//   - the Wi-Fi chip is answered at its SDIO interface (identity, memory, control messages); the chip's own
//     program, which the firmware uploads, is not run, and in place of a radio it has the air (air/air.h), on which
//     the GamePad's Wi-Fi chip model is the station.
#include <cstdint>
#include <memory>
#include <string>

namespace console {

struct DrhUsbf;
struct DrhVideo;

class DrhSoc {
public:
    DrhSoc();
    ~DrhSoc();

    // Loads the update file (drh_fw.bin) into the flash image and resets the chip. `flashPath` (may be empty) is where
    // the flash chip's contents are kept between runs. False with `err` on failure.
    bool LoadFirmware(const std::string& path, const std::string& flashPath, std::string* err);
    bool Loaded() const;
    // Advances the chip by `cycles` periods of its 108 MHz clock.
    void Run(uint64_t cycles);

    struct Stats { uint64_t cycles = 0, instructions = 0, interrupts = 0, wifiMessages = 0, flashReads = 0; uint32_t pc = 0; bool waiting = false; };
    Stats GetStats() const;
    // The chip's USB device controller, seen from the bus (usb_function.h). Call between Run() calls only.
    DrhUsbf& Usb();
    // The video input and encoder (video.h). VideoFrame hands in one picture of the console's GamePad
    // output (854 x 480, bytes R, G, B, x; null for a blank one): call once per refresh, between Run() calls.
    DrhVideo& Video();
    void VideoFrame(const uint8_t* rgbx, int stride);
    // The audio input: the console's GamePad sound, 48 kHz, 16-bit big-endian, left then right, as the console's
    // audio interface gives it. Call between Run() calls.
    void AudioIn(const uint8_t* be16, int frames);
    uint8_t* Ram(uint32_t addr, uint32_t len);   // the chip's memory, for tools
    void DumpUnknown() const; // registers touched that the model only stores, with counts

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

} // namespace console
