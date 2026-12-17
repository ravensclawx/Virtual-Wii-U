#include "console/latte/otp.h"

namespace console {

void Otp::Write32(uint32_t offset, uint32_t val) {
    if (offset != 0x0) return;
    if (val & 0x80000000u) {
        uint32_t bank = (val >> 8) & 7u;
        uint32_t word = val & 0x1Fu;
        uint32_t idx = ((bank << 5) | word) * 4u;
        if (idx + 4 <= data_.size()) {
            word_ = (uint32_t(data_[idx]) << 24) | (uint32_t(data_[idx+1]) << 16) |
                    (uint32_t(data_[idx+2]) << 8) | uint32_t(data_[idx+3]);
        }
    }
}

} // namespace console
