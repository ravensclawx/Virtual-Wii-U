// See timer.h.
#include "soc/timer.h"
#include <cstring>

namespace soc {

namespace {
bool IsTimer(uint32_t o) { return o - 0x10u < 0x10u * Timer::kTimers; }
}

void Timer::Reset() {
    prescale_ = 0;
    for (One& t : t_) t = One{};
    nextAny_ = ~0ull;
    usPrescale_ = usBase_ = 0; usStart_ = 0;
    std::memset(kept_, 0, sizeof kept_);
}

void Timer::Restart(One& t) {
    if (t.ctl & 2u) { t.start = now_; t.next = now_ + TickCycles(t) * (uint64_t(t.period) + 1u); }
    else t.next = ~0ull;
    nextAny_ = ~0ull;
    for (const One& o : t_) if (o.next < nextAny_) nextAny_ = o.next;
}

uint32_t Timer::Read(uint32_t o) {
    if (IsTimer(o)) {
        const One& t = t_[(o - 0x10u) >> 4];
        switch (o & 0xFu) {
        case 0x0: return t.ctl;
        case 0x4: return (t.ctl & 2u) ? uint32_t((now_ - t.start) / TickCycles(t)) : 0u;
        case 0x8: return t.period;
        }
        return kept_[o / 4];
    }
    switch (o) {
    case 0x00: return prescale_;
    case 0x04: return usPrescale_;
    case 0x08: return FreeCount();
    default: return kept_[o / 4];
    }
}

void Timer::Write(uint32_t o, uint32_t v) {
    if (IsTimer(o)) {
        One& t = t_[(o - 0x10u) >> 4];
        switch (o & 0xFu) {
        case 0x0: { const bool was = t.ctl & 2u; t.ctl = v; if (!was || !(v & 2u)) Restart(t); break; }
        case 0x8: t.period = v; Restart(t); break;
        default: kept_[o / 4] = v; break;
        }
        return;
    }
    switch (o) {
    case 0x00: prescale_ = v & 0xFFFFu; for (One& t : t_) Restart(t); break;
    case 0x04: usBase_ = FreeCount(); usStart_ = now_; usPrescale_ = v & 0xFFFFu; break;
    case 0x08: usBase_ = v; usStart_ = now_; break;
    default: kept_[o / 4] = v; break;
    }
}

bool Timer::Kept(uint32_t o, uint32_t& word) const {
    if (IsTimer(o) && (o & 0xFu) == 0x0) { word = t_[(o - 0x10u) >> 4].ctl; return true; }
    if (o == 0x00) { word = prescale_; return true; }
    if (!Plain(o, true, 0)) return false;
    word = kept_[o / 4];
    return true;
}

bool Timer::Plain(uint32_t o, bool write, uint32_t) {
    if (IsTimer(o)) {
        switch (o & 0xFu) {
        case 0x0: case 0x8: return false;
        case 0x4: return write;          // the count is read; a write to it is only kept
        }
        return true;
    }
    return !(o == 0x00 || o == 0x04 || o == 0x08);
}

} // namespace soc
