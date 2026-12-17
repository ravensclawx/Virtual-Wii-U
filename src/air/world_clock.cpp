#include "air/world_clock.h"
#include <atomic>

static std::atomic<uint64_t> g_ticks{0};
extern "C" void world_clock_add_ticks(uint64_t ticks) { g_ticks.fetch_add(ticks, std::memory_order_relaxed); }
extern "C" uint64_t world_clock_us(void) { return g_ticks.load(std::memory_order_relaxed) * 128u / 243u; }
