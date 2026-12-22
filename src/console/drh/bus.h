#pragma once
// Memory and device bus of the GamePad host chip (DRH): 4 MiB of RAM at address 0 and peripherals from
// 0xE0000000, as the chip's own firmware maps them. The chip is little-endian.
#include "cpu/arm926/arm926.h"
#include <cstdint>
#include <cstring>
#include <memory>

namespace console {

class DrhBus final : public cpu::Arm926Bus {
public:
    static constexpr uint32_t kRamSize = 0x400000u;

    // Peripheral accesses (anything outside RAM). `size` is 1, 2 or 4; values are in guest (little-endian) order.
    struct Io {
        virtual ~Io() = default;
        virtual uint32_t IoRead(uint32_t addr, int size) = 0;
        virtual void IoWrite(uint32_t addr, int size, uint32_t val) = 0;
        virtual void OnIcacheInvalidate() {}
    };
    DrhBus() : ram(new uint8_t[kRamSize]()) {}
    uint8_t* GetPhysPtr(uint32_t paddr, uint32_t size) override { return (paddr < kRamSize && size <= kRamSize - paddr) ? ram.get() + paddr : nullptr; }

    uint8_t  Read8(uint32_t a) override { return a < kRamSize ? ram[a] : uint8_t(io->IoRead(a, 1)); }
    uint16_t Read16(uint32_t a) override { if (a < kRamSize - 1) { uint16_t v; std::memcpy(&v, &ram[a], 2); return v; } return uint16_t(io->IoRead(a, 2)); }
    uint32_t Read32(uint32_t a) override { if (a < kRamSize - 3) { uint32_t v; std::memcpy(&v, &ram[a], 4); return v; } return io->IoRead(a, 4); }
    void Write8(uint32_t a, uint8_t v) override { if (a < kRamSize) ram[a] = v; else io->IoWrite(a, 1, v); }
    void Write16(uint32_t a, uint16_t v) override { if (a < kRamSize - 1) std::memcpy(&ram[a], &v, 2); else io->IoWrite(a, 2, v); }
    void Write32(uint32_t a, uint32_t v) override { if (a < kRamSize - 3) std::memcpy(&ram[a], &v, 4); else io->IoWrite(a, 4, v); }

    std::unique_ptr<uint8_t[]> ram;
    Io* io = nullptr;
    bool irq = false;          // the interrupt controller's line to the core
    bool IrqLine() override { return irq; }
    void InstructionCacheInvalidated() override { if (io) io->OnIcacheInvalidate(); }
};

} // namespace console
