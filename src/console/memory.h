#pragma once
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
#include <memory>

namespace console {

class Latte;

// Wii U Starbuck (ARM926EJ-S) physical memory map:
// - MEM1:  0x00000000 .. 0x01FFFFFF (32 MB)
// - MEM0:  0x08000000 .. 0x082FFFFF (3 MB, IOSU kernel + crypto + MCP + BSP)
// - SRAM:  0x0D400000 .. 0x0D417FFF (96 KB, mirrored at 0xFFFF0000 .. 0xFFFF7FFF / 0x0D400000)
// - MMIO:  0x0D000000 .. 0x0D8FFFFF (Starbuck / Latte hardware registers)
// - MEM2:  0x10000000 .. 0x2FFFFFFF (512 MB mapped for IOSU modules & shared buffers; real console has 2 GB)
class Bus {
public:
    static constexpr uint32_t MEM1_BASE = 0x00000000;
    static constexpr uint32_t MEM1_SIZE = 32 * 1024 * 1024;

    static constexpr uint32_t MEM0_BASE = 0x08000000;
    static constexpr uint32_t MEM0_SIZE = 3 * 1024 * 1024;

    static constexpr uint32_t SRAM0_BASE = 0x0D400000;
    static constexpr uint32_t SRAM0_SIZE = 96 * 1024;

    static constexpr uint32_t SRAM_HI_BASE = 0xFFFF0000;
    static constexpr uint32_t SRAM_HI_SIZE = 64 * 1024;

    static constexpr uint32_t MEM2_BASE = 0x10000000;
    static constexpr uint32_t MEM2_SIZE = 2048u * 1024u * 1024u; // Full retail 2 GiB MEM2: 0x10000000 .. 0x8FFFFFFF

    static constexpr uint32_t SRAM_EFF_BASE = 0xFFF00000;
    static constexpr uint32_t SRAM_EFF_SIZE = 32 * 1024;

    Bus();
    ~Bus();

    bool LoadOTP(const std::string& otpPath);
    bool LoadSEEPROM(const std::string& seepromPath);
    bool LoadSLC(const std::string& slcPath);
    bool LoadSLCCMPT(const std::string& slccmptPath);
    bool LoadMLC(const std::string& mlcPath);

    // Physical big-endian reads/writes (Starbuck BE-32!)
    uint8_t  Read8(uint32_t paddr);
    uint16_t Read16(uint32_t paddr);
    uint32_t Read32(uint32_t paddr);

    void Write8(uint32_t paddr, uint8_t val);
    void Write16(uint32_t paddr, uint16_t val);
    void Write32(uint32_t paddr, uint32_t val);

    // Raw device transfers, with byte bus semantics for non-contiguous ranges.
    void DmaRead(uint32_t addr, uint8_t* dst, uint32_t size);
    void DmaWrite(uint32_t addr, const uint8_t* src, uint32_t size);

    void SetCompatWindow(bool enabled) { compatWindow_ = enabled; }
    bool CompatWindow() const { return compatWindow_; }
    uint8_t* GetPhysPtr(uint32_t paddr, uint32_t size = 1);
    uint8_t* GetPpcPhysPtr(uint32_t paddr, uint32_t size = 1);
    // Espresso-side physical memory access (maps 0xFFE00000..0xFFFFFFFF to Espresso's 2 MiB kernel SRAM!)
    uint8_t  PpcRead8(uint32_t paddr);
    uint16_t PpcRead16(uint32_t paddr);
    uint32_t PpcRead32(uint32_t paddr);
    void     PpcWrite8(uint32_t paddr, uint8_t val);
    void     PpcWrite16(uint32_t paddr, uint16_t val);
    void     PpcWrite32(uint32_t paddr, uint32_t val);
    uint8_t* GetPpcKernelSramPtr(uint32_t offset, uint32_t size = 1);
    Latte& HW() { return *hw_; }

    // Cross-core Espresso lwarx/stwcx. cache-line reservation coherence. The cores may be on
    // separate host threads: the mask is changed with atomic operations only. (Generated code reads
    // the mask word directly to decide whether a store needs to look at the reservations at all.)
    void SetPpcReservation(uint32_t coreId, uint32_t pa) {
        if (coreId < 3) {
            ppcReserveLine_[coreId].store(pa & ~31u, std::memory_order_relaxed);
            ppcReserveMask_.fetch_or(1u << coreId);
        }
    }
    bool ConsumePpcReservation(uint32_t coreId, uint32_t pa) {
        if (coreId >= 3) return false;
        uint32_t bit = 1u << coreId;
        const uint32_t before = ppcReserveMask_.fetch_and(~bit);
        return (before & bit) != 0 && ppcReserveLine_[coreId].load(std::memory_order_relaxed) == (pa & ~31u);
    }
    void ClearPpcReservation(uint32_t coreId) {
        if (coreId < 3) ppcReserveMask_.fetch_and(~(1u << coreId));
    }
    inline void InvalidatePpcReservations(uint32_t pa) {
        const uint32_t mask = ppcReserveMask_.load(std::memory_order_relaxed);
        if (__builtin_expect(mask != 0, 0)) {
            uint32_t line = pa & ~31u;
            for (uint32_t c = 0; c < 3; c++) {
                if ((mask & (1u << c)) && ppcReserveLine_[c].load(std::memory_order_relaxed) == line) {
                    ppcReserveMask_.fetch_and(~(1u << c));
                }
            }
        }
    }

    const uint32_t* PpcReserveMaskPtr() const { return reinterpret_cast<const uint32_t*>(&ppcReserveMask_); }

private:
    std::atomic<uint32_t> ppcReserveLine_[3]{};
    std::atomic<uint32_t> ppcReserveMask_{0};
public:
    // The main memory's contents, which outlast a reset of the console (not a power-off): taken from one
    // power cycle's bus and given to the next.
    struct Ram { std::vector<uint8_t> mem0, mem1, mem2; };
    Ram TakeRam() { return { std::move(mem0_), std::move(mem1_), std::move(mem2_) }; }
    void GiveRam(Ram&& r) { if (r.mem0.size() == mem0_.size() && r.mem1.size() == mem1_.size() && r.mem2.size() == mem2_.size()) { mem0_ = std::move(r.mem0); mem1_ = std::move(r.mem1); mem2_ = std::move(r.mem2); } }
private:
    bool compatWindow_ = false;
    std::vector<uint8_t> mem1_;
    std::vector<uint8_t> mem0_;
    std::vector<uint8_t> mem2_;
    std::vector<uint8_t> sram0_;   // 0x0D400000 (96KB) & 0xFFFF0000 (first 64KB)
    std::vector<uint8_t> sramEff_; // 0xFFF00000 (32KB)
    std::vector<uint8_t> ppcKernelSram_; // 0xFFE00000..0xFFFFFFFF (2MB Espresso kernel RAM)
    std::vector<uint8_t> ppcLockedCache_; // 0xFFC00000..0xFFC3FFFF (256KB Espresso L2 locked cache)
    std::unique_ptr<Latte> hw_;
};

} // namespace console
