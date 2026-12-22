#include "host/gpu/tiling.h"
#include "host/gpu/block_formats.h"
#include "console/memory.h"
#include <cstring>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace host {
namespace gpu_detail {

// Decode a 3D texture into an RGBA8 atlas of its slices laid side by side (w * depth by h).
void Untile3DToAtlasRgba8(const console::Bus& bus, uint32_t physAddr, uint32_t w, uint32_t h, uint32_t depth,
                                 uint32_t pitch, uint32_t dataFmt, uint32_t tileMode, std::vector<uint8_t>& outRgba) {
    outRgba.assign(size_t(w) * depth * h * 4u, 0xFFu);
    uint32_t bpp = (dataFmt == 1u) ? 8u : (dataFmt == 35u) ? 64u : 32u;
    uint32_t bpe = bpp / 8u;
    uint32_t total = ComputeTexelByteOffset3D(0, 0, ((depth + 3u) & ~3u), pitch, h, bpp, tileMode) + pitch * 8u * bpe;
    const uint8_t* src = const_cast<console::Bus&>(bus).GetPhysPtr(physAddr, total);
    if (!src) return;
    auto f2u8 = [](float f) -> uint8_t { return f <= 0.0f ? 0 : f >= 1.0f ? 255 : uint8_t(f * 255.0f + 0.5f); };
    for (uint32_t z = 0; z < depth; z++) {
        for (uint32_t y = 0; y < h; y++) {
            for (uint32_t x = 0; x < w; x++) {
                uint32_t off = ComputeTexelByteOffset3D(x, y, z, pitch, h, bpp, tileMode);
                if (off + bpe > total) continue;
                uint8_t* dst = &outRgba[(size_t(y) * w * depth + size_t(z) * w + x) * 4u];
                if (dataFmt == 22u) { // FMT_10_11_11_FLOAT: R in the low 11 bits of the little-endian word
                    uint32_t v; std::memcpy(&v, src + off, 4);
                    dst[0] = f2u8(UFloatToF32(v & 0x7FFu, 6));
                    dst[1] = f2u8(UFloatToF32((v >> 11) & 0x7FFu, 6));
                    dst[2] = f2u8(UFloatToF32(v >> 22, 5));
                    dst[3] = 255;
                } else if (dataFmt == 35u) {
                    for (int c = 0; c < 4; c++) {
                        uint16_t hv; std::memcpy(&hv, src + off + c * 2, 2);
                        dst[c] = f2u8(HalfToF32(hv));
                    }
                } else if (dataFmt == 1u) {
                    dst[0] = src[off]; dst[1] = 0; dst[2] = 0; dst[3] = 255;
                } else {
                    std::memcpy(dst, src + off, 4);
                }
            }
        }
    }
}

void UntileTextureToRgba8(const console::Bus& bus, uint32_t physAddr, uint32_t w, uint32_t h,
                                 uint32_t pitch, uint32_t dataFmt, uint32_t tileMode, uint32_t bankSwizzle,
                                 uint32_t w4, std::vector<uint8_t>& outRgba) {
    outRgba.assign(size_t(w) * h * 4u, 0xFFu);
    if (physAddr == 0 || w == 0 || h == 0) return;
    const bool sgn = TexSigned(w4, dataFmt);
    const uint8_t one = sgn ? 127 : 255; // 1.0 in the texel encoding

    // The chip's texture formats by number: see TexelBytes (block_formats.h). 49-53 are BC1-BC5.
    if (dataFmt >= 49u && dataFmt <= 53u) {
        uint32_t bw = std::max<uint32_t>(1u, (w + 3u) / 4u);
        uint32_t bh = std::max<uint32_t>(1u, (h + 3u) / 4u);
        uint32_t bp = std::max<uint32_t>(bw, pitch / 4u);
        uint32_t blkBytes = (dataFmt == 49u || dataFmt == 52u) ? 8u : 16u;
        // Tiled surfaces are padded to whole macro tiles and the bank/pipe interleave spreads the last rows
        // across that padding, so the readable span is the aligned size, not pitch * height.
        const uint32_t bcSpan = ((bp + 31u) & ~31u) * ((bh + 31u) & ~31u) * blkBytes;
        const uint8_t* src = const_cast<console::Bus&>(bus).GetPhysPtr(physAddr, bcSpan);
        if (!src) return;
        for (uint32_t by = 0; by < bh; by++) {
            for (uint32_t bx = 0; bx < bw; bx++) {
                uint32_t off = ComputeTexelByteOffset(bx, by, bp, blkBytes * 8u, tileMode, bankSwizzle);
                if (off + blkBytes > bcSpan) continue;
                uint8_t px[16][4];
                if (dataFmt <= 51u) {
                    DecodeBc123Block(src + off, px, dataFmt);
                } else if (dataFmt == 52u) {
                    uint8_t r[16];
                    if (sgn) DecodeBc4BlockSigned(src + off, r); else DecodeBc4Block(src + off, r);
                    for (int k = 0; k < 16; k++) {
                        px[k][0] = r[k]; px[k][1] = 0; px[k][2] = 0; px[k][3] = one;
                    }
                } else { // 53 = BC5 (RG)
                    uint8_t r[16], g[16];
                    if (sgn) { DecodeBc4BlockSigned(src + off, r); DecodeBc4BlockSigned(src + off + 8u, g); }
                    else { DecodeBc4Block(src + off, r); DecodeBc4Block(src + off + 8u, g); }
                    for (int k = 0; k < 16; k++) {
                        px[k][0] = r[k]; px[k][1] = g[k]; px[k][2] = 0; px[k][3] = one;
                    }
                }
                for (uint32_t py = 0; py < 4; py++) {
                    for (uint32_t pxX = 0; pxX < 4; pxX++) {
                        uint32_t dx = bx * 4 + pxX, dy = by * 4 + py;
                        if (dx < w && dy < h) {
                            std::memcpy(&outRgba[(dy * w + dx) * 4u], px[py * 4 + pxX], 4);
                        }
                    }
                }
            }
        }
        ApplyDstSel(outRgba, w4, one);
        return;
    }

    const uint8_t* src_ = nullptr;
    uint32_t bpe = TexelBytes(dataFmt);
    if (bpe == 0u) bpe = 4u; // a format number not known here: taken as 32 bits (and reported below)
    const uint32_t bpp = bpe * 8u;
    // SQ_TEX_RESOURCE_WORD4.ENDIAN_SWAP: 0 = none (a texel's bits are a little-endian word in memory),
    // 1 = bytes swapped in 16-bit units.
    const uint32_t swap = (w4 >> 12) & 3u;
    auto rd16 = [&](uint32_t o) -> uint32_t {
        uint16_t v; std::memcpy(&v, src_ + o, 2);
        return swap == 1u ? __builtin_bswap16(v) : v;
    };
    if (((w4 >> 8) & 3u) != 0u && !FloatFormat(dataFmt) && FirstUse(0, 64u + dataFmt))
        std::printf("[MTL3D-TEX] format %u with an integer or scaled number type (%u) is read as normalised: not converted\n", dataFmt, (w4 >> 8) & 3u);
    uint32_t totalBytes = ((std::max<uint32_t>(pitch, w) + 31u) & ~31u) * ((std::max<uint32_t>(h, 8u) + 31u) & ~31u) * bpe; // macro-tile padded
    const uint8_t* src = const_cast<console::Bus&>(bus).GetPhysPtr(physAddr, totalBytes);
    if (!src) return;
    src_ = src;

    auto f2u8 = [](float f) -> uint8_t {
        if (f <= 0.0f) return 0;
        if (f >= 1.0f) return 255;
        return uint8_t(f * 255.0f + 0.5f);
    };

    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint32_t off = ComputeTexelByteOffset(x, y, pitch, bpp, tileMode, bankSwizzle);
            if (off + bpe > totalBytes) continue;
            uint8_t* dst = &outRgba[(y * w + x) * 4u];
            if (dataFmt == 26u) { // FMT_8_8_8_8
                dst[0] = src[off + 0];
                dst[1] = src[off + 1];
                dst[2] = src[off + 2];
                dst[3] = src[off + 3];
            } else if (dataFmt == 25u) { // FMT_2_10_10_10 (or 10_10_10_2)
                uint32_t v = (uint32_t(src[off]) << 24) | (uint32_t(src[off + 1]) << 16) |
                             (uint32_t(src[off + 2]) << 8) | uint32_t(src[off + 3]);
                dst[0] = uint8_t(((v >> 0)  & 0x3FFu) * 255u / 1023u);
                dst[1] = uint8_t(((v >> 10) & 0x3FFu) * 255u / 1023u);
                dst[2] = uint8_t(((v >> 20) & 0x3FFu) * 255u / 1023u);
                dst[3] = uint8_t(((v >> 30) & 0x3u)   * 255u / 3u);
            } else if (dataFmt == 35u) { // FMT_32_32_32_32_FLOAT (debug dumps only; sampling uses UntileTextureWide)
                for (int c = 0; c < 4; c++) { float f; std::memcpy(&f, src + off + c * 4, 4); dst[c] = f2u8(f); }
            } else if (dataFmt == 22u) { // FMT_10_11_11_FLOAT
                uint32_t v; std::memcpy(&v, src + off, 4);
                dst[0] = f2u8(UFloatToF32(v & 0x7FFu, 6));
                dst[1] = f2u8(UFloatToF32((v >> 11) & 0x7FFu, 6));
                dst[2] = f2u8(UFloatToF32(v >> 22, 5));
                dst[3] = 255;
            } else if (dataFmt == 1u) { // FMT_8
                dst[0] = src[off]; dst[1] = 0; dst[2] = 0; dst[3] = one;
            } else if (dataFmt == 7u) { // FMT_8_8
                dst[0] = src[off + 0];
                dst[1] = src[off + 1];
                dst[2] = 0;
                dst[3] = one;
            } else if (dataFmt == 8u) { // FMT_5_6_5
                uint16_t v = (uint16_t(src[off]) << 8) | src[off + 1];
                dst[0] = uint8_t(((v >> 11) & 31) * 255 / 31);
                dst[1] = uint8_t(((v >> 5) & 63) * 255 / 63);
                dst[2] = uint8_t((v & 31) * 255 / 31);
                dst[3] = 255;
            // The packed formats below name their fields from the top bit down, as the chip's format names
            // do: the first component (X, red) is in the lowest bits of the little-endian word.
            // ASSUMPTION: that layout is taken from the format names and the 8_8_8_8 and 10_11_11_FLOAT
            // cases above; none of these four has been seen in a title here yet. (5_6_5 and 2_10_10_10
            // above read the word the other way round; they are as found, not checked again.)
            } else if (dataFmt == 2u) { // FMT_4_4
                dst[0] = uint8_t((src[off] & 15u) * 17u);
                dst[1] = uint8_t((src[off] >> 4) * 17u);
                dst[2] = 0; dst[3] = 255;
            } else if (dataFmt == 11u) { // FMT_4_4_4_4
                const uint32_t v = rd16(off);
                for (uint32_t c = 0; c < 4u; c++) dst[c] = uint8_t(((v >> (c * 4u)) & 15u) * 17u);
            } else if (dataFmt == 10u) { // FMT_1_5_5_5: alpha in the top bit
                const uint32_t v = rd16(off);
                for (uint32_t c = 0; c < 3u; c++) { const uint32_t q = (v >> (c * 5u)) & 31u; dst[c] = uint8_t((q << 3) | (q >> 2)); }
                dst[3] = (v & 0x8000u) ? 255 : 0;
            } else if (dataFmt == 12u) { // FMT_5_5_5_1: alpha in the lowest bit, then blue, green, red
                const uint32_t v = rd16(off);
                for (uint32_t c = 0; c < 3u; c++) { const uint32_t q = (v >> (11u - c * 5u)) & 31u; dst[c] = uint8_t((q << 3) | (q >> 2)); }
                dst[3] = (v & 1u) ? 255 : 0;
            } else {
                // Not converted: the texel's first bytes are used as they are. Said once per format.
                if (FirstUse(0, dataFmt))
                    std::printf("[MTL3D-TEX] format %u is not converted: its bytes are copied into an 8-bit texture as they are\n", dataFmt);
                dst[0] = src[off + 0];
                dst[1] = (bpe > 1) ? src[off + 1] : src[off + 0];
                dst[2] = (bpe > 2) ? src[off + 2] : src[off + 0];
                dst[3] = (bpe > 3) ? src[off + 3] : 255;
            }
        }
    }
    ApplyDstSel(outRgba, w4, one);
}

