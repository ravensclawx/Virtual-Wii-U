#include "debug/switches.h"
#include "console/latte/gpio.h"
#include "console/seeprom.h"
#include <cstdio>
#include <cstdlib>

namespace console {

uint32_t Gpio::Read32(uint32_t offset) const {
    switch (offset) {
    case 0x1C: return enable_;
    case 0x20: return out_; // LT_GPIO_OUT
    case 0x24: return dir_;
    case 0x28: return in_;  // LT_GPIO_IN
    case 0x2C: return intLevel_;
    case 0x30: return intFlag_;
    case 0x34: return intMask_;
    default: return 0;
    }
}

void Gpio::Write32(uint32_t offset, uint32_t val) {
    switch (offset) {
    case 0x1C: // LT_GPIO_ENABLE
        enable_ = val;
        if (pinsChanged) pinsChanged();
        return;
    case 0x24: // LT_GPIO_DIR
        dir_ = val;
        if (pinsChanged) pinsChanged();
        return;
    case 0x20: { // LT_GPIO_OUT (SEEPROM 93C66 bit-bang: bit10=CS, bit11=SK, bit12=DI, bit13=DO in GPIO_IN)
        uint32_t prev = out_;
        out_ = val;
        if (static const bool t = debug::Value("gpio.trace"); t && ((prev ^ val) & ~0x3c00u)) std::printf("[GPIO] out %08x -> %08x\n", prev, val);
        if (pinsChanged) pinsChanged();
        seeprom_.SetPins((val & (1u << 10)) != 0, (val & (1u << 11)) != 0, (val & (1u << 12)) != 0);
        if (seeprom_.DataOut()) in_ |= (1u << 13);
        else in_ &= ~(1u << 13);
        return;
    }
    case 0x2C: intLevel_ = val; Latch(); break;
    case 0x30: intFlag_ &= ~val; Latch(); break;
    case 0x34: intMask_ = val; break;
    default: return;
    }
    if (static const bool t = debug::Value("gpio.trace"); t) std::printf("[GPIO] +%02x <- %08x (level %08x flag %08x mask %08x in %08x)\n", offset, val, intLevel_, intFlag_, intMask_, in_);
}

} // namespace console
