#pragma once
// The chip family's timer block, the same in the DRH and in the GamePad's system chip (at 0xF0000400 in both;
// the DRH firmware's code for it is at 0x359dc, the GamePad firmware's at 0x5355e and 0x1372a). Offsets are from
// the block's base:
//   0x00 prescaler-1 of the chip's clock (108 MHz), for the eight timers
//   timer n (0-7) at 0x10+0x10n: +0 control (bit 1 run, bits 4-6 divide by 2^(n+1)), +4 count (counts up),
//   +8 period-1. Timer n raises interrupt line n each time its period ends. (The DRH's firmware uses timer 1;
//   the GamePad's uses 0 as a stopwatch and for short waits, and 1 for its tick.)
//   Control bit 0: the GamePad's loader sets it before the period and the run bit; it does not start the count
//   (the firmware stops a timer by clearing bit 1 alone). Its meaning is not known; it is kept.
// The free-running counter of the same block: 0x04 its prescaler-1 (both firmwares write 0x6b to both
// prescalers: one count a microsecond), 0x08 the count, which the firmware reads as its clock and writes to
// set it.
//
// Every other register of the block is only kept.
#include "soc/interrupt_controller.h"
#include <cstdint>

namespace soc {

class Timer {
public:
    static constexpr uint32_t kSize = 0x90u;
    static constexpr int kTimers = 8;

    // `clock`: the chip's clock, in periods since reset. The free-running counter counts `rateNum`/`rateDen` of
    // what its prescaler says (see the GamePad's system chip for why that is not 1 there).
    Timer(const uint64_t& clock, InterruptController& irq, uint32_t rateNum = 1, uint32_t rateDen = 1)
        : now_(clock), irq_(irq), rateNum_(rateNum), rateDen_(rateDen) { Reset(); }
    void Reset();

    // `offset` is word-aligned.
    uint32_t Read(uint32_t offset);
    void Write(uint32_t offset, uint32_t value);
    bool Kept(uint32_t offset, uint32_t& word) const;             // see InterruptController::Kept
    static bool Plain(uint32_t offset, bool write, uint32_t value);

    // Raises the lines for every period that has ended by now.
    void Advance() {
        if (now_ < nextAny_) return;
        nextAny_ = ~0ull;
        for (int i = 0; i < kTimers; i++) {
            One& t = t_[i];
            while (now_ >= t.next) { irq_.Raise(i); t.start = t.next; t.next += TickCycles(t) * (uint64_t(t.period) + 1u); }
            if (t.next < nextAny_) nextAny_ = t.next;
        }
    }
    // The clock value at which the next period ends (~0: never).
    uint64_t NextEvent() const { return nextAny_; }
    // The free-running counter (0x08).
    uint32_t FreeCount() const { return usBase_ + uint32_t((now_ - usStart_) * rateNum_ / ((uint64_t(usPrescale_) + 1u) * rateDen_)); }

private:
    struct One { uint32_t ctl = 0, period = 0; uint64_t start = 0, next = ~0ull; };
    uint64_t TickCycles(const One& t) const { return uint64_t(prescale_ + 1u) << (((t.ctl >> 4) & 7u) + 1u); }
    void Restart(One& t);

    const uint64_t& now_;
    InterruptController& irq_;
    const uint32_t rateNum_, rateDen_;
    uint32_t prescale_ = 0;
    One t_[kTimers];
    uint64_t nextAny_ = ~0ull;
    uint32_t usPrescale_ = 0, usBase_ = 0; uint64_t usStart_ = 0;
    uint32_t kept_[kSize / 4];
};

} // namespace soc
