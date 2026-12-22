#pragma once
#include <cstdint>
#include <functional>

namespace console {

class Seeprom;

// Latte's general-purpose pins.
//
// Starbuck's bank, offsets from 0x0D8000C0: 0x1C LT_GPIO_ENABLE, 0x20 LT_GPIO_OUT, 0x24 LT_GPIO_DIR,
// 0x28 LT_GPIO_IN. What is wired to it here:
//   pins 10..13  the serial EEPROM (console/seeprom.h): chip select, clock, data in, data out
//   pin 28       the GamePad host chip's reset line, low for reset (the chip owner is told through pinsChanged)
//   pin 0        "RTCSysInt" in IOSU's pin table: the clock chip's interrupt line, low when the power
//                controller has an event (console/smc.h). Wii mode selects the active-high power button instead.
// Pin interrupts of this bank, by level: 0x2C LT_GPIO_INTLVL (the level that interrupts), 0x30 LT_GPIO_INTFLAG
// (write one to clear; set again at once while the pin is still at that level), 0x34 LT_GPIO_INTMASK. A flag
// that is set and unmasked holds Latte's interrupt 11. MCP gets both edges of pin 0 out of this by turning the
// level over at each interrupt (0x0501f606).
// The Espresso's bank is modelled only as far as its interrupt: 0x0D000530 status (write one to clear),
// 0x0D000534 mask. The HDMI transmitter's interrupt line is on its pin 4.
class Gpio {
public:
    explicit Gpio(Seeprom& seeprom) : seeprom_(seeprom) {}

    uint32_t Read32(uint32_t offset) const;
    void Write32(uint32_t offset, uint32_t val);

    // Called after a write that can change what the output pins drive (enable, direction, output).
    std::function<void()> pinsChanged;
    // The pin is an enabled output and drives low.
    bool DrivenLow(unsigned pin) const {
        const uint32_t bit = 1u << pin;
        return (enable_ & dir_ & bit) != 0 && !(out_ & bit);
    }

    // An input pin's level, from the device on it. Pins not driven read high (pulled up: ASSUMPTION for pin 0,
    // whose handler acts on low).
    void SetInput(unsigned pin, bool high) { if (high) in_ |= 1u << pin; else in_ &= ~(1u << pin); Latch(); }
    // Latte's interrupt 11 is asked for.
    bool Interrupt() const { return (intFlag_ & intMask_) != 0; }

    // The Espresso's bank: offset 0x0 interrupt status, 0x4 interrupt mask.
    uint32_t ReadPpc32(uint32_t offset) const { return offset == 0x0 ? ppcIntStatus_ : ppcIntMask_; }
    void WritePpc32(uint32_t offset, uint32_t val) {
        if (offset == 0x0) ppcIntStatus_ &= ~val; // write one to clear
        else ppcIntMask_ = val;
    }
    // A device raised its line on these pins of the Espresso's bank. Returns true if the bank's interrupt is
    // enabled for them.
    bool RaisePpcPins(uint32_t pins) {
        ppcIntStatus_ |= pins;
        return (ppcIntMask_ & pins) != 0;
    }

private:
    Seeprom& seeprom_;
    uint32_t enable_ = 0;
    uint32_t dir_ = 0;
    uint32_t out_ = 0;
    uint32_t in_ = 1u;              // (pin 0 high)
    uint32_t intLevel_ = 0, intFlag_ = 0, intMask_ = 0;
    void Latch() { intFlag_ |= ~(in_ ^ intLevel_) & kIntPins; }
    static constexpr uint32_t kIntPins = 1u;      // the pins whose level is modelled as an interrupt source
    uint32_t ppcIntStatus_ = 0;
    uint32_t ppcIntMask_ = 0;
};

} // namespace console
