#pragma once
// A map of translated code for the host's profilers (debug switch jit.perfmap): Linux perf reads
// /tmp/perf-<pid>.map, a line "START SIZE NAME" for each block, and names its samples by it.
#include <cstdint>
#include <cstdio>
#include <mutex>
#include "debug/switches.h"
#if defined(__linux__)
#include <unistd.h>
#endif

namespace host {

inline bool PerfMapOn() {
    static const bool on = debug::Value("jit.perfmap") != nullptr;
    return on;
}

// One block of translated code: `what` names the processor ("ppc", "arm"...), `pc` its guest address.
inline void PerfMapBlock(const void* start, size_t size, const char* what, uint32_t pc) {
#if defined(__linux__)
    if (!PerfMapOn() || !size) return;
    static std::mutex m;
    static FILE* f = [] {
        char path[64];
        std::snprintf(path, sizeof path, "/tmp/perf-%d.map", int(getpid()));
        return std::fopen(path, "w");
    }();
    if (!f) return;
    std::lock_guard<std::mutex> lk(m);
    std::fprintf(f, "%llx %zx %s_%08x\n", (unsigned long long)reinterpret_cast<uintptr_t>(start), size, what, pc);
    std::fflush(f);
#else
    (void)start; (void)size; (void)what; (void)pc;
#endif
}

} // namespace host
