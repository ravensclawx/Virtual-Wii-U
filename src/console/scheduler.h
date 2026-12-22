// The scheduler: runs the three Espresso cores and Starbuck in rounds of console time, on host threads of their
// own where that helps, paced against the host's clock. Also says how fast that went ([PERF], and with hitch
// where host time went when the console fell behind).
#pragma once
#include <chrono>
#include <cstdint>

namespace console {

class Console;
class Host;

// Runs until Starbuck halts or the host asks to stop; the processors' host threads are stopped on return.
// Returns when it started.
std::chrono::steady_clock::time_point RunProcessors(Console& board, Host& host);
// After power-off: ends the sampling profiler (prof) and prints the run's totals.
void FinishRun(Console& board, std::chrono::steady_clock::time_point started, uint64_t initialSteps);

}
