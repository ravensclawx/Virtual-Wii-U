#pragma once
// ARM926EJ-S -> x86-64 dynamic recompiler (jit.cpp, emitted with Xbyak).
// Supports both big-endian (Starbuck) and little-endian (DRH, GamePad) cores,
// compiling ARM and Thumb blocks with interpreter fallbacks for unsupported instructions.
#include <cstddef>
#include <cstdint>
#include <memory>

namespace cpu {

class Arm926;

class ArmJit {
public:
    struct State;
    using AfterIoFn = void (*)(Arm926&);

    static std::unique_ptr<ArmJit> Create(bool bigEndian, size_t codeSize, const char* name,
                                          AfterIoFn afterIo = nullptr, uint32_t cacheType = 0x1D112152u);
    ~ArmJit();

    bool Ok() const;
    // Runs up to `budget` guest instructions starting at cpu.r[15]. Always makes progress (>= 1) when not halted/waiting.
    uint32_t Run(Arm926& cpu, uint32_t budget, uint32_t idlePc = 0);
    void FlushAll(const char* why);
    void PrintStats();
    uint64_t CompileNanos() const;
    uint64_t Flushes() const;
    uint64_t Compiled() const;

private:
    explicit ArmJit(std::unique_ptr<State> st);
    std::unique_ptr<State> st_;
};

} // namespace cpu

namespace console {

class Starbuck;

namespace armjit {

// False when jit.arm.off (or jit.off) is set or executable memory could not be mapped.
bool Enabled();
// Runs up to `budget` guest instructions starting at cpu.r[15]. Always makes progress (>= 1).
uint32_t Run(Starbuck& cpu, uint32_t budget);
// Drops every translated block.
void FlushAll(const char* why);

// Differential test: random programs (ARM, Thumb, BE and LE) through the interpreter and recompiler must agree.
bool SelfTest(uint32_t trials);
void PrintStats();
uint64_t CompileNanos();

} // namespace armjit
} // namespace console
