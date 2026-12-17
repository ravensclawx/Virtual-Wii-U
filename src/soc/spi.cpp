// See spi.h.
#include "soc/spi.h"
#include <cstring>

namespace soc {

void Spi::Reset() {
    selected_ = false; status_ = toReceive_ = 0;
    std::memset(kept_, 0, sizeof kept_);
}

uint32_t Spi::Read(uint32_t o) {
    switch (o) {
    case 0x08: return status_;
    case 0x0C: return 0x10u | (toReceive_ > 16u ? 16u : toReceive_) << 8;
    case 0x10: { const uint8_t v = dev_.Receive(); if (toReceive_) toReceive_--; return v; }
    default: return kept_[o / 4];
    }
}

void Spi::Write(uint32_t o, uint32_t v) {
    if (o == 0x08) { status_ &= ~v; return; }
    kept_[o / 4] = v;
    switch (o) {
    case 0x04: {
        if (v & 0x40u) toReceive_ = 0;
        const bool take = !(v & 0x200u);
        if (take != selected_) { selected_ = take; dev_.Select(take); }
        break;
    }
    case 0x10: dev_.Send(uint8_t(v)); status_ |= 0x80u; UpdateInterrupt(); break;
    case 0x18: UpdateInterrupt(); break;
    case 0x20: if ((kept_[0x04 / 4] & 2u) && v) { toReceive_ = v; status_ |= 0x40u; UpdateInterrupt(); } break;
    default: break;
    }
}

void Spi::FromMemory(const uint8_t* data, uint32_t length) {
    for (uint32_t i = 0; i < length; i++) dev_.Send(data[i]);
    status_ |= 0x80u; UpdateInterrupt();
}

uint32_t Spi::ToMemory(uint8_t* data, uint32_t length) {
    for (uint32_t i = 0; i < length; i++) data[i] = dev_.Receive();
    toReceive_ = 0;
    status_ |= 0x40u; UpdateInterrupt();
    return length;
}

bool Spi::Kept(uint32_t o, uint32_t& word) const {
    if (o == 0x08 || o == 0x10 || o == 0x20) return false;
    word = kept_[o / 4];
    return true;
}

bool Spi::Plain(uint32_t o, bool write, uint32_t) {
    return write ? (o != 0x04 && o != 0x08 && o != 0x10 && o != 0x18 && o != 0x20) : (o != 0x08 && o != 0x0C && o != 0x10);
}

} // namespace soc
