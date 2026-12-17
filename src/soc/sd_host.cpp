// See sd_host.h.
#include "soc/sd_host.h"
#include <cstdio>
#include <cstring>

namespace soc {

void SdHost::Reset() {
    std::memset(hc_, 0, sizeof hc_);
    W32(0x40, caps_); W32(0x48, 0x00000040u); W16(0xFE, 0x8901u);
    buf_.clear(); pos_ = 0; block_ = 0; active_ = reading_ = false;
    fn_ = addr_ = 0; incr_ = false;
}

void SdHost::Advance(uint32_t bytes) {
    const size_t before = pos_ / block_;
    pos_ += bytes;
    if (pos_ >= buf_.size()) {
        if (!reading_) card_.Write(fn_, addr_, incr_, buf_.data(), uint32_t(buf_.size()));
        active_ = false;
        Set(0x0002u);                                   // transfer complete
        return;
    }
    if (pos_ / block_ != before) Set(reading_ ? 0x0020u : 0x0010u);   // the next block may be read / written
}

uint32_t SdHost::Read(uint32_t o, int size) {
    o &= 0xFFu;
    if ((o & ~3u) == 0x20) {                            // the data port
        uint32_t v = 0;
        if (active_ && reading_) {
            for (int i = 0; i < size && pos_ + size_t(i) < buf_.size(); i++) v |= uint32_t(buf_[pos_ + size_t(i)]) << (8 * i);
            Advance(uint32_t(size));
        }
        return v;
    }
    if ((o & ~3u) == 0x24) W32(0x24, 0x01FF0000u | (active_ ? (reading_ ? 0x0A02u : 0x0502u) : 0u));   // card present and stable, lines high
    if ((o & ~3u) == 0x2C) {
        if (hc_[0x2C] & 1u) hc_[0x2C] |= 2u;            // the internal clock is stable at once
        hc_[0x2F] = 0;                                  // resets are done at once
    }
    if ((o & ~3u) == 0x30) { const uint16_t s = Status(); hc_[0x30] = uint8_t(s); hc_[0x31] = uint8_t(s >> 8); }
    return size == 4 ? R32(o & ~3u) : size == 2 ? R16(o & ~1u) : hc_[o];
}

void SdHost::Command() {
    const uint32_t cmd = R16(0x0E), idx = (cmd >> 8) & 0x3Fu, arg = R32(0x08);
    uint32_t resp = 0;
    std::memset(&hc_[0x10], 0, 16);
    switch (idx) {
    case 0: break;                                      // go idle
    case 3: resp = 0x00010000u; break;                  // the card's address: 1
    case 5: resp = 0xA0FF8000u; break;                  // ready, two I/O functions, 3.3 V
    case 7: resp = 0x00001E00u; break;                  // selected
    case 52: {                                          // one register
        const bool wr = arg >> 31, raw = (arg >> 27) & 1u; const uint32_t fn = (arg >> 28) & 7u, addr = (arg >> 9) & 0x1FFFFu;
        uint8_t v = card_.Direct(wr, fn, addr, uint8_t(arg));
        if (wr && !raw) v = uint8_t(arg);
        resp = 0x1000u | v;
        break;
    }
    case 53: {                                          // a block of bytes
        const bool wr = arg >> 31, blocks = (arg >> 27) & 1u; const uint32_t cnt = (arg & 0x1FFu) ? (arg & 0x1FFu) : 512u;
        const uint32_t bsz = R16(0x04) & 0xFFFu, n = blocks ? cnt * bsz : cnt;
        fn_ = (arg >> 28) & 7u; addr_ = (arg >> 9) & 0x1FFFFu; incr_ = (arg >> 26) & 1u;
        resp = 0x1000u;
        if (!n) break;
        buf_.assign(n, 0); pos_ = 0; block_ = blocks ? bsz : n; reading_ = !wr; active_ = true;
        if (!wr) card_.Read(fn_, addr_, incr_, buf_.data(), n);
        if (R16(0x0C) & 1u) {                           // by DMA: straight between memory and the card
            uint8_t* p = mem_.Pointer(R32(0x00), n);
            if (!p) std::printf("[%s] SD host: %u bytes at %08x is not RAM\n", tag_, n, R32(0x00));
            else if (wr) std::memcpy(buf_.data(), p, n);
            else std::memcpy(p, buf_.data(), n);
            W32(0x10, resp);
            Set(0x0001u);
            Advance(n);
            return;
        }
        break;
    }
    default:
        W16(0x32, R16(0x32) | 0x0001u);                 // nothing answers: command timeout
        std::printf("[%s] SD host: command %u not answered\n", tag_, idx);
        return;
    }
    W32(0x10, resp);
    Set(0x0001u);                                       // command complete
    if (active_) Set(reading_ ? 0x0020u : 0x0010u);     // the first block may be read / written
}

void SdHost::Write(uint32_t o, uint32_t val, int size) {
    o &= 0xFFu;
    if ((o & ~3u) == 0x20) {                            // the data port
        if (active_ && !reading_) {
            for (int i = 0; i < size && pos_ + size_t(i) < buf_.size(); i++) buf_[pos_ + size_t(i)] = uint8_t(val >> (8 * i));
            Advance(uint32_t(size));
        }
        return;
    }
    if ((o & ~3u) == 0x30) {                            // write 1 to clear; the card's interrupt is cleared at the card
        for (int i = 0; i < size; i++) {
            const uint32_t at = o + uint32_t(i); uint8_t clear = uint8_t(val >> (8 * i));
            if (at == 0x31) clear &= 0xFEu;
            if (at < 0x34) hc_[at] &= uint8_t(~clear);
        }
        return;
    }
    for (int i = 0; i < size; i++) hc_[o + uint32_t(i)] = uint8_t(val >> (8 * i));
    if (o <= 0x2F && o + uint32_t(size) > 0x2F) {       // software reset
        const uint8_t r = hc_[0x2F];
        if (r & 1u) Reset();
        if (r & 6u) active_ = false;
        hc_[0x2F] = 0;
    }
    if (o <= 0x0F && o + uint32_t(size) > 0x0F) Command();
}

} // namespace soc