void UntileTextureWide(const console::Bus& bus, uint32_t physAddr, uint32_t w, uint32_t h, uint32_t pitch,
                       uint32_t dataFmt, uint32_t tileMode, uint32_t bankSwizzle, uint32_t w4, TexHost host,
                       std::vector<uint8_t>& out) {
    const uint32_t tb = TexHostBytes(host), bpe = TexelBytes(dataFmt);
    out.assign(size_t(w) * h * tb, 0);
    if (physAddr == 0 || w == 0 || h == 0 || bpe == 0 || host == TexHost::Rgba8) return;
    const uint32_t totalBytes = ((std::max<uint32_t>(pitch, w) + 31u) & ~31u) * ((std::max<uint32_t>(h, 8u) + 31u) & ~31u) * bpe; // macro-tile padded
    const uint8_t* src = const_cast<console::Bus&>(bus).GetPhysPtr(physAddr, totalBytes);
    if (!src) return;
    // SQ_TEX_RESOURCE_WORD4.ENDIAN_SWAP: 0 = none (a component is little-endian in memory), 1 = bytes
    // swapped in 16-bit units, 2 = in 32-bit units.
    const uint32_t swap = (w4 >> 12) & 3u;
    auto rd16 = [&](uint32_t o) -> uint16_t {
        uint16_t v; std::memcpy(&v, src + o, 2);
        return swap == 1u ? __builtin_bswap16(v) : v;
    };
    auto rd32 = [&](uint32_t o) -> uint32_t {
        uint32_t v; std::memcpy(&v, src + o, 4);
        if (swap == 2u) return __builtin_bswap32(v);
        if (swap == 1u) return ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
        return v;
    };
    if (((w4 >> 8) & 3u) != 0u && !FloatFormat(dataFmt) && FirstUse(0, 64u + dataFmt))
        std::printf("[MTL3D-TEX] format %u with an integer or scaled number type (%u) is read as normalised: not converted\n", dataFmt, (w4 >> 8) & 3u);
    // DST_SEL_X..W: 0-3 = that source component, 4 = zero, 5 = one. A register never written is the identity.
    uint32_t sel[4] = {(w4 >> 16) & 7u, (w4 >> 19) & 7u, (w4 >> 22) & 7u, (w4 >> 25) & 7u};
    if (w4 == 0u) { sel[0] = 0; sel[1] = 1; sel[2] = 2; sel[3] = 3; }
    const bool floats = (host == TexHost::Rgba32Float) ||
                        (host == TexHost::Rgba16Float && dataFmt != 6u && dataFmt != 16u && dataFmt != 32u);
    const uint16_t one16 = host == TexHost::Rgba16Unorm ? 0xFFFFu : host == TexHost::Rgba16Snorm ? 0x7FFFu : 0x3C00u;
    auto x10 = [](uint32_t v) { return uint16_t((v << 6) | (v >> 4)); }; // 10-bit to 16-bit normalised
    const uint32_t bpp = bpe * 8u;
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            const uint32_t off = ComputeTexelByteOffset(x, y, pitch, bpp, tileMode, bankSwizzle);
            if (off + bpe > totalBytes) continue;
            uint8_t* dst = &out[(size_t(y) * w + x) * tb];
            if (!floats) { // 16-bit channels, copied as they are (normalised, or 16-bit floats)
                uint16_t q[4] = {0, 0, 0, one16};
                switch (dataFmt) {
                case 5: case 6:   q[0] = rd16(off); break;
                case 15: case 16: q[0] = rd16(off); q[1] = rd16(off + 2u); break;
                case 31: case 32: for (uint32_t c = 0; c < 4u; c++) q[c] = rd16(off + c * 2u); break;
                case 27: { // FMT_10_10_10_2: alpha in the lowest two bits, red in the top ten (ASSUMPTION: by the
                           // format's name, not seen in use; 2_10_10_10 keeps its older 8-bit conversion)
                    const uint32_t v = rd32(off);
                    q[3] = uint16_t((v & 3u) * 0x5555u);
                    q[2] = x10((v >> 2) & 0x3FFu); q[1] = x10((v >> 12) & 0x3FFu); q[0] = x10(v >> 22);
                    break;
                }
                default: break;
                }
                uint16_t r[4];
                for (uint32_t c = 0; c < 4u; c++) r[c] = sel[c] < 4u ? q[sel[c]] : sel[c] == 4u ? uint16_t(0) : sel[c] == 5u ? one16 : q[c];
                std::memcpy(dst, r, 8);
                continue;
            }
            float f[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            switch (dataFmt) {
            case 14: f[0] = BitsToF32(rd32(off)); break;
            case 30: f[0] = BitsToF32(rd32(off)); f[1] = BitsToF32(rd32(off + 4u)); break;
            case 35: for (uint32_t c = 0; c < 4u; c++) f[c] = BitsToF32(rd32(off + c * 4u)); break;
            case 22: { // FMT_10_11_11_FLOAT: red in the lowest 11 bits
                const uint32_t v = rd32(off);
                f[0] = UFloatToF32(v & 0x7FFu, 6); f[1] = UFloatToF32((v >> 11) & 0x7FFu, 6); f[2] = UFloatToF32(v >> 22, 5);
                break;
            }
            case 24: { // FMT_11_11_10_FLOAT: red in the lowest 10 bits (ASSUMPTION: by the format's name; not seen in use)
                const uint32_t v = rd32(off);
                f[0] = UFloatToF32(v & 0x3FFu, 5); f[1] = UFloatToF32((v >> 10) & 0x7FFu, 6); f[2] = UFloatToF32(v >> 21, 6);
                break;
            }
            // Depth surfaces read from memory as textures: the depth value goes to the first component.
            // The stencil byte is not handed out (a texture of the stencil plane is an integer texture).
            case 17: f[0] = float(rd32(off) & 0xFFFFFFu) / 16777215.0f; break; // FMT_8_24: depth in the low 24 bits
            case 19: f[0] = float(rd32(off) >> 8) / 16777215.0f; break;        // FMT_24_8: depth in the high 24 bits
            case 28: f[0] = BitsToF32(rd32(off)); break;                       // FMT_X24_8_32_FLOAT: float depth, then the stencil word
            default: break;
            }
            float r[4];
            for (uint32_t c = 0; c < 4u; c++) r[c] = sel[c] < 4u ? f[sel[c]] : sel[c] == 4u ? 0.0f : sel[c] == 5u ? 1.0f : f[c];
            if (host == TexHost::Rgba32Float) {
                std::memcpy(dst, r, 16);
            } else {
                uint16_t hq[4];
                for (uint32_t c = 0; c < 4u; c++) hq[c] = F32ToHalf(r[c]);
                std::memcpy(dst, hq, 8);
            }
        }
    }
}

