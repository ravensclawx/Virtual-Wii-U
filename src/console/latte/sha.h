#pragma once
#include <array>
#include <cstdint>

namespace console {

class Bus;

// Latte's SHA-1 engine (0x0D030000..0x0D030018, mirrored at 0x0D830000): it hashes 64-byte blocks straight from
// memory into its five state words.
// Offsets: 0x00 control, 0x04 source, 0x08..0x18 the state H0..H4.
class Sha {
public:
    explicit Sha(Bus& bus) : bus_(bus) {}
    uint32_t Read32(uint32_t offset) const;
    // Returns true if the engine's interrupt (LT_INTSR_ALLX_ARM_0 bit 3) should be raised.
    bool Write32(uint32_t offset, uint32_t val);

private:
    Bus& bus_;
    uint32_t ctrl_ = 0;
    uint32_t src_ = 0;
    std::array<uint32_t, 5> h_{};
};

} // namespace console
