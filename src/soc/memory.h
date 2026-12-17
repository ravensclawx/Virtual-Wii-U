#pragma once
// The chip's memory as a block that moves data itself sees it (DMA, the SD host, the sound input).
#include <cstdint>

namespace soc {

struct Memory {
    virtual ~Memory() = default;
    // `length` bytes of RAM at `address`; null when not all of it is RAM.
    virtual uint8_t* Pointer(uint32_t address, uint32_t length) = 0;
};

} // namespace soc
