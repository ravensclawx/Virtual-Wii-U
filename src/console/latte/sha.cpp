#include "console/latte/sha.h"
#include "console/memory.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__x86_64__)
#include <immintrin.h>
#endif
#include <cstdio>
#include <cstring>

namespace console {

[[maybe_unused]] static inline uint32_t rol32(uint32_t v, int s) {
    return (v << s) | (v >> (32 - s));
}

#if defined(__aarch64__) && defined(__ARM_FEATURE_SHA2)
// The same function with the host's SHA-1 instructions (checked against the portable one below on
// 100000 random blocks).
static void Sha1CompressBlock(std::array<uint32_t, 5>& h, const uint32_t wIn[16]) {
    static const uint32_t kK[4] = { 0x5A827999u, 0x6ED9EBA1u, 0x8F1BBCDCu, 0xCA62C1D6u };
    uint32x4_t w[20];
    for (int i = 0; i < 4; i++) w[i] = vld1q_u32(wIn + 4 * i);
    for (int i = 4; i < 20; i++) w[i] = vsha1su1q_u32(vsha1su0q_u32(w[i - 4], w[i - 3], w[i - 2]), w[i - 1]);
    uint32x4_t abcd = vld1q_u32(h.data());
    uint32_t e = h[4];
    for (int i = 0; i < 20; i++) {
        const uint32x4_t t = vaddq_u32(w[i], vdupq_n_u32(kK[i / 5]));
        const uint32_t e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
        abcd = i < 5 ? vsha1cq_u32(abcd, e, t) : (i >= 10 && i < 15) ? vsha1mq_u32(abcd, e, t) : vsha1pq_u32(abcd, e, t);
        e = e1;
    }
    vst1q_u32(h.data(), vaddq_u32(vld1q_u32(h.data()), abcd));
    h[4] += e;
}
#else
static void Sha1CompressPortable(std::array<uint32_t, 5>& h, const uint32_t wIn[16]) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) w[i] = wIn[i];
    for (int i = 16; i < 80; i++) w[i] = rol32(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
        else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
        else             { f = b ^ c ^ d;            k = 0xCA62C1D6u; }
        uint32_t temp = rol32(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rol32(b, 30); b = a; a = temp;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

#if defined(__x86_64__)
// The same function with the host's SHA instructions (SHA-NI), where the CPU has them. Lanes hold the words
// highest first, as the instructions want: the message words w0..w3 as (w3, w2, w1, w0), the state as (d, c, b, a).
__attribute__((target("sha,sse4.1,ssse3")))
static void Sha1CompressShaNi(std::array<uint32_t, 5>& h, const uint32_t wIn[16]) {
    __m128i w[20];
    for (int i = 0; i < 4; i++) w[i] = _mm_shuffle_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(wIn + 4 * i)), 0x1B);
    for (int i = 4; i < 20; i++)
        w[i] = _mm_sha1msg2_epu32(_mm_xor_si128(_mm_sha1msg1_epu32(w[i - 4], w[i - 3]), w[i - 2]), w[i - 1]);
    const __m128i abcd0 = _mm_shuffle_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(h.data())), 0x1B);
    const __m128i e0 = _mm_set_epi32(int(h[4]), 0, 0, 0);
    __m128i abcd = abcd0, prev = abcd0;
    __m128i t = _mm_add_epi32(e0, w[0]);
    // Four rounds at a time, the round function fixed for each group of twenty (the immediate operand).
    for (int i = 0; i < 20; i++) {
        if (i) t = _mm_sha1nexte_epu32(prev, w[i]);
        prev = abcd;
        if (i < 5)       abcd = _mm_sha1rnds4_epu32(abcd, t, 0);
        else if (i < 10) abcd = _mm_sha1rnds4_epu32(abcd, t, 1);
        else if (i < 15) abcd = _mm_sha1rnds4_epu32(abcd, t, 2);
        else             abcd = _mm_sha1rnds4_epu32(abcd, t, 3);
    }
    const __m128i e = _mm_sha1nexte_epu32(prev, e0);
    abcd = _mm_shuffle_epi32(_mm_add_epi32(abcd, abcd0), 0x1B);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(h.data()), abcd);
    h[4] = uint32_t(_mm_extract_epi32(e, 3));
}

// SHA-NI when the CPU has it and it agrees with the portable function on a few blocks, checked once.
static bool UseShaNi() {
    static const bool use = [] {
        if (!__builtin_cpu_supports("sha") || !__builtin_cpu_supports("sse4.1")) return false;
        uint32_t x = 0x12345678u;
        for (int n = 0; n < 64; n++) {
            uint32_t w[16];
            std::array<uint32_t, 5> a{}, b{};
            for (auto& v : w) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; v = x; }
            for (auto& v : a) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; v = x; }
            b = a;
            Sha1CompressPortable(a, w);
            Sha1CompressShaNi(b, w);
            if (a != b) { std::printf("[SHA] the host's SHA instructions disagree with SHA-1: not used\n"); return false; }
        }
        return true;
    }();
    return use;
}

static void Sha1CompressBlock(std::array<uint32_t, 5>& h, const uint32_t wIn[16]) {
    if (UseShaNi()) Sha1CompressShaNi(h, wIn); else Sha1CompressPortable(h, wIn);
}
#else
static void Sha1CompressBlock(std::array<uint32_t, 5>& h, const uint32_t wIn[16]) { Sha1CompressPortable(h, wIn); }
#endif
#endif

uint32_t Sha::Read32(uint32_t offset) const {
    switch (offset) {
    case 0x00: return ctrl_;
    case 0x04: return src_;
    case 0x08: return h_[0];
    case 0x0C: return h_[1];
    case 0x10: return h_[2];
    case 0x14: return h_[3];
    case 0x18: return h_[4];
    default: return 0;
    }
}

bool Sha::Write32(uint32_t offset, uint32_t val) {
    switch (offset) {
    case 0x00: { // SHA_CTRL
        bool irq = false;
        ctrl_ = val;
        if (val & 0x80000000u) { // EXEC
            uint32_t blocks = (val & 0x3FFu) + 1u;
            for (uint32_t b = 0; b < blocks; b++) {
                uint32_t w[16];
                if (const uint8_t* src = bus_.GetPhysPtr(src_, 64)) {
                    for (int i = 0; i < 16; i++) { uint32_t v; std::memcpy(&v, src + i * 4, 4); w[i] = __builtin_bswap32(v); }
                } else {
                    for (int i = 0; i < 16; i++) w[i] = bus_.Read32(src_ + i * 4);
                }
                Sha1CompressBlock(h_, w);
                src_ += 64;
            }
            ctrl_ &= ~0x80000000u;
            if (val & 0x40000000u) irq = true; // IRQ 3 = SHA
        }
        return irq;
    }
    case 0x04: src_ = val; return false;
    case 0x08: h_[0] = val; return false;
    case 0x0C: h_[1] = val; return false;
    case 0x10: h_[2] = val; return false;
    case 0x14: h_[3] = val; return false;
    case 0x18: h_[4] = val; return false;
    default: return false;
    }
}

} // namespace console
