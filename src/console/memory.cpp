#include "console/memory.h"
#include "console/latte/latte.h"
#include <cstdio>
#include <cstring>

namespace console {

static inline uint16_t be16(const uint8_t* p) {
    return (uint16_t(p[0]) << 8) | uint16_t(p[1]);
}
static inline uint32_t be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
static inline void wbe16(uint8_t* p, uint16_t v) {
    p[0] = uint8_t(v >> 8);
    p[1] = uint8_t(v);
}
static inline void wbe32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v >> 24);
    p[1] = uint8_t(v >> 16);
    p[2] = uint8_t(v >> 8);
    p[3] = uint8_t(v);
}

Bus::Bus()
    : mem1_(MEM1_SIZE, 0),
      mem0_(MEM0_SIZE, 0),
      mem2_(MEM2_SIZE, 0),
      sram0_(SRAM0_SIZE, 0),
      sramEff_(SRAM_EFF_SIZE, 0),
      ppcKernelSram_(2 * 1024 * 1024, 0),
      ppcLockedCache_(1024 * 1024, 0),
      hw_(std::make_unique<Latte>(*this)) {}

Bus::~Bus() = default;

bool Bus::LoadOTP(const std::string& otpPath) {
    return hw_->LoadOTP(otpPath);
}

bool Bus::LoadSEEPROM(const std::string& seepromPath) {
    return hw_->LoadSEEPROM(seepromPath);
}

bool Bus::LoadSLC(const std::string& slcPath) {
    return hw_->LoadSLC(slcPath);
}

bool Bus::LoadSLCCMPT(const std::string& slccmptPath) {
    return hw_->LoadSLCCMPT(slccmptPath);
}

bool Bus::LoadMLC(const std::string& mlcPath) {
    return hw_->LoadMLC(mlcPath);
}

uint8_t* Bus::GetPhysPtr(uint32_t paddr, uint32_t size) {
    if (paddr < MEM1_SIZE && size <= MEM1_SIZE - paddr) {
        // STAND-IN for the compatibility memory controller. C2WBoot stages the upper
        // eight MiB of Wii MEM1 in the last bank of Latte MEM1 before switching buses.
        if (compatWindow_) {
            if (paddr < 0x01000000u && size > 0x01000000u - paddr) return nullptr;
            if (paddr >= 0x01000000u && paddr < 0x01800000u) {
                if (size > 0x01800000u - paddr) return nullptr;
                paddr += 0x00800000u;
            }
        }
        return mem1_.data() + paddr;
    }
    if (paddr >= MEM0_BASE && paddr < MEM0_BASE + MEM0_SIZE && (paddr - MEM0_BASE) + size <= MEM0_SIZE)
        return mem0_.data() + (paddr - MEM0_BASE);
    if (paddr >= MEM2_BASE && paddr < MEM2_BASE + MEM2_SIZE && (paddr - MEM2_BASE) + size <= MEM2_SIZE)
        return mem2_.data() + (paddr - MEM2_BASE);
    if (paddr >= SRAM0_BASE && paddr < SRAM0_BASE + SRAM0_SIZE && (paddr - SRAM0_BASE) + size <= SRAM0_SIZE)
        return sram0_.data() + (paddr - SRAM0_BASE);
    // Wii IOS uses the remaining 32 KiB of Starlet SRAM for data below its high vectors.
    if (compatWindow_ && paddr >= 0xFFFE0000u && paddr < 0xFFFE8000u && size <= 0xFFFE8000u - paddr)
        return sram0_.data() + 0x10000u + (paddr - 0xFFFE0000u);
    if (paddr >= SRAM_HI_BASE && (paddr - SRAM_HI_BASE) + size <= SRAM_HI_SIZE)
        return sram0_.data() + (paddr - SRAM_HI_BASE);
    if (paddr >= SRAM_EFF_BASE && paddr < SRAM_EFF_BASE + SRAM_EFF_SIZE && (paddr - SRAM_EFF_BASE) + size <= SRAM_EFF_SIZE)
        return sramEff_.data() + (paddr - SRAM_EFF_BASE);
    return nullptr;
}

