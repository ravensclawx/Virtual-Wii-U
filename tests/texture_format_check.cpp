// cmake --build build --target texture_format_check && build/texture_format_check
// The conversion of guest texture formats to host texels (src/host/gpu/tiling.cpp), on made-up texels.
// It checks the code against the layouts it assumes (first component in the lowest bits of a little-endian
// word); it cannot tell whether the chip agrees.
#include "console/memory.h"
#include "host/gpu/tiling.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace host::gpu_detail;

namespace {
int g_failed = 0;
void Expect(bool ok, const char* what) {
    if (!ok) { std::fprintf(stderr, "texture_format_check: %s\n", what); g_failed++; }
}
constexpr uint32_t kAddr = 0x10000000;
// Word 4 of a texture resource with the plain channel order (DST_SEL X, Y, Z, W).
constexpr uint32_t kW4 = (0u << 16) | (1u << 19) | (2u << 22) | (3u << 25);

template <typename T>
std::vector<T> Convert(console::Bus& bus, uint32_t fmt, uint32_t w4, TexHost host, uint32_t w = 1, uint32_t h = 1, uint32_t tile = 1) {
    std::vector<uint8_t> out;
    UntileTexture(bus, kAddr, w, h, 32, fmt, tile, 0, w4, host, out);
    std::vector<T> r(out.size() / sizeof(T));
    std::memcpy(r.data(), out.data(), r.size() * sizeof(T));
    return r;
}
} // namespace

