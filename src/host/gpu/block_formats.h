#pragma once
// Texel formats: block-compressed decoders, small-float conversions, colour-buffer format kinds and
// row conversion between guest and render-target layouts.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>
#if defined(__aarch64__)
#include <arm_acle.h>
#define VWU_CRC32C_U64(c, v) __crc32cd((c), (v))
#define VWU_CRC32C_U8(c, v) __crc32cb((c), (v))
#elif defined(__x86_64__) || defined(_M_X64)
// SSE4.2's CRC32 instruction is the same CRC-32C (Castagnoli, reflected) as arm64's CRC32C*: the same values.
#include <nmmintrin.h>
#define VWU_CRC32C_U64(c, v) uint32_t(_mm_crc32_u64((c), (v)))
#define VWU_CRC32C_U8(c, v) _mm_crc32_u8((c), (v))
#else
#error "No CRC-32C instruction for this host"
#endif

namespace host {
namespace gpu_detail {

static inline float BitsToF32(uint32_t u) {
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}

static inline float HalfToF32(uint16_t h) {
    uint32_t sign = uint32_t(h >> 15) << 31;
    uint32_t exp  = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x3FFu;
    if (exp == 0) {
        if (mant == 0) return BitsToF32(sign);
        while (!(mant & 0x400u)) { mant <<= 1; exp--; }
        exp++; mant &= ~0x400u;
        return BitsToF32(sign | ((exp + 112u) << 23) | (mant << 13));
    }
    if (exp == 31) return BitsToF32(sign | 0x7F800000u | (mant << 13));
    return BitsToF32(sign | ((exp + 112u) << 23) | (mant << 13));
}

// BC2 and BC3 store alpha separately and always use the four-color palette.
void DecodeBcColor(const uint8_t* blk, uint8_t outRgba[16][4], bool allowTransparent);
void DecodeBc4Block(const uint8_t* blk, uint8_t outVal[16]);
void DecodeBc123Block(const uint8_t* blk, uint8_t px[16][4], uint32_t fmt);

// Signed-normalised texture (SQ_TEX_RESOURCE word 4, FORMAT_COMP_X == 1) of a format decoded to 8 bits per
// channel: the texels are kept as signed bytes and uploaded as RGBA8Snorm, so the shader reads -1..1.
static inline bool TexSigned(uint32_t w4, uint32_t dataFmt) {
    return (w4 & 3u) == 1u && (dataFmt == 1u || dataFmt == 7u || dataFmt == 26u || dataFmt == 52u || dataFmt == 53u);
}

// BC4 block with signed endpoints (the form BC5 normal maps use); results are signed bytes, -127..127.
void DecodeBc4BlockSigned(const uint8_t* blk, uint8_t outVal[16]);

void ApplyDstSel(std::vector<uint8_t>& rgba, uint32_t w4, uint8_t one = 255);

// Bytes of one texel of a texture format (SQ_TEX_RESOURCE_WORD1.DATA_FORMAT; the colour buffers number
// their formats the same way). For the block formats: bytes of one 4x4 block. 0 = not a format known here.
static constexpr uint32_t TexelBytes(uint32_t dataFmt) {
    switch (dataFmt) {
    case 1: case 2: case 3: return 1;                                         // 8, 4_4, 3_3_2
    case 5: case 6: case 7: case 8: case 9: case 10: case 11: case 12: return 2; // 16, 16_FLOAT, 8_8, 5_6_5, 6_5_5, 1_5_5_5, 4_4_4_4, 5_5_5_1
    case 13: case 14: case 15: case 16: case 17: case 18: case 19: case 20:   // 32, 32_FLOAT, 16_16, 16_16_FLOAT, 8_24, 8_24_FLOAT, 24_8, 24_8_FLOAT
    case 21: case 22: case 23: case 24: case 25: case 26: case 27: return 4;  // 10_11_11(_FLOAT), 11_11_10(_FLOAT), 2_10_10_10, 8_8_8_8, 10_10_10_2
    case 28: case 29: case 30: case 31: case 32: return 8;                    // X24_8_32_FLOAT, 32_32, 32_32_FLOAT, 16_16_16_16, 16_16_16_16_FLOAT
    case 34: case 35: return 16;                                              // 32_32_32_32, 32_32_32_32_FLOAT
    case 49: case 52: return 8;                                               // BC1, BC4
    case 50: case 51: case 53: return 16;                                     // BC2, BC3, BC5
    default: return 0;
    }
}

// Formats whose components are floats. (The console's driver gives these the number type "scaled" in
// word 4; it changes nothing for a float.)
static constexpr bool FloatFormat(uint32_t dataFmt) {
    return dataFmt == 6u || dataFmt == 14u || dataFmt == 16u || dataFmt == 18u || dataFmt == 20u || dataFmt == 22u || dataFmt == 24u ||
           dataFmt == 28u || dataFmt == 30u || dataFmt == 32u || dataFmt == 35u;
}

// The host texel layout a guest texture is converted to. All have four channels, so that the channel
// selection of SQ_TEX_RESOURCE_WORD4 (DST_SEL_*) can be applied during the conversion.
enum class TexHost : uint8_t { Rgba8, Rgba16Unorm, Rgba16Snorm, Rgba16Float, Rgba32Float };
static constexpr uint32_t TexHostBytes(TexHost h) {
    return h == TexHost::Rgba8 ? 4u : h == TexHost::Rgba32Float ? 16u : 8u;
}
// Which host layout a texture format is converted to. Floats stay floats (values outside 0..1 are kept),
// 16-bit normalised channels (and 10_10_10_2) keep 16 bits, the rest is 8 bits per channel.
// `float32` = the host filters 32-bit float textures; without it they are narrowed to 16-bit floats.
static constexpr TexHost TexHostFor(uint32_t dataFmt, uint32_t w4, bool float32) {
    switch (dataFmt) {
    case 5: case 15: case 31:                   // 16, 16_16, 16_16_16_16
        return (w4 & 3u) == 1u ? TexHost::Rgba16Snorm : TexHost::Rgba16Unorm;
    case 27:                                    // 10_10_10_2
        return TexHost::Rgba16Unorm;
    case 6: case 16: case 32: case 22: case 24: // 16-bit floats, 10_11_11_FLOAT, 11_11_10_FLOAT
        return TexHost::Rgba16Float;
    case 14: case 30: case 35:                  // 32-bit floats
    case 17: case 19: case 28:                  // depth formats read from memory: 8_24, 24_8, X24_8_32_FLOAT
        return float32 ? TexHost::Rgba32Float : TexHost::Rgba16Float;
    default:
        return TexHost::Rgba8;
    }
}

// True the first time it is called for (group, id): for messages that are wanted once, such as the first
// use of a chip feature in a run or a format that is not converted. Groups: 0 texture format not
// converted, 1 texture format first converted, 2 primitive type, 3 blend, 4 stencil, 5 multisampling,
// 6 depth format, 7 geometry stage. Only called from the renderer's thread.
bool FirstUse(uint32_t group, uint32_t id);

// Unsigned small floats of FMT_10_11_11_FLOAT: 5-bit exponent, 6- or 5-bit mantissa.
static inline float UFloatToF32(uint32_t v, uint32_t mantBits) {
    uint32_t e = v >> mantBits, m = v & ((1u << mantBits) - 1u);
    float fm = float(m) / float(1u << mantBits);
    if (e == 0u) return std::ldexp(fm, -14);
    if (e == 31u) return 65024.0f;
    return std::ldexp(1.0f + fm, int(e) - 15);
}

static inline uint16_t F32ToHalf(float f) {
    uint32_t b; std::memcpy(&b, &f, 4);
    uint32_t sign = (b >> 16) & 0x8000u;
    int32_t e = int32_t((b >> 23) & 0xFFu) - 127 + 15;
    uint32_t m = b & 0x7FFFFFu;
    if (((b >> 23) & 0xFFu) == 0xFFu) return uint16_t(sign | 0x7C00u | (m ? 0x200u : 0u)); // inf / NaN
    if (e >= 31) return uint16_t(sign | 0x7BFFu);                                         // too large: clamp to max finite
    if (e <= 0) {
        if (e < -10) return uint16_t(sign);
        m |= 0x800000u;
        return uint16_t(sign | (m >> (14 - e)));
    }
    return uint16_t(sign | (uint32_t(e) << 10) | (m >> 13));
}

// Content check of guest memory: four CRC32C lanes side by side.
static inline uint64_t Crc4(const uint8_t* p, size_t n, uint64_t seed) {
    uint32_t c0 = uint32_t(seed), c1 = uint32_t(seed >> 32), c2 = 0x9E3779B9u, c3 = 0x85EBCA6Bu;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t v0, v1, v2, v3;
        std::memcpy(&v0, p + i, 8); std::memcpy(&v1, p + i + 8, 8); std::memcpy(&v2, p + i + 16, 8); std::memcpy(&v3, p + i + 24, 8);
        c0 = VWU_CRC32C_U64(c0, v0); c1 = VWU_CRC32C_U64(c1, v1);
        c2 = VWU_CRC32C_U64(c2, v2); c3 = VWU_CRC32C_U64(c3, v3);
    }
    for (; i < n; i++) c0 = VWU_CRC32C_U8(c0, p[i]);
    // XOR alone cancels identical edits to both halves of a vertex.
    c0 = VWU_CRC32C_U64(c0, uint64_t(c2) << 32);
    c1 = VWU_CRC32C_U64(c1, uint64_t(c3) << 32);
    return ((uint64_t(c0) << 32) | c1) ^ (uint64_t(n) << 20);
}

// Host texture kind of a colour buffer format: 0 = RGBA8, 1 = RGBA16F, 2 = RGBA32Uint (32_32_32_32),
// 3 = RGBA16Uint (16_16_16_16), 4 = RG16Unorm (16_16). The integer kinds exist for GPU texture compression, where each "pixel" is
// one BC block; their content is written back to guest memory in the chip's own layout after every draw.
static inline uint32_t CbFormatToKind(uint32_t cb0Format) {
    // Keep both 16-bit moments for variance shadow mapping.
    if (cb0Format == 15u) return 4u;
    if (cb0Format == 34u) return 2u;
    if (cb0Format == 31u) return 3u;
    return (cb0Format == 22u || cb0Format == 25u || cb0Format == 35u) ? 1u : 0u;
}

// HDR render targets are RGBA16F on the GPU (8 bytes/pixel) but keep the RGBA8 convention in guest RAM,
// so every CPU transfer of one converts per row.
static constexpr bool IntegerTarget(uint32_t kind) { return kind == 2u || kind == 3u; }
// Color resolves share the float-output RGBA8/HDR path. Integer exports
// require the matching channel width, and RG16 has a different layout.
static constexpr bool CompatibleTarget(uint32_t cached, uint32_t requested) {
    return cached == requested || (cached <= 1 && requested <= 1);
}
static_assert(CompatibleTarget(0, 1) && CompatibleTarget(3, 3));
static_assert(!CompatibleTarget(0, 2) && !CompatibleTarget(3, 0) &&
              !CompatibleTarget(2, 3) && !CompatibleTarget(0, 4));
static inline uint32_t RtTexelBytes(uint32_t fmtKind) { return fmtKind == 2u ? 16u : (fmtKind == 1u || fmtKind == 3u) ? 8u : 4u; }

inline uint16_t Unorm8ToHalf(uint8_t v) {
    static const std::array<uint16_t, 256> lut = [](){
        std::array<uint16_t, 256> t{};
        for (uint32_t i = 1; i < 256; i++) {
            float f = float(i) / 255.0f; uint32_t b; std::memcpy(&b, &f, 4);
            t[i] = uint16_t((((b >> 23) & 0xFFu) - 112u) << 10 | ((b >> 13) & 0x3FFu));
        }
        return t;
    }();
    return lut[v];
}

// Render-target row (GPU texel layout) -> RGBA8.
static inline void RtRowToRgba8(uint32_t fmtKind, const uint8_t* src, uint8_t* dst, uint32_t width) {
    if (fmtKind == 4u) {
        for (uint32_t i = 0; i < width * 4u; i += 4u) {
            dst[i] = src[i + 1];
            dst[i + 1] = src[i + 3];
            dst[i + 2] = 0;
            dst[i + 3] = 255;
        }
        return;
    }
    if (fmtKind != 1u) { std::memcpy(dst, src, width * 4u); return; }
    for (uint32_t i = 0; i < width * 4u; i++) {
        uint16_t h; std::memcpy(&h, src + i * 2u, 2);
        float f = HalfToF32(h);
        dst[i] = (f >= 1.0f) ? 255u : (f > 0.0f) ? uint8_t(f * 255.0f + 0.5f) : 0u; // NaN -> 0
    }
}

// RGBA8 -> render-target row (GPU texel layout).
static inline void Rgba8RowToRt(uint32_t fmtKind, const uint8_t* src, uint8_t* dst, uint32_t width) {
    if (fmtKind != 1u) { std::memcpy(dst, src, width * 4u); return; }
    for (uint32_t i = 0; i < width * 4u; i++) {
        uint16_t h = Unorm8ToHalf(src[i]);
        std::memcpy(dst + i * 2u, &h, 2);
    }
}

} // namespace gpu_detail
} // namespace host
