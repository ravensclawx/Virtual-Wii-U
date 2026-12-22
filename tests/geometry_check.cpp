// A draw with a geometry program, sent through the graphics chip's command stream: hand-assembled vertex,
// geometry, copy and pixel programs, the picture and the stream-out buffer read back from guest memory.
// It checks the model against its own reading of the chip (src/host/gpu/shader.h), not against the chip.
#include "debug/switches.h"
#include "console/memory.h"
#include "console/latte/latte.h"
#include "console/latte/gpu/gpu.h"
#include "host/gpu/vk_context.h"
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>

namespace {
console::Bus* g_bus;
uint32_t F(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }
constexpr uint32_t kEop = 1u << 21, kLit = 253, kZero = 248, kOne = 249;
enum { X, Y, Z, W };

struct Prog { // control flow first, clauses from qword 32 on
    std::vector<uint32_t> cf, body;
    uint32_t Here() const { return 32u + uint32_t(body.size() / 2); }
    void Alu(uint32_t inst, uint32_t dst, uint32_t chan, uint32_t a, uint32_t ac, uint32_t b, uint32_t bc, bool last = true) {
        body.push_back(a | (ac << 10) | (b << 13) | (bc << 23) | (uint32_t(last) << 31));
        body.push_back(0x10u | (inst << 7) | (dst << 21) | (chan << 29));
    }
    void Lit(uint32_t a, uint32_t b = 0) { body.push_back(a); body.push_back(b); }
    void AluCf(uint32_t start) { cf.push_back(start); cf.push_back((0x8u << 26) | ((Here() - start - 1u) << 18)); }
    void RingFetch(uint32_t src, uint32_t chan, uint32_t dst, uint32_t offset) {
        body.insert(body.end(), {(2u << 5) | (0x9Fu << 8) | (src << 16) | (chan << 24) | (15u << 26),
                                 dst | (0u << 9) | (1u << 12) | (2u << 15) | (3u << 18) | (35u << 22), offset, 0u});
    }
    void VtxCf(uint32_t start) { cf.push_back(start); cf.push_back((0x02u << 23) | (((Here() - start) / 2u - 1u) << 10)); }
    // MEM_RING / MEM_STREAM0 (inst): four dwords of `gpr` at dword `base`; index: INDEX_GPR, or -1 for none
    void Mem(uint32_t inst, uint32_t gpr, uint32_t base, int index = -1) {
        cf.push_back(base | (index >= 0 ? 1u << 13 : 0u) | (gpr << 15) | (index >= 0 ? uint32_t(index) << 23 : 0u) | (3u << 30));
        cf.push_back((inst << 23) | (0xFu << 12));
    }
    void Cf(uint32_t inst, uint32_t flags = 0) { cf.push_back(0); cf.push_back((inst << 23) | flags); }
    void Export(uint32_t type, uint32_t base, uint32_t gpr, bool end = false) {
        cf.push_back(base | (type << 13) | (gpr << 15));
        cf.push_back((0x28u << 23) | (end ? kEop : 0u) | (1u << 3) | (2u << 6) | (3u << 9));
    }
    void Write(uint32_t at) const {
        for (size_t i = 0; i < cf.size(); i++) g_bus->Write32(at + uint32_t(i) * 4, __builtin_bswap32(cf[i]));
        for (size_t i = 0; i < body.size(); i++) g_bus->Write32(at + (64 + uint32_t(i)) * 4, __builtin_bswap32(body[i]));
    }
};
} // namespace

