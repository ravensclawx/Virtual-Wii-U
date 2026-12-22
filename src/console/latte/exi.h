#pragma once
#include <cstdint>

namespace console {

class Rtc;

// One EXI channel (stride 0x14 from 0x0D006800). Only channel zero connects to the clock on chip
// select 1; nothing is modelled on the other selects. A transfer completes at once.
// Offsets: 0x00 status and chip select, 0x04 DMA address, 0x08 DMA length, 0x0C control, 0x10 data.
class Exi {
public:
    Exi() = default;
    explicit Exi(Rtc& rtc) : rtc_(&rtc) {}
    uint32_t Read32(uint32_t offset) const;
    // Returns true if the bus's interrupt (LT_INTSR_ALLX_ARM_0 bit 20) should be raised.
    bool Write32(uint32_t offset, uint32_t val);

private:
    Rtc* rtc_ = nullptr;
    uint32_t csr_ = 0;
    uint32_t mar_ = 0;
    uint32_t len_ = 0;
    uint32_t cr_ = 0;
    uint32_t data_ = 0;
};

} // namespace console
