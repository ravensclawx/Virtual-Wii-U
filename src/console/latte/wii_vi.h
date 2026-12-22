#pragma once
#include "console/memory.h"
#include <algorithm>
#include <array>
#include <cstdint>

namespace console {

// Wii video timing, independent of whether a host display is attached.
// Counters are one-based. Keep fractional pixels across scheduler slices.
class WiiVi {
public:
    uint32_t Read(uint32_t offset) const {
        if (offset != 0x2C) return regs_[offset / 4];
        const uint32_t width = Width();
        if (!width) return 0x00010001;
        return ((pixel_ / width + 1) << 16) | (pixel_ % width + 1);
    }

    void Write(uint32_t offset, uint32_t value) {
        if (offset == 0x2C) return;
        if (!offset && (value & 2)) {
            pixel_ = fraction_ = 0;
            for (unsigned i = 12; i < 16; ++i) regs_[i] = 0;
            value &= ~2u;
        }
        regs_[offset / 4] = value;
    }

    // External framebuffers hold Y0 Cb Y1 Cr pairs. Each field has a
    // base pointer and advances by the programmed stride in 32-byte units.
    bool Picture(Bus& bus, std::vector<uint8_t>& rgba, uint32_t& w, uint32_t& h) const {
        const uint32_t top = regs_[0x1C / 4], bottom = regs_[0x24 / 4];
        const uint32_t shift = (top & 0x10000000u) ? 5 : 0;
        const uint32_t pitch = ((regs_[0x48 / 4] >> 16) & 255) * 32;
        const uint32_t width = ((regs_[0x48 / 4] >> 24) & 127) * 16;
        const uint32_t lines = (regs_[0] >> 20) & 1023;
        if (!(regs_[0] & 1) || !width || !lines || !pitch || !(top & 0xFFFFFF)) return false;
        const bool weave = !(regs_[0] & 4) && (bottom & 0xFFFFFF);
        const uint8_t* fields[2]{};
        for (int i = 0; i < (weave ? 2 : 1); ++i) {
            const uint32_t src = i ? bottom : top;
            const uint32_t addr = ((src & 0xFFFFFFu) << shift) + ((src >> 24) & 15) * 2;
            if (addr & 3) return false;
            fields[i] = bus.GetPhysPtr(addr, (lines - 1) * pitch + width * 2);
            if (!fields[i]) return false;
        }
        w = width;
        h = weave ? 2 * lines : lines;
        rgba.resize(size_t(w) * h * 4);
        auto clamp = [](int v) { return uint8_t(std::clamp((v + 128) >> 8, 0, 255)); };
        for (uint32_t y = 0; y < h; ++y) {
            const auto* in = weave ? fields[y & 1] + (y / 2) * pitch : fields[0] + y * pitch;
            auto* out = rgba.data() + y * w * 4;
            for (uint32_t x = 0; x < w; x += 2, in += 4) {
                const int u = in[1] - 128, v = in[3] - 128;
                for (int k = 0; k < 2; ++k) {
                    const int luma = 298 * (in[2 * k] - 16);
                    *out++ = clamp(luma + 409 * v);
                    *out++ = clamp(luma - 100 * u - 208 * v);
                    *out++ = clamp(luma + 516 * u);
                    *out++ = 255;
                }
            }
        }
        return true;
    }

    bool Irq() const {
        for (unsigned i = 12; i < 16; ++i)
            if ((regs_[i] & 0x90000000u) == 0x90000000u) return true;
        return false;
    }

    uint64_t Refreshes() const { return refreshes_; }

    void Tick(uint32_t ticks) {
        if (!(regs_[0] & 1)) return;
        const uint32_t width = Width();
        const uint32_t halfLines = 6 * ((regs_[0] >> 16) & 15) + 4 * ((regs_[0] >> 20) & 1023)
                                 + Blanking(regs_[3]) + Blanking(regs_[4]);
        const uint32_t frame = halfLines * (width / 2);
        if (!frame) return;
        // 13.5 or 27 MHz divided by the Latte timer's 1.8984375 MHz.
        const uint64_t total = fraction_ + uint64_t(ticks) * ((regs_[0x6C / 4] & 0x10000) ? 128 : 64);
        const uint64_t advance = total / 9;
        fraction_ = total % 9;
        pixel_ %= frame;
        for (unsigned i = 12; i < 16; ++i) {
            const uint32_t v = (regs_[i] >> 16) & 2047, h = regs_[i] & 2047;
            if (!v || !h || h > width) continue;
            const uint32_t target = (v - 1) * width + h - 1;
            if (target >= frame) continue;
            const uint32_t distance = target > pixel_ ? target - pixel_ : frame - pixel_ + target;
            if (advance >= distance) regs_[i] |= 0x80000000u;
        }
        refreshes_ += (pixel_ + advance) / frame;
        pixel_ = (pixel_ + advance) % frame;
    }

private:
    uint32_t Width() const { return 2 * (regs_[1] & 0x3FF); }
    static uint32_t Blanking(uint32_t v) { return ((v >> 16) & 1023) + (v & 1023); }
    std::array<uint32_t, 32> regs_{};
    uint64_t refreshes_ = 0;
    uint32_t pixel_ = 0, fraction_ = 0;
};

} // namespace console
