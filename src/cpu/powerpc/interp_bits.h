#pragma once
// Bit-pattern conversions shared by the interpreter's files.
#include <cstdint>
#include <cstring>

namespace espresso {

static inline float u32ToF32(uint32_t u) {
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}

static inline uint32_t f32ToU32(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

static inline double u64ToF64(uint64_t u) {
    double d;
    std::memcpy(&d, &u, 8);
    return d;
}

static inline uint64_t f64ToU64(double d) {
    uint64_t u;
    std::memcpy(&u, &d, 8);
    return u;
}

} // namespace espresso
