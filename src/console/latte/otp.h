#pragma once
#include <array>
#include <cstdint>

namespace console {

// Latte's one-time-programmable memory: 8 banks of 32 words, read a word at a time through a command register
// and a data register.
// Offsets (from 0x0D8001EC): 0x0 LT_OTPCMD (bit 31 = read, bits 10..8 = bank, bits 4..0 = word), 0x4 LT_OTPDATA.
class Otp {
public:
    using Contents = std::array<uint8_t, 1024>;
    const Contents& Data() const { return data_; }
    void SetData(const Contents& data) { data_ = data; }

    uint32_t Read32(uint32_t offset) const { return offset == 0x4 ? word_ : 0; }
    void Write32(uint32_t offset, uint32_t val);

private:
    Contents data_{};
    uint32_t word_ = 0;
};

} // namespace console
