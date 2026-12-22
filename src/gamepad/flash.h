#pragma once
// What the GamePad's serial flash chip (chips/serial_flash.h, on the system chip's SPI bus) holds. It outlives a
// restart of the system chip. It is read from flash.bin.overlay when there is one, else from the dump
// flash.bin, and written to the overlay only.
// ASSUMPTION (PHILOSOPHY.md rule 6): the part, a 32 MiB Macronix (its identity answer is an MX25L256's).
#include <cstdint>
#include <string>
#include <vector>

namespace gamepad {

class FlashImage {
public:
    // Reads the contents from the folder of the GamePad's dumps. False, with a message, when the dump is missing.
    bool Load(const std::string& dir, std::string& error);
    // Writes the contents to the overlay if the firmware has changed them since the last time.
    void Save();

    std::vector<uint8_t> data;
    bool dirty = false;          // programmed or erased since it was last saved

private:
    std::string overlay_;
};

} // namespace gamepad