static bool IsMMIO(uint32_t paddr) {
    return (paddr >= 0x0D000000 && paddr < 0x0D400000) ||
           (paddr >= 0x0D800000 && paddr < 0x0D900000) ||
           (paddr >= 0x0C000000 && paddr < 0x0D000000);
}

void Bus::DmaRead(uint32_t addr, uint8_t* dst, uint32_t size) {
    if (!size) return;
    if (const auto* src = GetPhysPtr(addr, size)) {
        std::memcpy(dst, src, size);
        return;
    }
    for (uint32_t i = 0; i < size; ++i) dst[i] = Read8(addr + i);
}

void Bus::DmaWrite(uint32_t addr, const uint8_t* src, uint32_t size) {
    if (!size) return;
    if (auto* dst = GetPhysPtr(addr, size)) {
        std::memcpy(dst, src, size);
        return;
    }
    for (uint32_t i = 0; i < size; ++i) Write8(addr + i, src[i]);
}

uint8_t Bus::Read8(uint32_t paddr) {
    if (IsMMIO(paddr)) {
        uint32_t w = hw_->Read32(paddr & ~3u);
        int shift = 24 - 8 * (paddr & 3u);
        return uint8_t(w >> shift);
    }
    if (uint8_t* p = GetPhysPtr(paddr, 1))
        return *p;
    std::fprintf(stderr, "[BUS] Unmapped Read8 @ 0x%08x\n", paddr);
    return 0;
}

uint16_t Bus::Read16(uint32_t paddr) {
    if (IsMMIO(paddr)) {
        uint32_t w = hw_->Read32(paddr & ~3u);
        if (paddr == 0x0C280006u || paddr == 0x0C005006u) hw_->ConsumeDspMail();
        return (paddr & 2) ? uint16_t(w & 0xFFFF) : uint16_t(w >> 16);
    }
    if (uint8_t* p = GetPhysPtr(paddr & ~1u, 2))
        return be16(p);
    std::fprintf(stderr, "[BUS] Unmapped Read16 @ 0x%08x\n", paddr);
    return 0;
}

uint32_t Bus::Read32(uint32_t paddr) {
    if (IsMMIO(paddr))
        return hw_->Read32(paddr & ~3u);
    if (uint8_t* p = GetPhysPtr(paddr & ~3u, 4))
        return be32(p);
    // 0xD0000000..0xD1FFFFFF is Espresso uncached bus-sync / write-gather dummy read aperture (VA 0xE8000000)
    if (paddr >= 0xD0000000u && paddr < 0xD2000000u)
        return 0;
    std::fprintf(stderr, "[BUS] Unmapped Read32 @ 0x%08x\n", paddr);
    return 0;
}

void Bus::Write8(uint32_t paddr, uint8_t val) {
    if (compatWindow_ && (paddr & ~31u) == 0x0C008000u) {
        hw_->WiiGather(1, val);
        return;
    }
    if (paddr >= 0x0C2A0000u && paddr < 0x0C300000u) {
        hw_->WriteGather((paddr - 0x0C2A0000u) >> 17, 1, val);
        return;
    }
    if (IsMMIO(paddr)) {
        uint32_t a = paddr & ~3u;
        uint32_t w = hw_->Read32(a);
        int shift = 24 - 8 * (paddr & 3u);
        w = (w & ~(0xFFu << shift)) | (uint32_t(val) << shift);
        hw_->Write32(a, w);
        return;
    }
    if (uint8_t* p = GetPhysPtr(paddr, 1)) {
        *p = val;
        return;
    }
    std::fprintf(stderr, "[BUS] Unmapped Write8 @ 0x%08x = 0x%02x\n", paddr, val);
}

