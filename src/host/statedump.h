// Debug state dump: raw guest physical memory and the processors' registers, for offline analysis
// (tools/statedump.py walks the IOSU and Cafe OS thread lists from these files).
#pragma once
#include <string>
namespace console { class Bus; class Starbuck; }
namespace espresso { class EspressoCore; }
namespace host {
void WriteStateDump(const std::string& dir, console::Bus& bus, console::Starbuck& arm, espresso::EspressoCore* const* ppc, double secs);
}
