// See interrupt_controller.h.
#include "soc/interrupt_controller.h"
#include <cstring>

namespace soc {

namespace {
bool IsLine(uint32_t o) { return o - 0x008u < 4u * InterruptController::kLines; }
bool IsClear(uint32_t o) { return o - 0x220u < 4u * InterruptController::kLines; }
}

void InterruptController::Reset() {
    for (auto& c : lineCtl_) c = 0x4F;
    pending_ = threshold_ = servedPrio_ = prevThreshold_ = 0;
    was_ = 0;
    served = 0;
    std::memset(kept_, 0, sizeof kept_);
}

int InterruptController::Current() const {
    int best = -1;
    for (int n = 0; n < kLines; n++)
        if ((pending_ >> n & 1u) && !(lineCtl_[n] & 0x40u) && Prio(lineCtl_[n]) < threshold_ && (best < 0 || Prio(lineCtl_[n]) < Prio(lineCtl_[best]))) best = n;
    return best;
}

uint32_t InterruptController::Read(uint32_t o) {
    if (IsLine(o)) { const uint32_t n = (o - 0x008u) / 4; return lineCtl_[n] | ((pending_ >> n & 1u) ? 0x100u : 0u); }
    switch (o) {
    case 0x1F0: {
        const int n = Current();
        if (n < 0) return 0x80u;
        pending_ &= ~(1ull << n); prevThreshold_ = threshold_; servedPrio_ = Prio(lineCtl_[n]); threshold_ = servedPrio_; served++;
        return uint32_t(n);
    }
    case 0x1F8: return threshold_;
    case 0x7F8: return servedPrio_;
    case 0x1FC: case 0x7FC: return prevThreshold_;
    default: return kept_[o / 4];
    }
}

void InterruptController::Write(uint32_t o, uint32_t v) {
    if (IsLine(o)) { lineCtl_[(o - 0x008u) / 4] = v & 0xFFu; return; }
    if (IsClear(o)) { if (v & 1u) pending_ &= ~(1ull << ((o - 0x220u) / 4)); return; }
    if (o == 0x000) { pending_ &= ~uint64_t(v); return; }
    if (o == 0x004) { pending_ &= ~(uint64_t(v) << 32); return; }
    if (o == 0x1F8) { threshold_ = v & 0xFFu; return; }
    kept_[o / 4] = v;
}

bool InterruptController::Kept(uint32_t o, uint32_t& word) const {
    if (IsLine(o)) { word = lineCtl_[(o - 0x008u) / 4]; return true; }
    if (IsClear(o) || o == 0x1F8 || o == 0x000 || o == 0x004) return false;
    word = kept_[o / 4];
    return true;
}

bool InterruptController::Plain(uint32_t o, bool write, uint32_t) {
    if (IsLine(o) || o == 0x1F8) return false;
    return write ? !(IsClear(o) || o == 0x000 || o == 0x004) : (o != 0x1F0 && o != 0x1FC && o != 0x7F8 && o != 0x7FC);
}

} // namespace soc