int main() {
    console::Bus bus;
    uint8_t* mem = bus.GetPhysPtr(kAddr, 1u << 20);
    if (!mem) return 1;
    auto put16 = [&](uint16_t v) { std::memcpy(mem, &v, 2); };
    auto put32 = [&](uint32_t v, uint32_t at = 0) { std::memcpy(mem + at, &v, 4); };

    // 8-bit host texels.
    put16(0x4321); // 4_4_4_4: red 1, green 2, blue 3, alpha 4
    auto b = Convert<uint8_t>(bus, 11, kW4, TexHost::Rgba8);
    Expect(b[0] == 0x11 && b[1] == 0x22 && b[2] == 0x33 && b[3] == 0x44, "4_4_4_4");
    put16(uint16_t(0x8000 | (31u << 10) | (0u << 5) | 16u)); // 1_5_5_5: alpha 1, blue 31, green 0, red 16
    b = Convert<uint8_t>(bus, 10, kW4, TexHost::Rgba8);
    Expect(b[0] == 0x84 && b[1] == 0 && b[2] == 255 && b[3] == 255, "1_5_5_5");
    put16(uint16_t((31u << 11) | (0u << 6) | (16u << 1) | 0u)); // 5_5_5_1: red 31, green 0, blue 16, alpha 0
    b = Convert<uint8_t>(bus, 12, kW4, TexHost::Rgba8);
    Expect(b[0] == 255 && b[1] == 0 && b[2] == 0x84 && b[3] == 0, "5_5_5_1");
    mem[0] = 0xF3; // 4_4: red 3, green 15
    b = Convert<uint8_t>(bus, 2, kW4, TexHost::Rgba8);
    Expect(b[0] == 0x33 && b[1] == 0xFF && b[2] == 0 && b[3] == 255, "4_4");
    // The same 4_4_4_4 texel with its bytes swapped in memory (ENDIAN_SWAP 1).
    mem[0] = 0x43; mem[1] = 0x21;
    b = Convert<uint8_t>(bus, 11, kW4 | (1u << 12), TexHost::Rgba8);
    Expect(b[0] == 0x11 && b[3] == 0x44, "4_4_4_4 byte-swapped");

    // 16-bit normalised.
    Expect(TexHostFor(5, 0, true) == TexHost::Rgba16Unorm && TexHostFor(15, 1, true) == TexHost::Rgba16Snorm, "host layout of 16-bit formats");
    put16(0xABCD);
    auto q = Convert<uint16_t>(bus, 5, kW4, TexHost::Rgba16Unorm);
    Expect(q[0] == 0xABCD && q[1] == 0 && q[2] == 0 && q[3] == 0xFFFF, "16");
    put32(0x1234ABCDu);
    q = Convert<uint16_t>(bus, 15, kW4, TexHost::Rgba16Unorm);
    Expect(q[0] == 0xABCD && q[1] == 0x1234 && q[3] == 0xFFFF, "16_16");
    q = Convert<uint16_t>(bus, 15, kW4 | 1u, TexHost::Rgba16Snorm);
    Expect(q[0] == 0xABCD && q[3] == 0x7FFF, "16_16 signed");
    // Channel selection: red from the second component, green zero, blue one, alpha from the first.
    q = Convert<uint16_t>(bus, 15, (1u << 16) | (4u << 19) | (5u << 22) | (0u << 25), TexHost::Rgba16Unorm);
    Expect(q[0] == 0x1234 && q[1] == 0 && q[2] == 0xFFFF && q[3] == 0xABCD, "channel selection");
    put32((1023u << 22) | (0u << 12) | (512u << 2) | 3u); // 10_10_10_2: red 1023, green 0, blue 512, alpha 3
    q = Convert<uint16_t>(bus, 27, kW4, TexHost::Rgba16Unorm);
    Expect(q[0] == 0xFFFF && q[1] == 0 && q[2] == 0x8020 && q[3] == 0xFFFF, "10_10_10_2");

    // Floats: values outside 0..1 are kept.
    put32(0xC0003E00u); // 16_16_FLOAT: 1.5 and -2
    q = Convert<uint16_t>(bus, 16, kW4, TexHost::Rgba16Float);
    Expect(q[0] == 0x3E00 && q[1] == 0xC000 && q[2] == 0 && q[3] == 0x3C00, "16_16_FLOAT");
    const float big = 100000.0f, neg = -3.25f;
    std::memcpy(mem, &big, 4); std::memcpy(mem + 4, &neg, 4);
    auto f = Convert<float>(bus, 30, kW4, TexHost::Rgba32Float);
    Expect(f[0] == big && f[1] == neg && f[2] == 0.0f && f[3] == 1.0f, "32_32_FLOAT");
    f = Convert<float>(bus, 14, kW4, TexHost::Rgba32Float);
    Expect(f[0] == big && f[1] == 0.0f && f[3] == 1.0f, "32_FLOAT");
    q = Convert<uint16_t>(bus, 14, kW4, TexHost::Rgba16Float); // a host without 32-bit float filtering
    Expect(q[0] == 0x7BFF && q[3] == 0x3C00, "32_FLOAT narrowed to 16-bit float");
    // 10_11_11_FLOAT: red 1.0 (exponent 15, mantissa 0), green 2.0, blue 0.5
    put32((15u << 6) | ((16u << 6) << 11) | ((14u << 5) << 22));
    q = Convert<uint16_t>(bus, 22, kW4, TexHost::Rgba16Float);
    Expect(q[0] == 0x3C00 && q[1] == 0x4000 && q[2] == 0x3800 && q[3] == 0x3C00, "10_11_11_FLOAT");

    // Depth formats read as textures: depth in the first component.
    put32(0xAB000000u | 0x800000u); // 8_24: stencil AB, depth about a half
    f = Convert<float>(bus, 17, kW4, TexHost::Rgba32Float);
    Expect(std::fabs(f[0] - 8388608.0f / 16777215.0f) < 1e-7f && f[3] == 1.0f, "8_24");
    put32(0xFFFFFF00u | 0xABu); // 24_8: depth 1, stencil AB
    f = Convert<float>(bus, 19, kW4, TexHost::Rgba32Float);
    Expect(f[0] == 1.0f, "24_8");
    const float d = 0.75f; std::memcpy(mem, &d, 4); put32(0xAB, 4);
    f = Convert<float>(bus, 28, kW4, TexHost::Rgba32Float);
    Expect(f[0] == d, "X24_8_32_FLOAT");

    // A micro-tiled 16-bit surface comes out in row order: texel (x, y) holds y * 16 + x.
    for (uint32_t y = 0; y < 16; y++)
        for (uint32_t x = 0; x < 16; x++) {
            const uint16_t v = uint16_t(y * 16 + x);
            std::memcpy(mem + ComputeTexelByteOffset(x, y, 32, 16, 2, 0), &v, 2);
        }
    q = Convert<uint16_t>(bus, 5, kW4, TexHost::Rgba16Unorm, 16, 16, 2);
    bool rows = q.size() == 16u * 16u * 4u;
    for (uint32_t i = 0; rows && i < 256; i++) rows = q[i * 4] == i;
    Expect(rows, "micro-tiled 16-bit surface");

    // Macro-tiled (tileMode 4) BC4 (8-byte blocks) and BC3 (16-byte blocks) untiling without CPU decode.
    for (uint32_t blkBytes : {8u, 16u}) {
        const uint32_t w = 64, h = 64, pitch = 128, bw = w / 4u, bh = h / 4u, bp = pitch / 4u;
        const uint32_t swizzle = 3u;
        std::memset(mem, 0, 1u << 18);
        for (uint32_t by = 0; by < bh; by++) {
            for (uint32_t bx = 0; bx < bw; bx++) {
                uint8_t blk[16];
                for (uint32_t k = 0; k < blkBytes; k++) blk[k] = uint8_t((by * bw + bx + k * 7u) & 0xFFu);
                const uint32_t off = ComputeTexelByteOffset(bx, by, bp, blkBytes * 8u, 4u, swizzle);
                std::memcpy(mem + off, blk, blkBytes);
            }
        }
        std::vector<uint8_t> out;
        UntileBlocks(bus, kAddr, w, h, pitch, blkBytes, 4u, swizzle, out);
        bool ok = out.size() == size_t(bw) * bh * blkBytes;
        for (uint32_t by = 0; ok && by < bh; by++) {
            for (uint32_t bx = 0; ok && bx < bw; bx++) {
                const uint8_t* p = &out[(size_t(by) * bw + bx) * blkBytes];
                for (uint32_t k = 0; ok && k < blkBytes; k++)
                    ok = (p[k] == uint8_t((by * bw + bx + k * 7u) & 0xFFu));
            }
        }
        Expect(ok, blkBytes == 8u ? "macro-tiled BC4 block untile" : "macro-tiled BC3 block untile");
    }

    if (g_failed) return 2;
    std::puts("texture_format_check: passed");
    return 0;
}
