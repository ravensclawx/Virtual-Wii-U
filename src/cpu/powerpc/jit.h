#pragma once
// Espresso (PowerPC 750CL-class) -> AArch64 dynamic recompiler for Apple Silicon.
#include <cstdint>

namespace espresso {

class EspressoCore;

namespace jit {

// False when jit.off is set or the executable code region could not be mapped.
bool Enabled();
// A block is interpreted the first `runs` times it comes up and translated after that (0: translate at
// first sight, the default). jit.warm overrides `runs`.
void SetWarmRuns(uint32_t runs);
// Runs up to `budget` guest instructions on `core` through compiled code. Same contract as the
// interpreter's RunQuantum: stops early at host hook PCs and when an enabled interrupt is pending.
uint32_t Run(EspressoCore& core, uint32_t budget);

// Guest events that affect translated code or the JIT's data TLBs.
void NotifyIcbi(EspressoCore* core, uint32_t ea);
void NotifyTlbie(EspressoCore* core, uint32_t ea);
void NotifyFlushAll();

// Cores on separate host threads. While parallel mode is on, whatever would change or free
// something another core may be using is put off: the core that needs it ends its slice (Run returns
// early), and the main loop calls Barrier() once no core is running. False when it cannot be turned
// on (the statistics options are single-threaded).
bool SetParallel(bool on);
bool BarrierPending();
void Barrier();

void PrintStats();
// Cumulative host nanoseconds spent compiling blocks, and blocks compiled (for hitch reports).
uint64_t CompileNanos();
uint64_t CompileCount();

} // namespace jit
} // namespace espresso
