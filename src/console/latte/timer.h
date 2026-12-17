#pragma once
#include <cstdint>

namespace console {

// Latte's timer: a free-running 32-bit counter at 1.8984375 MHz and one alarm value. The alarm interrupt
// (LT_INTSR_ALLX_ARM_0 bit 0) is raised when the counter passes the alarm.
// Offsets (from 0x0D800010): 0x0 LT_TIMER, 0x4 LT_ALARM.
class Timer {
public:
    uint32_t Read32(uint32_t offset) const { return offset == 0x0 ? value_ : alarm_; }
    // Returns true if the alarm interrupt should be raised.
    bool Write32(uint32_t offset, uint32_t val) {
        if (offset == 0x0) { value_ = val; return false; }
        alarm_ = val;
        return int32_t(value_ - alarm_) >= 0 && uint32_t(value_ - alarm_) < 0x10000000u;
    }
    // The counter moves on. Returns true if it passed the alarm.
    bool Advance(uint32_t ticks) {
        const uint32_t prev = value_;
        value_ += ticks;
        return int32_t(prev - alarm_) < 0 && int32_t(value_ - alarm_) >= 0;
    }
    uint32_t Value() const { return value_; }
    uint32_t Alarm() const { return alarm_; }

private:
    uint32_t value_ = 0;
    uint32_t alarm_ = 0;
};

} // namespace console
