// debug only: prints when the guest reaches known addresses of one system version; changes nothing
#pragma once
#include <cstdint>

namespace espresso { class EspressoCore; }

namespace console {

// Core `c` stands at one of the addresses EspressoCore::IsHookPc names, before the instruction there is run:
// the operating system's panics and log text, the loader's and the driver table's calls.
void GuestTrace(espresso::EspressoCore* core, uint32_t c);

}
