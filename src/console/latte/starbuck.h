#pragma once
// Starbuck: the ARM926EJ-S core in the Latte that runs IOSU. The shared core model (src/cpu/arm926) in this
// chip's setting: big-endian memory, vectors at 0xFFFF0000, the Latte's interrupt line and timer, and the
// recompiler (src/cpu/arm926/jit.cpp).
#include "cpu/arm926/arm926.h"
#include <atomic>

namespace console {

class Bus;

namespace starbuck_detail {
// The core's view of the Latte's memory and interrupt line.
class BusPort : public cpu::Arm926Bus {
public:
    explicit BusPort(Bus& bus) : board_(bus) {}
    uint8_t* GetPhysPtr(uint32_t addr, uint32_t len) override;
    uint8_t Read8(uint32_t addr) override;
    uint16_t Read16(uint32_t addr) override;
    uint32_t Read32(uint32_t addr) override;
    void Write8(uint32_t addr, uint8_t value) override;
    void Write16(uint32_t addr, uint16_t value) override;
    void Write32(uint32_t addr, uint32_t value) override;
    bool IrqLine() override;
    bool WaitForInterrupt() override;
    void InstructionCacheInvalidated() override;
protected:
    Bus& board_;
};
} // namespace starbuck_detail

class Starbuck final : private starbuck_detail::BusPort, public cpu::Arm926 {
public:
    explicit Starbuck(Bus& bus);

    // One instruction with the interpreter, and the Latte timer's share of it.
    void Step();
    // Runs up to `budget` instructions, with the recompiler where it can. Yields early when an Espresso core
    // has an interrupt pending. STAND-IN (PHILOSOPHY.md rule 6, "Waiting without running"): at the address of
    // the IOSU kernel's idle loop the rest of the budget is not run and time moves to the next alarm.
    uint32_t RunQuantum(uint32_t budget);
    // For the recompiler: ends the time slice when a device write made an interrupt pending.
    void JitAfterIo();

    uint64_t idleSkipped = 0;   // instructions credited to instrCount by the idle-loop skip
    Bus& GetBus() { return board_; }

    // Discovered address of the IOSU kernel idle loop (0 if not yet found / unknown build).
    uint32_t IdlePc() const;
    // True when PC is at the discovered IOSU kernel idle loop in ARM mode.
    bool AtIdleLoop() const;

private:
    void InstructionCacheInvalidated() override;
    mutable std::atomic<uint32_t> idlePc_{0};
    mutable std::atomic<bool> idleScanned_{false};
};

} // namespace console
