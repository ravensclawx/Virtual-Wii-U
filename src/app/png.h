#pragma once
#include <cstdint>
#include <string>

namespace app {

// RGBA pixels as a PNG file.
bool WritePng(const std::string& path, const uint8_t* rgba, uint32_t width, uint32_t height);

}