void Bus::Write16(uint32_t paddr, uint16_t val) {
    if (compatWindow_ && (paddr & ~31u) == 0x0C008000u) {
        hw_->WiiGather(2, val);
        return;
    }
    // A split write starts ARAM DMA only on the low half of the count.
    if (compatWindow_ && paddr == 0x0C005028u) {
        hw_->SetAramCountHigh(val);
        return;
    }
    if (paddr >= 0x0C2A0000u && paddr < 0x0C300000u) {
        hw_->WriteGather((paddr - 0x0C2A0000u) >> 17, 2, val);
        return;
    }
    if (IsMMIO(paddr)) {
        uint32_t a = paddr & ~3u;
        uint32_t w = hw_->Read32(a);
        if (paddr & 2)
            w = (w & 0xFFFF0000u) | val;
        else
            w = (w & 0x0000FFFFu) | (uint32_t(val) << 16);
        hw_->Write32(a, w);
        return;
    }
    if (uint8_t* p = GetPhysPtr(paddr & ~1u, 2)) {
        wbe16(p, val);
        return;
    }
    std::fprintf(stderr, "[BUS] Unmapped Write16 @ 0x%08x = 0x%04x\n", paddr, val);
}

void Bus::Write32(uint32_t paddr, uint32_t val) {
    if (compatWindow_ && (paddr & ~31u) == 0x0C008000u) {
        hw_->WiiGather(4, val);
        return;
    }
    if (paddr >= 0x0C2A0000u && paddr < 0x0C300000u) {
        hw_->WriteGather((paddr - 0x0C2A0000u) >> 17, 4, val);
        return;
    }
    if (IsMMIO(paddr)) {
        hw_->Write32(paddr & ~3u, val);
        return;
    }
    if (uint8_t* p = GetPhysPtr(paddr & ~3u, 4)) {
        wbe32(p, val);
        return;
    }
    std::fprintf(stderr, "[BUS] Unmapped Write32 @ 0x%08x = 0x%08x\n", paddr, val);
}

uint8_t* Bus::GetPpcKernelSramPtr(uint32_t offset, uint32_t size) {
    if (offset + size <= 0x120000u) return mem0_.data() + offset;
    if (offset + size <= ppcKernelSram_.size()) return ppcKernelSram_.data() + offset;
    return nullptr;
}

// The Wii data BAT maps Broadway's 16 KiB locked cache at 0xE0000000.
// CPU loads, stores and locked-cache DMA must see the same backing bytes.
static uint32_t CacheAlias(uint32_t pa, bool compat) {
    return compat && (pa & 0xFFFFC000u) == 0xE0000000u ?
        0xFFC00000u + (pa & 0x3FFFu) : pa;
}

uint8_t* Bus::GetPpcPhysPtr(uint32_t paddr, uint32_t size) {
    paddr = CacheAlias(paddr, compatWindow_);
    if (paddr >= 0xFFE00000u) {
        uint32_t off = paddr - 0xFFE00000u;
        if (off + size <= 0x120000u) return mem0_.data() + off;
        if (off + size <= ppcKernelSram_.size()) return ppcKernelSram_.data() + off;
        return nullptr;
    }
    if (paddr >= 0xFFC00000u && paddr < 0xFFD00000u && (paddr - 0xFFC00000u) + size <= ppcLockedCache_.size()) {
        return ppcLockedCache_.data() + (paddr - 0xFFC00000u);
    }
    if (IsMMIO(paddr)) return nullptr;
    return GetPhysPtr(paddr, size);
}

uint8_t Bus::PpcRead8(uint32_t paddr) {
    paddr = CacheAlias(paddr, compatWindow_);
    if (paddr >= 0xFFE00000u) {
        uint32_t off = paddr - 0xFFE00000u;
        return (off < 0x120000u) ? mem0_[off] : ppcKernelSram_[off];
    }
    if (paddr >= 0xFFC00000u && paddr < 0xFFD00000u) return ppcLockedCache_[paddr - 0xFFC00000u];
    return Read8(paddr);
}

