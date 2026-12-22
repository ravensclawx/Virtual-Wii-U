#pragma once
#include <algorithm>
#include <array>
#include <bitset>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace host {
// Same format as tools/extension_cipher.py. The prefix is only a locator.
// All nine substitution tables must be complete permutations.
inline std::vector<uint8_t> ControllerTables(std::span<const uint8_t> memory) {
    constexpr uint8_t prefix[] = {0xa8,0x77,0xa6,0xe0,0xf7,0x43,0x5a,0x35,0x85,0xe2};
    constexpr size_t offset = 0x58, size = 9 * 256;
    while (memory.size() >= offset + size) {
        const auto found = std::search(memory.begin(), memory.end(), std::begin(prefix), std::end(prefix));
        const uint8_t* match = found == memory.end() ? nullptr : &*found;
        if (!match || size_t(memory.data() + memory.size() - match) < offset + size) break;
        bool valid = true;
        for (size_t i = 0; i < size && valid; i += 256) {
            std::bitset<256> seen;
            for (size_t j = 0; j < 256; ++j) seen.set(match[offset + i + j]);
            valid = seen.all();
        }
        if (valid) {
            std::vector<uint8_t> result(match, match + 42);
            result.insert(result.end(), match + offset, match + offset + size);
            return result;
        }
        memory = memory.subspan(match - memory.data() + 1);
    }
    return {};
}
}
