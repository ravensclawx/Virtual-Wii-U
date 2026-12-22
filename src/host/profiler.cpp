#include "host/profiler.h"
// The built-in sampler was macOS-only (arm64 thread state); on Linux use perf, on Windows ETW or VTune. prof=
// only says so.
#include <cstdio>
namespace prof {
void Start(const char* path) { std::printf("[PROF] prof=%s: no built-in sampler on this host; use perf (Linux) or ETW (Windows)\n", path); }
void Finish() {}
}
