#pragma once
// Surface address maths of the chip's tiling modes, and conversion of tiled guest surfaces to rows.
#include <algorithm>
#include <cstdint>
#include <vector>
#include "host/gpu/block_formats.h"

namespace console { class Bus; }

namespace host {
namespace gpu_detail {

// Exact R700 / Latte 8x8 micro-tile pixel index (matches AMD Evergreen/Latte AddrLib)
static inline uint32_t MicroTilePixelIndex(uint32_t x, uint32_t y, uint32_t bpp) {
    uint32_t b0, b1, b2, b3, b4, b5;
    switch (bpp) {
    case 8:
        b0 = x & 1u; b1 = (x >> 1) & 1u; b2 = (x >> 2) & 1u;
        b3 = (y >> 1) & 1u; b4 = y & 1u; b5 = (y >> 2) & 1u;
        break;
    case 16:
        b0 = x & 1u; b1 = (x >> 1) & 1u; b2 = (x >> 2) & 1u;
        b3 = y & 1u; b4 = (y >> 1) & 1u; b5 = (y >> 2) & 1u;
        break;
    case 64:
        b0 = x & 1u; b1 = y & 1u; b2 = (x >> 1) & 1u;
        b3 = (x >> 2) & 1u; b4 = (y >> 1) & 1u; b5 = (y >> 2) & 1u;
        break;
    case 128:
        b0 = y & 1u; b1 = x & 1u; b2 = (x >> 1) & 1u;
        b3 = (x >> 2) & 1u; b4 = (y >> 1) & 1u; b5 = (y >> 2) & 1u;
        break;
    default: // 32bpp
        b0 = x & 1u; b1 = (x >> 1) & 1u; b2 = y & 1u;
        b3 = (x >> 2) & 1u; b4 = (y >> 1) & 1u; b5 = (y >> 2) & 1u;
        break;
    }
    return b0 | (b1 << 1) | (b2 << 2) | (b3 << 3) | (b4 << 4) | (b5 << 5);
}

// One macro tile is 32 elements wide. Each pipe/bank must span at least
// one 256-byte interleave across its 8x8 micro tiles.
static constexpr uint32_t MacroPitchAlignment(uint32_t bytesPerElement) {
    return 32u * std::max(1u, 256u / (64u * bytesPerElement));
}

static inline uint32_t ComputeTexelByteOffset(uint32_t x, uint32_t y, uint32_t pitch,
                                              uint32_t bpp, uint32_t tileMode, uint32_t bankSwizzle) {
    uint32_t bpe = bpp / 8u;
    if (tileMode == 0u || tileMode == 1u) {
        return (y * pitch + x) * bpe;
    }
    uint32_t microIdx = MicroTilePixelIndex(x, y, bpp);
    uint32_t tileBytes = 64u * bpe;
    if (tileMode == 2u || tileMode == 3u) {
        uint32_t tilesPerRow = std::max<uint32_t>(1u, pitch >> 3);
        uint32_t tileIndex = (y >> 3) * tilesPerRow + (x >> 3);
        return tileIndex * tileBytes + microIdx * bpe;
    }
    // Exact Latte 2D macro-tiled addressing (2 pipes, 4 banks, 256-byte pipe interleave)
    uint32_t pipe = ((y >> 3) ^ (x >> 3)) & 1u;
    uint32_t bankNew = (y >> 4) & 3u;
    bankNew = ((bankNew >> 1) | (bankNew << 1)) & 3u;
    uint32_t bank = (bankNew ^ (x >> 3)) & 3u;
    uint32_t bankPipe = ((pipe + 2u * bank) ^ (bankSwizzle & 7u)) & 7u;
    pipe = bankPipe & 1u;
    bank = bankPipe >> 1;

    uint32_t macroW = 32u, macroH = 16u;
    if (tileMode == 5u || tileMode == 9u) { macroW >>= 1; macroH <<= 1; }
    else if (tileMode == 6u || tileMode == 10u) { macroW >>= 2; macroH <<= 2; }
    uint32_t macroTilesPerRow = std::max<uint32_t>(1u, pitch / macroW);
    uint32_t macroTileBytes = (bpp * macroH * macroW) >> 3;
    uint32_t macroIdx = (y / macroH) * macroTilesPerRow + (x / macroW);
    uint32_t macroTileOffset = macroIdx * macroTileBytes;
    uint32_t elemOffset = microIdx * bpe;
    uint32_t macroSliceOffset = (macroTileOffset >> 3) + elemOffset;
    uint32_t high = macroSliceOffset & ~0xFFu;
    uint32_t low  = macroSliceOffset & 0xFFu;
    return (high << 3) | (bank << 9) | (pipe << 8) | low;
}

// Byte offset of texel (x, y, z) in a 3D surface: linear, or 1D-tiled thick (8x8x4 micro tiles).
static inline uint32_t ComputeTexelByteOffset3D(uint32_t x, uint32_t y, uint32_t z, uint32_t pitch, uint32_t height,
                                                uint32_t bpp, uint32_t tileMode) {
    uint32_t bpe = bpp / 8u;
    uint32_t alignedH = (height + 7u) & ~7u;
    if (tileMode == 3u) {
        uint32_t x0 = x & 1u, x1 = (x >> 1) & 1u, x2 = (x >> 2) & 1u;
        uint32_t y0 = y & 1u, y1 = (y >> 1) & 1u, y2 = (y >> 2) & 1u;
        uint32_t z0 = z & 1u, z1 = (z >> 1) & 1u;
        uint32_t idx;
        if (bpp == 8u || bpp == 16u)  idx = x0 | (y0 << 1) | (x1 << 2) | (y1 << 3) | (z0 << 4) | (z1 << 5);
        else if (bpp == 32u)          idx = x0 | (y0 << 1) | (x1 << 2) | (z0 << 3) | (y1 << 4) | (z1 << 5);
        else                          idx = y0 | (x0 << 1) | (z0 << 2) | (x1 << 3) | (y1 << 4) | (z1 << 5);
        idx |= (x2 << 6) | (y2 << 7);
        uint32_t tileBytes = 64u * 4u * bpe;
        uint32_t tilesPerRow = std::max<uint32_t>(1u, pitch >> 3);
        uint32_t sliceBytes = pitch * alignedH * 4u * bpe;
        return sliceBytes * (z >> 2) + tileBytes * ((y >> 3) * tilesPerRow + (x >> 3)) + idx * bpe;
    }
    uint32_t sliceBytes = pitch * ((tileMode == 0u || tileMode == 1u) ? height : alignedH) * bpe;
    return sliceBytes * z + ComputeTexelByteOffset(x, y, pitch, bpp, tileMode, 0u);
}

// Decode a 3D texture into an RGBA8 atlas of its slices laid side by side (w * depth by h).
void Untile3DToAtlasRgba8(const console::Bus& bus, uint32_t physAddr, uint32_t w, uint32_t h, uint32_t depth,
                                 uint32_t pitch, uint32_t dataFmt, uint32_t tileMode, std::vector<uint8_t>& outRgba);

void UntileTextureToRgba8(const console::Bus& bus, uint32_t physAddr, uint32_t w, uint32_t h,
                                 uint32_t pitch, uint32_t dataFmt, uint32_t tileMode, uint32_t bankSwizzle,
                                 uint32_t w4, std::vector<uint8_t>& outRgba);

// A guest texture in the host layout `host` (see TexHostFor): w * h texels of TexHostBytes(host) bytes,
// with the channel selection of word 4 applied. UntileTexture takes any layout; UntileTextureWide all
// but the 8-bit one.
void UntileTextureWide(const console::Bus& bus, uint32_t physAddr, uint32_t w, uint32_t h, uint32_t pitch,
                       uint32_t dataFmt, uint32_t tileMode, uint32_t bankSwizzle, uint32_t w4, TexHost host,
                       std::vector<uint8_t>& out);
void UntileTexture(const console::Bus& bus, uint32_t physAddr, uint32_t w, uint32_t h, uint32_t pitch,
                   uint32_t dataFmt, uint32_t tileMode, uint32_t bankSwizzle, uint32_t w4, TexHost host,
                   std::vector<uint8_t>& out);

// Untile a BC1-BC5 block-compressed surface into row-major 4x4 blocks without CPU decompression.
void UntileBlocks(const console::Bus& bus, uint32_t physAddr, uint32_t w, uint32_t h, uint32_t pitch,
                  uint32_t blkBytes, uint32_t tileMode, uint32_t bankSwizzle, std::vector<uint8_t>& out);

} // namespace gpu_detail
} // namespace host
