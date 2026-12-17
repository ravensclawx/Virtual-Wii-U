#pragma once
// Vertex fetch: guest vertex attributes to four floats.
#include "host/metal/block_formats.h"
#include "host/metal/shader.h"
#include <cstdint>
#include <cstdio>

namespace host {
namespace metal_detail {

// Integer component -> float per SQ_VTX NUM_FORMAT_ALL (0=NORM, 1=INT, 2=SCALED) and FORMAT_COMP (signed).
inline float VtxConv(uint32_t raw, uint32_t bits, bool isSigned, uint32_t numFmt) {
    int64_t v;
    if (isSigned) {
        uint32_t sh = 32u - bits;
        v = int64_t(int32_t(raw << sh) >> sh);
    } else {
        v = int64_t(bits == 32 ? raw : (raw & ((1u << bits) - 1u)));
    }
    if (numFmt == 1) { // INT: raw integer bits land in the GPR
        uint32_t u = uint32_t(int32_t(v));
        float f; std::memcpy(&f, &u, 4); return f;
    }
    if (numFmt == 2) return float(v); // SCALED
    if (isSigned) {
        float m = float((1ull << (bits - 1)) - 1ull);
        return std::max(-1.0f, float(v) / m);
    }
    return float(v) / float((bits == 32) ? 4294967295.0 : double((1ull << bits) - 1ull));
}

// Reads guest RAM through a host pointer covering [base, base + size): same big-endian, aligned
// access the bus performs, without its per-access region lookup.
struct HostReader {
    const uint8_t* p;
    uint32_t base;
    uint8_t Read8(uint32_t a) const { return p[a - base]; }
    uint16_t Read16(uint32_t a) const { const uint8_t* q = p + ((a & ~1u) - base); return uint16_t(q[0] << 8 | q[1]); }
    uint32_t Read32(uint32_t a) const {
        const uint8_t* q = p + ((a & ~3u) - base);
        return uint32_t(q[0]) << 24 | uint32_t(q[1]) << 16 | uint32_t(q[2]) << 8 | uint32_t(q[3]);
    }
};

// Guest memory is read big-endian below, which is what the fetch instruction's usual ENDIAN_SWAP asks for
// (bytes in 16 bits for 16-bit elements, bytes in 32 bits for 32-bit ones, none for bytes). This adapter
// supplies the difference when an attribute says otherwise, as data the GPU wrote itself (stream-out,
// little-endian) does.
template <class Reader>
struct SwapReader {
    Reader& r;
    uint32_t elemBits; // 8, 16 or 32: element size of the attribute's format
    uint32_t mode;     // ENDIAN_SWAP of the fetch instruction
    uint8_t Read8(uint32_t a) const { return r.Read8(a); }
    uint16_t Read16(uint32_t a) const {
        uint16_t v = r.Read16(a);
        const bool natural = (elemBits == 16) ? (mode == 1u) : (mode == 0u);
        return natural ? v : __builtin_bswap16(v);
    }
    uint32_t Read32(uint32_t a) const {
        uint32_t v = r.Read32(a);
        const uint32_t naturalMode = (elemBits == 32) ? 2u : (elemBits == 16) ? 1u : 0u;
        if (mode == naturalMode) return v;
        // v holds the four bytes in memory order (first byte on top). Work out the order asked for.
        uint32_t mem = v;                                                      // none
        if (mode == 1u) mem = ((v & 0xFF00FF00u) >> 8) | ((v & 0x00FF00FFu) << 8); // bytes in 16 bits
        else if (mode == 2u) mem = __builtin_bswap32(v);                        // bytes in 32 bits
        // The code below expects `naturalMode` to have been applied already: undo it on the result.
        if (naturalMode == 1u) return ((mem & 0xFF00FF00u) >> 8) | ((mem & 0x00FF00FFu) << 8);
        if (naturalMode == 2u) return __builtin_bswap32(mem);
        return mem;
    }
};

template <class Reader>
void ReadVertexAttrib(Reader& bus, uint32_t addr, const VertexAttribDesc& a, float out[4]) {
    const uint32_t elemBits = (a.dataFmt == 1u || a.dataFmt == 7u || a.dataFmt == 26u) ? 8u
                            : (a.dataFmt == 5u || a.dataFmt == 6u || a.dataFmt == 15u || a.dataFmt == 16u || a.dataFmt == 31u || a.dataFmt == 32u) ? 16u : 32u;
    const SwapReader<Reader> rd{bus, elemBits, a.endianSwap == 0xFFu ? (elemBits == 32u ? 2u : elemBits == 16u ? 1u : 0u) : uint32_t(a.endianSwap)};
    out[0] = 0.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
    const bool sg = a.isSigned;
    const uint32_t nf = a.numFmt;
    auto f32 = [&](uint32_t off) { return BitsToF32(rd.Read32(addr + off)); };
    auto i32 = [&](uint32_t off) { return VtxConv(rd.Read32(addr + off), 32, sg, nf); };
    switch (a.dataFmt) {
    case 1: // FMT_8
        out[0] = VtxConv(rd.Read8(addr), 8, sg, nf);
        break;
    case 7: { // FMT_8_8
        uint32_t v = rd.Read16(addr);
        out[0] = VtxConv(v >> 8, 8, sg, nf);
        out[1] = VtxConv(v & 0xFFu, 8, sg, nf);
        break;
    }
    case 5: // FMT_16
        out[0] = VtxConv(rd.Read16(addr), 16, sg, nf);
        break;
    case 6: // FMT_16_FLOAT
        out[0] = HalfToF32(rd.Read16(addr));
        break;
    case 13: // FMT_32
        out[0] = i32(0);
        break;
    case 14: // FMT_32_FLOAT
        out[0] = f32(0);
        break;
    case 15: // FMT_16_16
        out[0] = VtxConv(rd.Read16(addr + 0), 16, sg, nf);
        out[1] = VtxConv(rd.Read16(addr + 2), 16, sg, nf);
        break;
    case 16: // FMT_16_16_FLOAT
        out[0] = HalfToF32(rd.Read16(addr + 0));
        out[1] = HalfToF32(rd.Read16(addr + 2));
        break;
    case 25: { // FMT_2_10_10_10 (GX2 10_10_10_2 attribs; read as a big-endian word, X in the low bits)
        uint32_t v = rd.Read32(addr);
        out[0] = VtxConv(v & 0x3FFu, 10, sg, nf);
        out[1] = VtxConv((v >> 10) & 0x3FFu, 10, sg, nf);
        out[2] = VtxConv((v >> 20) & 0x3FFu, 10, sg, nf);
        out[3] = VtxConv(v >> 30, 2, sg, nf);
        break;
    }
    case 26: { // FMT_8_8_8_8
        uint32_t v = rd.Read32(addr);
        out[0] = VtxConv(v >> 24, 8, sg, nf);
        out[1] = VtxConv((v >> 16) & 0xFFu, 8, sg, nf);
        out[2] = VtxConv((v >> 8) & 0xFFu, 8, sg, nf);
        out[3] = VtxConv(v & 0xFFu, 8, sg, nf);
        break;
    }
    case 29: // FMT_32_32
        out[0] = i32(0); out[1] = i32(4);
        break;
    case 30: // FMT_32_32_FLOAT
        out[0] = f32(0); out[1] = f32(4);
        break;
    case 31: // FMT_16_16_16_16
        for (uint32_t k = 0; k < 4; k++) out[k] = VtxConv(rd.Read16(addr + k * 2u), 16, sg, nf);
        break;
    case 32: // FMT_16_16_16_16_FLOAT
        for (uint32_t k = 0; k < 4; k++) out[k] = HalfToF32(rd.Read16(addr + k * 2u));
        break;
    case 34: // FMT_32_32_32_32
        for (uint32_t k = 0; k < 4; k++) out[k] = i32(k * 4u);
        break;
    case 35: // FMT_32_32_32_32_FLOAT
        for (uint32_t k = 0; k < 4; k++) out[k] = f32(k * 4u);
        break;
    case 47: // FMT_32_32_32
        for (uint32_t k = 0; k < 3; k++) out[k] = i32(k * 4u);
        break;
    case 48: // FMT_32_32_32_FLOAT
        for (uint32_t k = 0; k < 3; k++) out[k] = f32(k * 4u);
        break;
    default: {
        static uint32_t s_unk = 0;
        if (s_unk++ < 8) std::printf("[MTL3D] unhandled vertex fmt %u\n", a.dataFmt);
        for (uint32_t k = 0; k < 4; k++) out[k] = f32(k * 4u);
        break;
    }
    }
}

} // namespace metal_detail
} // namespace host
