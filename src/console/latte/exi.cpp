#include "console/latte/exi.h"
#include "console/rtc.h"

namespace console {

uint32_t Exi::Read32(uint32_t offset) const {
    switch (offset) {
    case 0x00: return csr_;
    case 0x04: return mar_;
    case 0x08: return len_;
    case 0x0C: return cr_;
    case 0x10: return data_;
    default: return 0;
    }
}

bool Exi::Write32(uint32_t offset, uint32_t val) {
    switch (offset) {
    case 0x00: { // EXI0_CSR
        uint32_t oldCs = (csr_ >> 7) & 7u;
        uint32_t newCs = (val >> 7) & 7u;
        uint32_t clearMask = val & 0x0000080Au;
        csr_ = (val & ~0x0000080Au) | (csr_ & 0x0000080Au & ~clearMask);
        if (rtc_ && (newCs == 0 || newCs != oldCs)) rtc_->Deselect();
        return false;
    }
    case 0x04: mar_ = val; return false;
    case 0x08: len_ = val; return false;
    case 0x10: data_ = val; return false;
    case 0x0C: { // EXI0_CR
        cr_ = val;
        if (val & 1u) { // TSTART
            uint32_t rw = (val >> 2) & 3u; // 0=read, 1=write, 2=rdwr
            if (rtc_ && (csr_ & 0x00000380u) == 0x00000100u) // CS1 = RTC/SRAM
                rtc_->Transfer(rw == 1u || rw == 2u, rw == 0u || rw == 2u, data_);
            else if (rw == 0 || rw == 2)
                data_ = 0xFFFFFFFFu; // no selected device drives the data line
            cr_ &= ~1u; // clear TSTART (complete)
            csr_ |= 0x08u; // set TCINT
            if (csr_ & 0x04u) return true; // EXI IRQ (bit 20)
        }
        return false;
    }
    default: return false;
    }
}

} // namespace console
