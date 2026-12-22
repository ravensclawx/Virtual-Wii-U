// cmake --build build --target gpu_readback_check && build/gpu_readback_check
#include "debug/switches.h"
#include "console/memory.h"
#include "console/latte/latte.h"
#include "console/latte/gpu/gpu.h"
#include <cstdio>
#include <cstdlib>

int main() {
    debug::Set("gpu.sync");
    console::Bus bus;
    auto& gpu = bus.HW().Gpu();
    constexpr uint32_t ring = 0x10000000, fence = ring + 4096, pixels = ring + 8192;
    gpu.Write32(0xC100, ring >> 8);
    gpu.Write32(0xC104, 0x08000009);
    uint32_t pos = 0;
    auto emit = [&](uint32_t word) { bus.Write32(ring + 4 * pos++, word); };
    auto reg = [&](uint32_t addr, uint32_t value) { emit(addr / 4); emit(value); };

    // Clear two 16x16 linear RGBA8 buffers to opaque red, then issue a single fence.
    reg(0x28060, (3 << 10) | 1);
    reg(0x280A0, (1 << 8) | (26 << 2));
    reg(0x28238, 0xf);
    reg(0x30000, 0x3f800000);
    reg(0x3000c, 0x3f800000);
    for (uint32_t offset : {0u, 1024u}) {
        reg(0x28040, (pixels + offset) >> 8);
        emit(0xc0012d00); // DRAW_INDEX_AUTO
        emit(3);
        emit(2);
    }
    auto signalFence = [&](uint32_t value) {
        emit(0xc0044700); // EVENT_WRITE_EOP
        emit(0x514);
        emit(fence);
        emit(1u << 29);
        emit(value);
        emit(0);
        gpu.Write32(0xC114, pos);
        return bus.Read32(fence) == value;
    };
    if (!signalFence(123)) return 1;
    for (uint32_t i = 0; i < 2048; i += 4) {
        if (bus.Read32(pixels + i) != 0xff0000ff) {
            std::fprintf(stderr, "Unexpected pixel at +%u: %08x\n", i, bus.Read32(pixels + i));
            return 2;
        }
    }
    // A later fence without a new draw must leave CPU writes alone.
    bus.Write32(pixels, 0x12345678);
    if (!signalFence(124) || bus.Read32(pixels) != 0x12345678) return 3;

    // D32 fill with an unrelated colour buffer still bound. Reinterpret the
    // filled storage as RGBA8 and copy it into a padded red destination.
    constexpr uint32_t src = pixels + 4096, dst = src + 4096, shader = dst + 4096;
    auto draw = [&] { emit(0xc0012d00); emit(4); emit(2); };
    reg(0x8958, 0x11);
    reg(0x28040, src >> 8);
    draw(); // seed source red
    reg(0x28040, dst >> 8);
    reg(0x28060, (7 << 10) | 3); // 32x16
    draw();
    auto quad = [&](uint32_t right) {
        emit(0xc0106a00); // SET_ALU_CONST, VS constants 0..3
        emit(1024);
        for (int i = 0; i < 4; ++i) {
            emit((i == 1 || i == 2) ? right : 0);
            emit(i >= 2 ? 0x41800000 : 0);
            emit(0);
            emit(0x3f800000);
        }
    };
    reg(0x28000, (3 << 10) | 1); // 16x16
    reg(0x2800c, src >> 8);
    reg(0x28010, 0x20006);
    reg(0x28800, 0x76); // ALWAYS, depth write
    reg(0x28238, 0);
    reg(0x280a0, 0);
    quad(0x41800000);
    draw();
    reg(0x28800, 0);
    reg(0x28238, 15);
    reg(0x280a0, (4 << 8) | (26 << 2));
    reg(0x38000, (15 << 19) | (1 << 8));
    reg(0x38004, (26u << 26) | 15);
    reg(0x38008, src >> 8);
    bus.Write32(shader + 4, 0x00008000); // CF_TEX, little endian
    reg(0x28840, shader >> 8);
    quad(0x41c00000); // 24 visible pixels in a 32-pixel row
    draw();
    // Copy the entire padded attachment to a linear surface for inspection.
    reg(0x38000, (31 << 19) | (3 << 8));
    reg(0x38008, dst >> 8);
    reg(0x28040, (dst + 8192) >> 8);
    reg(0x280a0, (1 << 8) | (26 << 2));
    quad(0x42000000);
    draw();
    if (!signalFence(125)) return 4;
    for (uint32_t i = 0; i < 32 * 16; ++i) {
        const uint32_t value = bus.Read32(dst + 8192 + i * 4);
        if (value != (i % 32 < 24 ? 0u : 0xff0000ffu)) {
            std::fprintf(stderr, "Depth alias or blit extent mismatch at pixel %u: %08x\n", i, value);
            return 5;
        }
    }

    // IT_MEM_SEMAPHORE (0x39): 64-bit little-endian signal (+1) and wait (-1) in RAM.
    constexpr uint32_t sem = fence + 8;
    bus.Write32(sem, 0x00000000u);
    bus.Write32(sem + 4, 0x00000030u);
    auto semaphore = [&](uint32_t ctrl) {
        emit(0xc0013900); // PACKET3(IT_MEM_SEMAPHORE, 1)
        emit(sem);
        emit(ctrl);
        gpu.Write32(0xC114, pos);
    };
    semaphore(0xc0001000u); // SEM_SEL_SIGNAL (+1)
    semaphore(0xc0001000u); // SEM_SEL_SIGNAL (+1)
    if (bus.Read32(sem) != 0x02000000u || bus.Read32(sem + 4) != 0x00000030u) {
        std::fprintf(stderr, "Semaphore signal mismatch: %08x %08x\n", bus.Read32(sem), bus.Read32(sem + 4));
        return 6;
    }
    semaphore(0xe0000000u); // SEM_SEL_WAIT (-1)
    if (bus.Read32(sem) != 0x01000000u || bus.Read32(sem + 4) != 0x00000030u) {
        std::fprintf(stderr, "Semaphore wait mismatch: %08x %08x\n", bus.Read32(sem), bus.Read32(sem + 4));
        return 7;
    }
    // Carry across the low 32-bit little-endian word into the high word.
    bus.Write32(sem, 0xffffffffu);
    bus.Write32(sem + 4, 0x00000000u);
    semaphore(0xc0001000u);
    if (bus.Read32(sem) != 0x00000000u || bus.Read32(sem + 4) != 0x01000000u) {
        std::fprintf(stderr, "Semaphore 64-bit carry mismatch: %08x %08x\n", bus.Read32(sem), bus.Read32(sem + 4));
        return 8;
    }
}
