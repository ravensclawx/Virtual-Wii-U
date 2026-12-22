#pragma once
// Espresso (PowerPC 750CL-class) -> x86-64 dynamic recompiler (src/cpu/powerpc/jit/).
#include <cstdint>

namespace espresso {

class EspressoCore;

namespace jit {

// False when jit.off is set or the executable code region could not be mapped.
bool Enabled();
// A block is interpreted the first `runs` times it comes up and translated after that (0: translate at
// first sight, the default, which the self-test relies on). jit.warm overrides `runs`.
void SetWarmRuns(uint32_t runs);
// Runs up to `budget` guest instructions on `core` through compiled code. Same contract as the
// interpreter's RunQuantum: stops early at host hook PCs and when an enabled interrupt is pending.
uint32_t Run(EspressoCore& core, uint32_t budget);

// Guest events that affect translated code or the JIT's data TLBs.
void NotifyIcbi(EspressoCore* core, uint32_t ea);
void NotifyCodeWrite(const uint8_t* lineBytes);
void NotifyTlbie(EspressoCore* core, uint32_t ea);
void NotifyFlushAll();

// Cores on separate host threads. While parallel mode is on, whatever would change or free
// something another core may be using is put off: the core that needs it ends its slice (Run returns
// early), and the main loop calls Barrier() once no core is running. False when it cannot be turned
// on (the statistics options are single-threaded).
bool SetParallel(bool on);
bool BarrierPending();
void Barrier();

// Differential test: random instructions through the interpreter and the JIT must agree.
bool SelfTest(uint32_t trials);
// Speed of translated code on a few loops, `millions` instructions each (bench.cpp).
bool Bench(uint32_t millions);
void PrintStats();
// Cumulative host nanoseconds spent compiling blocks, and blocks compiled (for hitch reports).
uint64_t CompileNanos();
uint64_t CompileCount();

} // namespace jit
} // namespace espresso