uint16_t Bus::PpcRead16(uint32_t paddr) {
    paddr = CacheAlias(paddr, compatWindow_);
    if (paddr >= 0xFFE00000u && paddr <= 0xFFFFFFFEu) {
        uint32_t off = paddr - 0xFFE00000u;
        return be16(((off + 2 <= 0x120000u) ? mem0_.data() : ppcKernelSram_.data()) + off);
    }
    if (paddr >= 0xFFC00000u && paddr <= 0xFFCFFFFEu) return be16(ppcLockedCache_.data() + (paddr - 0xFFC00000u));
    if (!IsMMIO(paddr)) {
        if (uint8_t* p = GetPhysPtr(paddr, 2)) return be16(p);
    }
    return Read16(paddr);
}

uint32_t Bus::PpcRead32(uint32_t paddr) {
    paddr = CacheAlias(paddr, compatWindow_);
    if (paddr >= 0xFFE00000u && paddr <= 0xFFFFFFFCu) {
        uint32_t off = paddr - 0xFFE00000u;
        return be32(((off + 4 <= 0x120000u) ? mem0_.data() : ppcKernelSram_.data()) + off);
    }
    if (paddr >= 0xFFC00000u && paddr <= 0xFFCFFFFCu) return be32(ppcLockedCache_.data() + (paddr - 0xFFC00000u));
    if (!IsMMIO(paddr)) {
        if (uint8_t* p = GetPhysPtr(paddr, 4)) return be32(p);
    }
    return Read32(paddr);
}

void Bus::PpcWrite8(uint32_t paddr, uint8_t val) {
    paddr = CacheAlias(paddr, compatWindow_);
    InvalidatePpcReservations(paddr);
    if (paddr >= 0xFFE00000u) {
        uint32_t off = paddr - 0xFFE00000u;
        if (off < 0x120000u) mem0_[off] = val; else ppcKernelSram_[off] = val;
        return;
    }
    if (paddr >= 0xFFC00000u && paddr < 0xFFD00000u) { ppcLockedCache_[paddr - 0xFFC00000u] = val; return; }
    Write8(paddr, val);
}

void Bus::PpcWrite16(uint32_t paddr, uint16_t val) {
    paddr = CacheAlias(paddr, compatWindow_);
    InvalidatePpcReservations(paddr);
    if (paddr >= 0xFFE00000u && paddr <= 0xFFFFFFFEu) {
        uint32_t off = paddr - 0xFFE00000u;
        wbe16(((off + 2 <= 0x120000u) ? mem0_.data() : ppcKernelSram_.data()) + off, val);
        return;
    }
    if (paddr >= 0xFFC00000u && paddr <= 0xFFCFFFFEu) { wbe16(ppcLockedCache_.data() + (paddr - 0xFFC00000u), val); return; }
    if (!IsMMIO(paddr)) {
        if (uint8_t* p = GetPhysPtr(paddr, 2)) { wbe16(p, val); return; }
    }
    Write16(paddr, val);
}

void Bus::PpcWrite32(uint32_t paddr, uint32_t val) {
    paddr = CacheAlias(paddr, compatWindow_);
    InvalidatePpcReservations(paddr);
    if (paddr >= 0xFFE00000u && paddr <= 0xFFFFFFFCu) {
        uint32_t off = paddr - 0xFFE00000u;
        wbe32(((off + 4 <= 0x120000u) ? mem0_.data() : ppcKernelSram_.data()) + off, val);
        return;
    }
    if (paddr >= 0xFFC00000u && paddr <= 0xFFCFFFFCu) { wbe32(ppcLockedCache_.data() + (paddr - 0xFFC00000u), val); return; }
    if (!IsMMIO(paddr)) {
        if (uint8_t* p = GetPhysPtr(paddr, 4)) { wbe32(p, val); return; }
    }
    Write32(paddr, val);
}

} // namespace console
