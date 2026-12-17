// See dma.h.
#include "soc/dma.h"
#include <cstdio>
#include <cstring>

namespace soc {

void Dma::Reset() {
    std::memset(kept_, 0, sizeof kept_);
    for (auto& d : due_) d = 0;
    nextDue_ = ~0ull;
    waiting_ = 0;
}

// The channels that wait for bytes from their device take what it has by now.
void Dma::Receive() {
    for (int ch = 0; ch < kChannels; ch++) {
        if (!(waiting_ & (1u << ch))) continue;
        const uint32_t o = 0x40u + 0x20u * uint32_t(ch);
        const uint32_t left = (kept_[(o + 0x10u) / 4] & 0xFFFFFu) + 1u, ctl = kept_[(o + 4u) / 4];
        DmaDevice* d = dev_[(ctl >> 1) & 7u];
        uint8_t* p = d ? mem_.Pointer(kept_[(o + 0x14u) / 4], left) : nullptr;
        const uint32_t got = p ? d->ToMemory(p, left) : 0;
        if (!got) continue;
        kept_[(o + 0x14u) / 4] += got;
        if (got < left) kept_[(o + 0x10u) / 4] = left - got - 1u;
        else { waiting_ &= ~(1u << ch); Done(ch); }
    }
}

void Dma::Done(int ch) {
    kept_[(0x50u + 0x20u * ch) / 4] = 0xFFFFFFFFu;        // the count runs past zero: done = asked - ((count + 1) & 0xFFFFF)
    irq_.Raise(8 + ch);
}

void Dma::Finish() {
    nextDue_ = ~0ull;
    for (int ch = 0; ch < kChannels; ch++) {
        if (due_[ch] && now_ >= due_[ch]) { due_[ch] = 0; Done(ch); }
        if (due_[ch] && due_[ch] < nextDue_) nextDue_ = due_[ch];
    }
}

void Dma::Write(uint32_t o, uint32_t w) {
    kept_[o / 4] = w;
    if (IsChannelStart(o) && (w & 2u) && !(w & 1u)) {
        // Stop (see dma.h). A channel that was sending shows what its device had not sent yet, by the time gone.
        const int ch = int(o - 0x40u) >> 5;
        kept_[o / 4] = w & ~2u;
        const bool sending = due_[ch] != 0, receiving = (waiting_ >> ch) & 1u;
        if (!sending && !receiving) return;
        if (sending) {
            const uint64_t all = due_[ch] - sendStart_[ch], gone = now_ - sendStart_[ch];
            const uint32_t sent = all ? uint32_t(uint64_t(sendLength_[ch]) * (gone < all ? gone : all) / all) : sendLength_[ch];
            kept_[(o + 0x10u) / 4] = sendLength_[ch] - sent - 1u;
            due_[ch] = 0;
        }
        waiting_ &= ~(1u << ch);
        irq_.Raise(8 + ch);
        return;
    }
    if (IsChannelStart(o) && (w & 1u)) {
        const int ch = int(o - 0x40u) >> 5;
        const uint32_t n = (kept_[(o + 0x10u) / 4] & 0xFFFFFu) + 1u, mem = kept_[(o + 0x14u) / 4], ctl = kept_[(o + 4u) / 4];
        DmaDevice* d = dev_[(ctl >> 1) & 7u];
        kept_[o / 4] = w & ~1u;
        uint64_t takes = 0;
        due_[ch] = 0; waiting_ &= ~(1u << ch);
        if (!d) std::printf("[%s] DMA: channel %d, control %x: no model of that device\n", tag_, ch, ctl);
        else if (uint8_t* p = mem_.Pointer(mem, n)) {
            if (ctl & 1u) { d->FromMemory(p, n); takes = d->Takes(n); }
            else if (const uint32_t got = d->ToMemory(p, n); got < n) {
                // The device has no more for now: the channel waits (Receive).
                kept_[(o + 0x14u) / 4] = mem + got;
                kept_[(o + 0x10u) / 4] = (kept_[(o + 0x10u) / 4] & ~0xFFFFFu) | (n - got - 1u);
                waiting_ |= 1u << ch;
                return;
            }
        } else std::printf("[%s] DMA: %u bytes at %08x is not RAM\n", tag_, n, mem);
        if (takes) { due_[ch] = now_ + takes; sendStart_[ch] = now_; sendLength_[ch] = n; if (due_[ch] < nextDue_) nextDue_ = due_[ch]; }
        else Done(ch);
        return;
    }
    if (IsCopyStart(o) && (w & 1u)) Copy(o);
}

// The memory-to-memory copy unit at 0x140, in the DRH 0xF0004140 (the DMA driver's channel 2: its tables at 0x56388
// give unit 3, completion flag 0x2f; its interrupt is line 14: raising 13 ran channel 1's handler instead, which fits the
// table at 0x563a8 being lines 8, 9, 13, 14, 12 for units 0..4). The network stack copies a received UDP payload through it
// when the caller's buffer is at or above 0x170000 (0x396f4 -> 0x37138): +0x18 source, +0x1C destination,
// +0x14 length-1, +0 bit 0 starts, then it waits for the interrupt. The handler (0x17cc) reads no status.
// The count reads back run past zero like channel 0's, 24 bits wide here (0xe50). Without the unit the
// first such receive never returned and held the stack's lock: every later send and receive stopped.
// Not modelled: the time a copy takes (the interrupt comes at once).
// The unit at 0x180 (line 12) is not started by the DRH's firmware so far; the GamePad's starts it for every
// row of its screen layer.
// The same unit at 0x100 (0xF0004100) is the driver's channel 1 (unit 2 in those tables, line 13): the sound task
// copies every block of captured sound through it (0x196fe -> 0x123c; the writes at 0x119c-0x123a are the
// same registers, with 0x30 to +4) and waits for its interrupt.
void Dma::Copy(uint32_t a) {
    auto r = [&](uint32_t reg) { return kept_[(a + reg) / 4]; };
    const uint32_t n = (r(0x14u) & 0xFFFFFFu) + 1u, src = r(0x18u), dst = r(0x1Cu);
    // +0x08 the bytes in a row, +0x0C the step from row to row at the source, +0x10 at the destination; with
    // no row length it is one straight copy. The DRH's sound task uses rows to take one channel out of two when
    // the console asks for one-channel sound (rows of 2 bytes, steps 4 and 2, 832 bytes in all).
    // +0x04 bit 10: no source; the destination is filled with the byte at +0x20.
    // ASSUMPTION: the meaning of the three row registers and of the fill is worked out from the values the two
    // firmwares write, not seen in any description of the block.
    uint32_t row = r(0x08u), srcStep = r(0x0Cu), dstStep = r(0x10u);
    if (!row || row >= n) { row = n; srcStep = dstStep = n; }
    const bool fill = r(0x04u) & 0x400u;
    const uint32_t rows = n / row;
    const uint32_t srcSpan = (rows - 1u) * srcStep + row, dstSpan = (rows - 1u) * dstStep + row;
    const uint8_t* from = fill ? nullptr : mem_.Pointer(src, srcSpan); uint8_t* to = mem_.Pointer(dst, dstSpan);
    if (to && fill) for (uint32_t y = 0; y < rows; y++) std::memset(to + size_t(y) * dstStep, int(r(0x20u) & 0xFFu), row);
    else if (from && to) for (uint32_t y = 0; y < rows; y++) std::memmove(to + size_t(y) * dstStep, from + size_t(y) * srcStep, row);
    else std::printf("[%s] copy unit: %u bytes from %08x to %08x is not RAM\n", tag_, n, src, dst);
    kept_[a / 4] &= ~1u;
    kept_[(a + 0x14u) / 4] = 0xFFFFFFFFu;          // (the firmwares take its low 24 bits)
    irq_.Raise(a == 0x100u ? 13 : a == 0x140u ? 14 : 12);
}

} // namespace soc
