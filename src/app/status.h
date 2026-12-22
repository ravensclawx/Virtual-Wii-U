// The status line: what a person would see and feel on the devices and the window does not show. Lamps and
// motors only; it is shown in the window's title, and printed when it changes under the debug switch `lamps`.
#pragma once
#include <cstdint>
#include <string>

namespace app {

// `lamps`: Frontend::lamps. Empty when there is nothing to tell. May be called from any thread.
std::string StatusText(uint32_t lamps);

}
