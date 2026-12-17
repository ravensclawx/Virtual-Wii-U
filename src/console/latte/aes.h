#pragma once
#include <array>
#include <cstdint>

namespace console {

class Bus;

// Latte's AES-128-CBC engine (0x0D020000..0x0D020010, mirrored at 0x0D820000): it reads from memory, encrypts
// or decrypts, and writes back to memory. The cipher itself is done with the host's library.
// Offsets: 0x00 control, 0x04 source, 0x08 destination, 0x0C key (shifted in a word at a time), 0x10 IV (same).
class Aes {
public:
    explicit Aes(Bus& bus) : bus_(bus) {}
    uint32_t Read32(uint32_t offset) const;
    // Returns true if the engine's interrupt (LT_INTSR_ALLX_ARM_0 bit 2) should be raised.
    bool Write32(uint32_t offset, uint32_t val);

private:
    Bus& bus_;
    uint32_t ctrl_ = 0;
    uint32_t src_ = 0;
    uint32_t dst_ = 0;
    std::array<uint8_t, 16> key_{};
    std::array<uint8_t, 16> iv_{};
    std::array<uint8_t, 16> chainIv_{};
};

} // namespace console
