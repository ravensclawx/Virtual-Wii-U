#pragma once
#include <array>
#include <cstdint>

namespace console {

// The console's serial EEPROM: a 93C66-style part (256 words of 16 bits, Microwire), not part of Latte but wired
// to four of its GPIO pins (latte/gpio.h). The chip sees three input pins and drives one.
// A write changes the contents in memory only; nothing is written back to the dump.
class Seeprom {
public:
    using Contents = std::array<uint8_t, 512>;
    const Contents& Data() const { return data_; }
    void SetData(const Contents& data) { data_ = data; }

    // The input pins as they are now driven: chip select, clock, data in.
    void SetPins(bool cs, bool sk, bool di);
    // The data-out pin.
    bool DataOut() const { return do_; }

private:
    Contents data_{};
    bool sk_ = false;
    bool do_ = false;
    bool reading_ = false;
    bool writing_ = false;
    uint32_t writeAddr_ = 0;
    uint16_t writeWord_ = 0;
    int writeBits_ = 0;
    uint32_t cmdBits_ = 0;
    uint32_t cmdCount_ = 0;
    uint16_t outWord_ = 0;
    int outBit_ = 0;
};

} // namespace console