void UntileTexture(const console::Bus& bus, uint32_t physAddr, uint32_t w, uint32_t h, uint32_t pitch,
                   uint32_t dataFmt, uint32_t tileMode, uint32_t bankSwizzle, uint32_t w4, TexHost host,
                   std::vector<uint8_t>& out) {
    if (FirstUse(1, dataFmt)) std::printf("[MTL3D-FEATURE] texture format %u converted (host layout %u)\n", dataFmt, unsigned(host));
    if (host == TexHost::Rgba8) UntileTextureToRgba8(bus, physAddr, w, h, pitch, dataFmt, tileMode, bankSwizzle, w4, out);
    else UntileTextureWide(bus, physAddr, w, h, pitch, dataFmt, tileMode, bankSwizzle, w4, host, out);
}

void UntileBlocks(const console::Bus& bus, uint32_t physAddr, uint32_t w, uint32_t h, uint32_t pitch,
                  uint32_t blkBytes, uint32_t tileMode, uint32_t bankSwizzle, std::vector<uint8_t>& out) {
    const uint32_t bw = std::max<uint32_t>(1u, (w + 3u) / 4u);
    const uint32_t bh = std::max<uint32_t>(1u, (h + 3u) / 4u);
    const uint32_t bp = std::max<uint32_t>(bw, pitch / 4u);
    out.assign(size_t(bw) * bh * blkBytes, 0);
    if (physAddr == 0 || w == 0 || h == 0 || blkBytes == 0) return;
    const uint32_t bcSpan = ((bp + 31u) & ~31u) * ((bh + 31u) & ~31u) * blkBytes;
    const uint8_t* src = const_cast<console::Bus&>(bus).GetPhysPtr(physAddr, bcSpan);
    if (!src) return;
    if (tileMode == 0u || tileMode == 1u) {
        const size_t rowBytes = size_t(bw) * blkBytes;
        for (uint32_t by = 0; by < bh; by++) {
            const uint32_t off = by * bp * blkBytes;
            if (off + rowBytes <= bcSpan) std::memcpy(&out[size_t(by) * rowBytes], src + off, rowBytes);
        }
        return;
    }
    const uint32_t bpp = blkBytes * 8u;
    for (uint32_t by = 0; by < bh; by++) {
        uint8_t* dstRow = &out[size_t(by) * bw * blkBytes];
        for (uint32_t bx = 0; bx < bw; bx++) {
            const uint32_t off = ComputeTexelByteOffset(bx, by, bp, bpp, tileMode, bankSwizzle);
            if (off + blkBytes <= bcSpan) std::memcpy(dstRow + size_t(bx) * blkBytes, src + off, blkBytes);
        }
    }
}

} // namespace gpu_detail
} // namespace host
