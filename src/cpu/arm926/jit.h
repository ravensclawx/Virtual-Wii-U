#pragma once
// Starbuck (ARM926EJ-S) -> AArch64 dynamic recompiler for Apple Silicon.
// Compiles ARM and Thumb blocks with interpreter fallbacks for unsupported instructions.
#include <cstdint>

namespace console {

class Starbuck;

namespace armjit {

// False when jit.arm.off (or jit.off) is set or executable memory could not be mapped.
bool Enabled();
// Runs up to `budget` guest instructions starting at cpu.r[15]. Always makes progress (>= 1).
uint32_t Run(Starbuck& cpu, uint32_t budget);
// Drops every translated block.
void FlushAll(const char* why);

void PrintStats();
uint64_t CompileNanos();

} // namespace armjit
} // namespace console
