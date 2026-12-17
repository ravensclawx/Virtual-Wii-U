#include "console/nand_flash.h"
#include <cstring>

namespace console {

void NandFlash::EraseBlock(uint32_t page) {
    uint32_t basePage = page & ~(kPagesPerBlock - 1);
    uint8_t erased[kPageBytes];
    std::memset(erased, 0xFF, sizeof(erased));
    for (uint32_t p = 0; p < kPagesPerBlock; p++) contents_.WritePage(basePage + p, erased);
}

} // namespace console