int main() {
    // Without a Vulkan 1.3 device nothing is drawn: skipped (CTest's SKIP_RETURN_CODE).
    const host::vk::Context* vk = host::vk::Get();
    if (!vk) { std::printf("geometry_check: no Vulkan 1.3 device, skipped\n"); return 77; }
    debug::Set("gpu.sync");
    console::Bus bus;
    g_bus = &bus;
    auto& gpu = bus.HW().Gpu();
    constexpr uint32_t ring = 0x10000000, fence = ring + 0x10000, pixels = ring + 0x20000, stream = ring + 0x100000, code = ring + 0x40000;
    const uint32_t es = code, gs = code + 0x1000, copy = code + 0x2000, ps = code + 0x3000, plain = code + 0x4000;
    const uint32_t pointVs = code + 0x5000, depthPs = code + 0x6000; // (depthPs: three programs 0x800 apart)

    {   // Vertex program: the vertex's number as a float in x, 1 in w, into the first ring.
        Prog p;
        const uint32_t a = p.Here();
        p.Alu(0x6C, 1, X, 0, X, kZero, X);            // R1.x = INT_TO_FLT(R0.x)
        p.Alu(0x19, 1, W, kOne, X, kZero, X);
        p.AluCf(a);
        p.Mem(0x26, 1, 0);
        p.Cf(0x00, kEop);
        p.Write(es);
    }
    {   // Geometry program: point n becomes the rectangle x = n/2 - 1 .. n/2 - 3/4 over the whole height, a strip of four.
        Prog p;
        uint32_t a = p.Here();
        p.RingFetch(0, X, 2, 0);
        p.VtxCf(a);
        a = p.Here();
        p.Alu(0x01, 3, X, 2, X, 252, X);              // R3.x = R2.x * 0.5
        p.Alu(0x00, 3, X, 3, X, kLit, X); p.Lit(F(-1.0f));
        p.Alu(0x19, 3, Y, kLit, X, kZero, X); p.Lit(F(-1.0f));
        p.Alu(0x19, 3, W, kOne, X, kZero, X);
        p.Alu(0x6C, 4, X, 0, Z, kZero, X);            // R4.x = the primitive's number: red
        p.Alu(0x19, 4, Y, kOne, X, kZero, X);         // green
        p.Alu(0x19, 4, W, kOne, X, kZero, X);
        p.Alu(0x19, 5, X, kLit, X, kZero, X); p.Lit(6); // R5.x = element 6, vertex 3 of two elements each
        p.AluCf(a);
        p.Mem(0x26, 3, 0); p.Mem(0x26, 4, 4); p.Cf(0x15);
        a = p.Here(); p.Alu(0x19, 3, Y, kOne, X, kZero, X); p.AluCf(a);
        p.Mem(0x26, 3, 8); p.Mem(0x26, 4, 12); p.Cf(0x15);
        a = p.Here(); p.Alu(0x00, 3, X, 3, X, kLit, X, false); p.Alu(0x19, 3, Y, kLit, Y, kZero, X); p.Lit(F(0.25f), F(-1.0f)); p.AluCf(a);
        p.Mem(0x26, 3, 16); p.Mem(0x26, 4, 20); p.Cf(0x15);
        a = p.Here(); p.Alu(0x19, 3, Y, kOne, X, kZero, X); p.AluCf(a);
        p.Mem(0x26, 3, 0, 5); p.Mem(0x26, 4, 4, 5); p.Cf(0x16);      // through the index register; EMIT_CUT_VERTEX
        p.Cf(0x00, kEop);
        p.Write(gs);
    }
    {   // Copy program: position and colour out of the second ring; the position also to stream-out buffer 0.
        Prog p;
        const uint32_t a = p.Here();
        p.RingFetch(0, X, 1, 0);
        p.RingFetch(0, X, 2, 16);
        p.VtxCf(a);
        p.Mem(0x20, 1, 0);
        p.Export(1, 60, 1);
        p.Export(2, 0, 2, true);
        p.Write(copy);
    }
    {
        Prog p;
        p.Export(0, 0, 0, true);
        p.Write(ps);
    }
    {   // A vertex program without a geometry stage: the vertex's number as a float in x, 1 in w, to stream-out buffer 0.
        Prog p;
        const uint32_t a = p.Here();
        p.Alu(0x6C, 1, X, 0, X, kZero, X);
        p.Alu(0x19, 1, W, kOne, X, kZero, X);
        p.AluCf(a);
        p.Mem(0x20, 1, 0);
        p.Export(1, 60, 1);
        p.Export(2, 0, 1, true);
        p.Write(plain);
    }
    {   // A vertex program for a point in the middle whose size it gives itself (the misc vector, export 61): R1 is the
        // position (0, 0, 0, 1) and the colour, R2.x the size, 6 pixels.
        Prog p;
        const uint32_t a = p.Here();
        p.Alu(0x19, 1, W, kOne, X, kZero, X);
        p.Alu(0x19, 2, X, kLit, X, kZero, X); p.Lit(F(6.0f));
        p.AluCf(a);
        p.Export(1, 60, 1);
        p.Export(1, 61, 2);
        p.Export(2, 0, 1, true);
        p.Write(pointVs);
    }
    for (uint32_t k = 0; k < 3; k++) { // Pixel programs giving their own depth: (0.75, red), (0.625, green), (0.875, blue).
        const float depth[3] = {0.75f, 0.625f, 0.875f};
        Prog p;
        const uint32_t a = p.Here();
        p.Alu(0x19, 1, k == 0 ? X : k == 1 ? Y : Z, kOne, X, kZero, X);
        p.Alu(0x19, 1, W, kOne, X, kZero, X);
        p.Alu(0x19, 2, X, kLit, X, kZero, X); p.Lit(F(depth[k]));
        p.AluCf(a);
        p.Export(0, 0, 1);
        p.Export(0, 61, 2, true);
        p.Write(depthPs + k * 0x800);
    }

    {   // A pixel program with a second colour: (1, 0.5, 0, 1).
        Prog p;
        const uint32_t a = p.Here();
        p.Alu(0x19, 1, X, kOne, X, kZero, X); p.Alu(0x19, 1, Y, 252, X, kZero, X); p.Alu(0x19, 1, W, kOne, X, kZero, X);
        p.AluCf(a);
        p.Export(0, 0, 0);
        p.Export(0, 1, 1, true);
        p.Write(ps + 0x800);
    }
    gpu.Write32(0xC100, ring >> 8);
    gpu.Write32(0xC104, 0x08000009);
    uint32_t pos = 0;
    auto emit = [&](uint32_t word) { bus.Write32(ring + 4 * pos++, word); };
    auto reg = [&](uint32_t addr, uint32_t value) { emit(addr / 4); emit(value); };
    reg(0x28040, pixels >> 8);
    reg(0x28060, (3 << 10) | 1);                      // 16x16
    reg(0x280A0, (1 << 8) | (26 << 2));               // linear RGBA8
    reg(0x28238, 0xF);
    reg(0x28808, 0xCC0000);
    reg(0x28880, es >> 8);
    reg(0x2886C, gs >> 8);
    reg(0x28858, copy >> 8);
    reg(0x28840, ps >> 8);
    reg(0x28A40, 3 | (3 << 3));                       // VGT_GS_MODE: scenario G, at most 128 vertices
    reg(0x28A6C, 2);                                  // triangle strips out
    reg(0x288A8, 4); reg(0x288AC, 32); reg(0x288C8, 8);
    reg(0x28614, 5); reg(0x28644, 5); reg(0x286CC, 1); // one parameter, semantic 5
    reg(0x2843C, F(8)); reg(0x28440, F(8)); reg(0x28444, F(-8)); reg(0x28448, F(8)); reg(0x2844C, F(1));
    reg(0x8958, 1);                                   // points in
    reg(0x28AB0, 1); reg(0x28B20, 1);                 // stream-out on, buffer 0
    reg(0x28AD0, 18 * 4 - 2); reg(0x28AD4, 4); reg(0x28AD8, stream >> 8); // room for 17 vertices: five whole triangles
    emit(0xc0012d00); emit(3); emit(2);               // DRAW_INDEX_AUTO, three points
    emit(0xc0044700); emit(0x514); emit(fence); emit(1u << 29); emit(123); emit(0);
    gpu.Write32(0xC114, pos);
    if (bus.Read32(fence) != 123) { std::fprintf(stderr, "the fence was not written\n"); return 1; }

    int bad = 0;
    for (uint32_t y = 0; y < 16; y++)
        for (uint32_t x = 0; x < 16; x++) {
            const uint32_t got = bus.Read32(pixels + (y * 16 + x) * 4), n = x / 4;
            const uint32_t want = (n < 3 && x % 4 < 2) ? (n ? 0xFFFF00FFu : 0x00FF00FFu) : 0u;
            if (got != want && bad++ < 8) std::fprintf(stderr, "pixel %u,%u is %08x, expected %08x\n", x, y, got, want);
        }
    // Three strips of two triangles as six separate ones, of which the buffer has room for five.
    const float corner[6][2] = {{0, -1}, {0, 1}, {.25f, -1}, {.25f, -1}, {0, 1}, {.25f, 1}};
    for (uint32_t i = 0; i < 18; i++) {
        const uint32_t x = __builtin_bswap32(bus.Read32(stream + i * 16)), y = __builtin_bswap32(bus.Read32(stream + i * 16 + 4));
        const bool in = i < 15;
        const uint32_t wx = in ? F(corner[i % 6][0] + float(i / 6) * 0.5f - 1.0f) : 0u, wy = in ? F(corner[i % 6][1]) : 0u;
        if ((x != wx || y != wy) && bad++ < 16) std::fprintf(stderr, "stream-out vertex %u is %08x %08x, expected %08x %08x\n", i, x, y, wx, wy);
    }
    auto run = [&](uint32_t prim, uint32_t count, uint32_t value) {
        reg(0x8958, prim);
        emit(0xc0012d00); emit(count); emit(2);
        emit(0xc0044700); emit(0x514); emit(fence); emit(1u << 29); emit(value); emit(0);
        gpu.Write32(0xC114, pos);
        return bus.Read32(fence) == value;
    };
    auto streamX = [&](uint32_t vertex) { const uint32_t u = __builtin_bswap32(bus.Read32(stream + vertex * 16)); float f; std::memcpy(&f, &u, 4); return f; };
    auto expectX = [&](const char* what, uint32_t vertex, float want) {
        if (const float got = streamX(vertex); got != want) { std::fprintf(stderr, "%s: stream-out vertex %u has x %g, expected %g\n", what, vertex, got, want); bad++; }
    };
    // Room for 128 vertices a primitive and 30000 primitives: more than the renderer does in one part. The
    // records follow the 15 already there.
    reg(0x288AC, 128 * 8);
    reg(0x28AD0, 0x400000);
    constexpr uint32_t kMany = 30000;
    if (!run(1, kMany, 124)) return 1;
    for (uint32_t n : {0u, 12345u, 23000u, 25000u, kMany - 1u}) expectX("draw in parts", 15 + n * 6, float(n) * 0.5f - 1.0f);
    expectX("draw in parts, past the end", 15 + kMany * 6, 0.0f);
    // A triangle strip of six vertices: four primitives, whose first vertices are 0, 2, 2, 4.
    if (!run(6, 6, 125)) return 1;
    const float first[4] = {0, 2, 2, 4};
    for (uint32_t n = 0; n < 4; n++) expectX("triangle strip in", 15 + (kMany + n) * 6, first[n] * 0.5f - 1.0f);
    expectX("triangle strip in, past the end", 15 + (kMany + 4) * 6, 0.0f);
    // Multisampling: the same three rectangles half a pixel further right, so that their edges cut pixels in two.
    // Four samples at x -6, -2, 2, 6 sixteenths from the middle: two of them in. Then all four left of the middle:
    // the left edge's pixel gets none and the right edge's all.
    reg(0x28AB0, 0);
    reg(0x288AC, 32);
    reg(0x28440, F(8.5f));
    reg(0x28C04, 2);
    const struct { uint32_t at, locs, left, right; } ms[2] = {{0x400, 0x26A26EEA, 0x80, 0x80}, {0x800, 0xAAEA6A2A, 0, 0xFF}};
    // (Without VK_EXT_sample_locations the host's standard positions are used: the first set is those.)
    if (!vk->sampleLocations) std::printf("geometry_check: the device cannot place samples: the second sample positions not checked\n");
    for (uint32_t k = 0; k < (vk->sampleLocations ? 2u : 1u); k++) {
        reg(0x28040, (pixels + ms[k].at) >> 8);
        reg(0x28C1C, ms[k].locs);
        if (!run(1, 3, 126 + k)) return 1;
        for (uint32_t x = 0; x < 12; x++) {
            const uint32_t got = (bus.Read32(pixels + ms[k].at + (5 * 16 + x) * 4) >> 16) & 0xFFu;
            const uint32_t want = x % 4 == 0 ? ms[k].left : x % 4 == 1 ? 0xFFu : x % 4 == 2 ? ms[k].right : 0u;
            if ((got > want ? got - want : want - got) > 1u && bad++ < 24)
                std::fprintf(stderr, "multisampled draw %u: pixel %u has green %02x, expected %02x\n", k, x, got, want);
        }
    }
    // Fully covered 4x MSAA pixels. Each byte of PA_SC_AA_MASK selects
    // samples at one parity of the 2x2 pixel quad. Change masks without
    // changing the program, then restore full coverage.
    reg(0x28440, F(8));
    reg(0x28C1C, ms[0].locs);
    const uint32_t masks[] = {0x0F030100, 0x000E0C0F, 0, 0xFFFFFFFF};
    for (unsigned k = 0; k < 4; ++k) {
        const uint32_t addr = pixels + 0x3000 + 0x400*k;
        reg(0x28040, addr >> 8);
        reg(0x28C48, masks[k]);
        if (!run(1, 3, 160+k)) return 1;
        for (unsigned y = 0; y < 16; ++y) for (unsigned x = 0; x < 16; ++x) {
            const unsigned shift = (x & 1)*8 + (y & 1)*16;
            const unsigned bits = __builtin_popcount((masks[k] >> shift) & 15);
            const unsigned expected = x < 12 && x%4 < 2 ? (255*bits+2)/4 : 0;
            const unsigned got = (bus.Read32(addr + (16*y+x)*4) >> 16) & 255;
            if ((got > expected ? got-expected : expected-got) > 1 && bad++ < 24)
                std::fprintf(stderr, "sample mask %08x at %u,%u: got %u, expected %u\n", masks[k], x, y, got, expected);
        }
    }
    // Over a picture of 0x3C5A0F80 in every pixel: exclusive or, then blending source * ZERO + destination * second colour.
    reg(0x28C04, 0);
    reg(0x28440, F(8));
    const struct { uint32_t at, ctrl, blend, ps, in0, in1; } px[2] = {
        {0xC00, 0x660000, 0, ps, 0x3CA50F7F, 0xC3A50F7F},                                // ^ (0,1,0,1) and (1,1,0,1)
        {0x1000, 0xCC0100, 0x0F00 | (15u << 8), ps + 0x800, 0x3C2D0080, 0x3C2D0080}};     // * (1, 0.5, 0, 1)
    for (uint32_t k = 0; k < 2; k++) {
        for (uint32_t i = 0; i < 256; i++) bus.Write32(pixels + px[k].at + i * 4, 0x3C5A0F80);
        reg(0x28040, (pixels + px[k].at) >> 8);
        reg(0x28808, px[k].ctrl);
        reg(0x28780, px[k].blend & 0x1F00u);
        reg(0x28840, px[k].ps >> 8);
        if (!run(1, 3, 130 + k)) return 1;
        for (uint32_t x = 0; x < 12; x++) {
            const uint32_t got = bus.Read32(pixels + px[k].at + (5 * 16 + x) * 4);
            const uint32_t want = x % 4 > 1 ? 0x3C5A0F80u : x < 4 ? px[k].in0 : px[k].in1;
            if (got != want && bad++ < 24) std::fprintf(stderr, "%s: pixel %u is %08x, expected %08x\n", k ? "second colour" : "ROP3", x, got, want);
        }
    }
    // Stream-out without a geometry stage: a triangle strip of five vertices is recorded as three triangles, every
    // second one with its first two vertices exchanged (as the strip is drawn: an ASSUMPTION, see vk_draw.cpp), into
    // a buffer of its own whose offset is set to 0 by IT_STRMOUT_BUFFER_UPDATE.
    {
        constexpr uint32_t stream2 = stream + 0x800000;
        for (uint32_t i = 0; i < 16; i++) bus.Write32(stream2 + i * 16, 0);
        reg(0x28A40, 0);
        reg(0x28858, plain >> 8);
        reg(0x28808, 0xCC0000);
        reg(0x28840, ps >> 8);
        reg(0x28AB0, 1); reg(0x28B20, 1);
        reg(0x28AD0, 1000); reg(0x28AD4, 4); reg(0x28AD8, stream2 >> 8);
        emit(0xC0043400); emit(0u << 8); emit(0); emit(0); emit(0); emit(0); // IT_STRMOUT_BUFFER_UPDATE: buffer 0, offset 0
        if (!run(6, 5, 140)) return 1;
        const float want[10] = {0, 1, 2, 2, 1, 3, 2, 3, 4, 0};
        for (uint32_t i = 0; i < 10; i++) {
            const uint32_t u = __builtin_bswap32(bus.Read32(stream2 + i * 16)), w = __builtin_bswap32(bus.Read32(stream2 + i * 16 + 12));
            float x; std::memcpy(&x, &u, 4);
            if ((x != want[i] || w != (i < 9 ? F(1.0f) : 0u)) && bad++ < 40)
                std::fprintf(stderr, "plain stream-out: record %u has x %g w %08x, expected %g\n", i, x, w, want[i]);
        }
    }
    // Points whose size the vertex program gives (PA_CL_VS_OUT_CNTL.USE_VTX_POINT_SIZE): six pixels wide, then
    // clamped by PA_SU_POINT_MINMAX to four (half sizes, 12.4). Five points at the same place: a draw of fewer than
    // five vertices would be taken for a clear or a copy.
    reg(0x28AB0, 0);
    reg(0x28A40, 0);
    reg(0x28858, pointVs >> 8);
    reg(0x28840, ps >> 8);
    reg(0x28808, 0xCC0000);
    reg(0x28780, 0);
    reg(0x2881C, 1u << 16);
    reg(0x28A00, 0);
    const struct { uint32_t at, minmax, size; } pt[2] = {{0x1400, 0xFFFF0000u, 6}, {0x1800, 32u << 16, 4}};
    for (uint32_t k = 0; k < 2; k++) {
        for (uint32_t i = 0; i < 256; i++) bus.Write32(pixels + pt[k].at + i * 4, 0x11111111);
        reg(0x28040, (pixels + pt[k].at) >> 8);
        reg(0x28A04, pt[k].minmax);
        if (!run(1, 5, 141 + k)) return 1;
        for (uint32_t y = 0; y < 16; y++)
            for (uint32_t x = 0; x < 16; x++) {
                const uint32_t lo = 8u - pt[k].size / 2u, hi = 8u + pt[k].size / 2u;
                const uint32_t got = bus.Read32(pixels + pt[k].at + (y * 16 + x) * 4);
                const uint32_t want = (x >= lo && x < hi && y >= lo && y < hi) ? 0x000000FFu : 0x11111111u;
                if (got != want && bad++ < 48) std::fprintf(stderr, "point of size %u: pixel %u,%u is %08x, expected %08x\n", pt[k].size, x, y, got, want);
            }
    }
    // Pixel programs giving their own depth (export 61), drawn as points 16 pixels wide over a depth buffer of 1.0,
    // the test LESS: 0.75 (red) passes, 0.625 (green) passes, 0.875 (blue) fails: green. With the interpolated depth
    // (0.5 for all three) the picture would stay red.
    reg(0x28A04, 0xFFFF0000u);
    {
        Prog p;
        const uint32_t a = p.Here();
        p.Alu(0x19, 1, W, kOne, X, kZero, X);
        p.Alu(0x19, 2, X, kLit, X, kZero, X); p.Lit(F(16.0f));
        p.AluCf(a);
        p.Export(1, 60, 1);
        p.Export(1, 61, 2);
        p.Export(2, 0, 1, true);
        p.Write(pointVs + 0x800); // (another address: the translator knows a program by its address and first words)
    }
    reg(0x28858, (pointVs + 0x800) >> 8);
    for (uint32_t i = 0; i < 256; i++) bus.Write32(pixels + 0x1C00 + i * 4, 0);
    reg(0x28040, (pixels + 0x1C00) >> 8);
    reg(0x2800C, (ring + 0x30000) >> 8);              // DB_DEPTH_BASE
    reg(0x28000, (3 << 10) | 1);                      // DB_DEPTH_SIZE: 16x16
    reg(0x28010, 6);                                  // DB_DEPTH_INFO: DEPTH_32_FLOAT
    reg(0x28800, (1u << 1) | (1u << 2) | (1u << 4));  // DB_DEPTH_CONTROL: test and write, LESS
    for (uint32_t k = 0; k < 3; k++) {
        reg(0x28840, (depthPs + k * 0x800) >> 8);
        if (!run(1, 5, 143 + k)) return 1;
    }
    for (uint32_t i = 0; i < 256; i++) {
        const uint32_t got = bus.Read32(pixels + 0x1C00 + i * 4);
        if (got != 0x00FF00FFu && bad++ < 56) std::fprintf(stderr, "depth export: pixel %u,%u is %08x, expected 00ff00ff\n", i % 16, i / 16, got);
    }
    reg(0x28800, 0);
    reg(0x2800C, 0);
    if (bad) return 1;
    std::printf("geometry_check: picture, stream-out (with and without a geometry stage), multisampling and sample masks, ROP3, second colour, "
                "point sizes from the vertex program and depth from the pixel program as expected\n");
    return 0;
}
