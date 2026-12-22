// Wii compatibility bus transactions. No firmware, keys, or dumps required.
#include "console/memory.h"
#include "console/idle.h"
#include "cpu/powerpc/cpu.h"
#include <array>
#include <memory>
#include <cstdlib>
#include "console/latte/latte.h"
#include <chrono>
#include <thread>
#include <vector>
#include <cstdio>
#include <filesystem>
#include "console/disc_drive.h"

int main() {
    console::Bus bus;
    auto& hw = bus.HW();
    bus.Write32(0x01800000, 0x1234);
    bus.Write32(0x01000000, 0x5678);
    hw.Write32(0x0D8005B4, 1);
    if (bus.Read32(0x01000000) != 0x1234 || bus.GetPhysPtr(0x00FFFFFC, 8)) return 8;
    bus.Write16(0x0D8B4228, 0x0005);
    if (bus.Read16(0x0D8B422A) != 5) return 10;
    bus.Write16(0x0D8B4228, 0);
    if (bus.Read16(0x0D8B422A)) return 11;
    bus.Write32(0xFFFE0000, 0xABCDEF);
    if (bus.Read32(0x0D410000) != 0xABCDEF) return 12;
    // Wii IOS can probe the drive through its ARM mirror, including
    // when the slot has no disc. The two register windows share state.
    constexpr uint32_t di = 0x0D806000;
    if (hw.Read32(di+4) != 1) return 64;
    hw.Write32(0x0D80003C, 1u << 18);
    hw.Write32(di, 0x0A);
    hw.Write32(di+8, 0x12000000);
    hw.Write32(di+20, 0x2400);
    hw.Write32(di+24, 32);
    hw.Write32(di+28, 3);
    if (!hw.HasPendingIRQ() || hw.Read32(0x0D006000) != 0x1A ||
        hw.Read32(di+24) || hw.Read32(di+28) != 2 || bus.Read32(0x2400) != 0x00020004) return 65;
    hw.Write32(di, 0x1A);
    hw.Write32(0x0D800038, 1u << 18);
    if (hw.HasPendingIRQ()) return 66;
    hw.Write32(di+24, 64);
    hw.Write32(di+28, 3);
    if (hw.Read32(di) != 14 || !hw.HasPendingIRQ()) return 67;
    hw.Write32(di, 4);
    hw.Write32(0x0D800038, 1u << 18);

    // A Wii disc in the drive: a plain image, told by its magic word, read in the Wii's units of four bytes.
    {
        const auto file = (std::filesystem::temp_directory_path() / "vwii_check_disc.iso").string();
        std::vector<uint8_t> image(0x1000, 0);
        std::memcpy(image.data(), "RVWE00", 6);
        image[0x18] = 0x5D; image[0x19] = 0x1C; image[0x1A] = 0x9E; image[0x1B] = 0xA3;
        image[0x804] = 0x77;
        FILE* f = std::fopen(file.c_str(), "wb");
        if (!f || std::fwrite(image.data(), 1, image.size(), f) != image.size()) return 100;
        std::fclose(f);
        console::DiscDrive drive;
        console::TheDiscSlot().Insert(file);
        if (!drive.SlotChanged() || !drive.DiscIn()) return 101;
        console::DiscDrive::Request rq;
        rq.ata = 0xA0; rq.cdb[0] = 0x03; rq.room = 32;
        if (drive.Command(rq).data[18] != 2) return 102;
        rq = {}; rq.ata = 0xA0; rq.cdb[0] = 0xE8; rq.cdb[3] = 0x40; rq.cdb[11] = 0x20; rq.room = 32;
        auto answer = drive.Command(rq);
        if (answer.data.size() != 32 || answer.data[0] != 'R' || answer.data[0x1B] != 0xA3) return 103;
        rq = {}; rq.ata = 0xA0; rq.cdb[0] = 0xE8; rq.cdb[6] = 0x02; rq.cdb[7] = 0x01; rq.cdb[11] = 4; rq.room = 4;
        answer = drive.Command(rq);
        if (answer.data.size() != 4 || answer.data[0] != 0x77) return 104;
        rq = {}; rq.ata = 0xA0; rq.cdb[0] = 0xED; rq.room = 32;
        if (drive.Command(rq).data.size() != 32) return 105;
        rq = {}; rq.ata = 0xA0; rq.cdb[0] = 0xE8; rq.cdb[6] = 0x04; rq.cdb[11] = 4; rq.room = 4;
        if (!(drive.Command(rq).status & 1) || drive.LastSense() != 0x052100) return 106;
        console::TheDiscSlot().Eject();
        drive.SlotChanged();
        std::filesystem::remove(file);
        if (drive.DiscIn()) return 107;
    }

    // DMAU selects physical RAM outside the active BAT mappings. Translating
    // that address as an effective address would fault in both directions.
    {
        auto core = std::make_unique<espresso::EspressoCore>(bus, 1);
        core->msr = espresso::MSR_DR;
        core->dbatU[0] = 0xE0000002;
        core->dbatL[0] = 0xE0000002;
        auto writeSpr = [&](unsigned n, uint32_t value) {
            core->gpr[6] = value;
            core->ExecInsn(0x7C0003A6u | (6 << 21) | ((n & 31) << 16) | ((n >> 5) << 11));
        };
        bus.Write32(0x3000, 0x10203040);
        writeSpr(922, 0x3000);
        writeSpr(923, 0xE0000016);
        if (bus.PpcRead32(0xE0000000) != 0x10203040 || core->dar) return 89;
        bus.PpcWrite16(0xE0000002, 0xABCD);
        writeSpr(922, 0x3020);
        writeSpr(923, 0xE0000006);
        if (bus.Read32(0x3020) != 0x1020ABCD || core->dar) return 90;
    }

    // Poll throttling is valid only when the entire loop leaves the
    // register file unchanged. A store to the polled word wakes it.
    {
        auto core = std::make_unique<espresso::EspressoCore>(bus, 1);
        core->pc = 0x7000;
        core->msr = espresso::MSR_EE;
        core->gpr[13] = 0x2800;
        core->cr = 0x20000000;
        bus.Write32(0x7000, 0x800D0004);
        bus.Write32(0x7004, 0x2C000000);
        bus.Write32(0x7008, 0x4182FFF8);
        if (!console::idle::CoreWaits(core.get(), hw, 1)) return 68;
        bus.Write32(0x2804, 1);
        if (console::idle::CoreWaits(core.get(), hw, 1)) return 69;
        bus.Write32(0x2804, 0);
        core->gpr[0] = 1;
        if (console::idle::CoreWaits(core.get(), hw, 1)) return 70;
    }

    // IOS resets NAND, acknowledges the controller in its interrupt
    // handler and then checks completion status in the filesystem thread.
    constexpr uint32_t nand = 0x0D010000;
    hw.Write32(0x0D80003C, 2);
    hw.Write32(nand, 0xC0FF8000);
    if (!hw.HasPendingIRQ() || (hw.Read32(nand) & 0xA0000000)) return 17;
    hw.Write32(nand, 0x7FFFFFFF);
    hw.Write32(0x0D800038, 2);
    if (hw.HasPendingIRQ() || (hw.Read32(nand) & 0xA0000000)) return 18;

    hw.Write32(nand + 0x10, 0x10001000);
    hw.Write32(nand, 0);
    hw.Write32(nand, 0x81902040);
    if (bus.Read32(0x10001000) != 0xECDC1095 || hw.HasPendingIRQ()) return 19;

    constexpr uint32_t arbStatus = 0x0D80018C;
    hw.Write32(arbStatus, 0x1C00);
    hw.Write32(0x0D800188, 0x02000000);
    hw.Write32(0x0D800124, 0x280);
    if (hw.Read32(arbStatus) != 0x1C00) return 20;
    hw.Write32(0x0D800134, 0x400);
    if (hw.Read32(arbStatus) != 0x1C09) return 21;
    hw.Write32(0x0D800188, 0x02010000);
    if (hw.Read32(arbStatus) != 0x1C00) return 22;

    constexpr uint32_t dsp = 0x0C005000;
    bus.Write16(dsp + 10, 0x805);
    if (bus.Read16(dsp + 4) & 0x8000) return 23;
    bus.Write16(dsp + 10, 0x800);
    if (bus.Read16(dsp + 4) != 0x8071 || bus.Read16(dsp + 4) != 0x8071 ||
        bus.Read16(dsp + 6) != 0xFEED || (bus.Read16(dsp + 4) & 0x8000)) return 24;
    bus.Write16(dsp + 10, 0x44);
    hw.Write32(0x0C003004, 0x40);
    bus.Write32(dsp + 0x20, 0x01000000);
    bus.Write32(dsp + 0x24, 0x1000);
    bus.Write32(dsp + 0x28, 32);
    if (bus.Read32(0x10001000) != 0x1234 || !hw.HasPpcPendingIRQ(1) ||
        bus.Read32(dsp + 0x24) != 0x1020 || !(bus.Read16(dsp + 10) & 0x20)) return 25;
    bus.Write16(dsp + 10, 0x64);
    bus.Write32(dsp + 0x20, 0x2000);
    bus.Write32(dsp + 0x24, 0x1000);
    bus.Write16(dsp + 0x28, 0x8000);
    if (hw.HasPpcPendingIRQ(1) || bus.Read32(0x2000)) return 26;
    bus.Write16(dsp + 0x2A, 32);
    if (bus.Read32(0x2000) != 0x1234 || !hw.HasPpcPendingIRQ(1)) return 27;
    bus.Write16(dsp + 10, 0x24);

    // Send a tiny task using a cached Wii pointer, as in the IOS boot.
    // Write the mailbox, then spin until the CPU resets the DSP.
    bus.Write32(0x01003000, 0x16FC1234);
    bus.Write32(0x01003004, 0x16FD5678);
    bus.Write32(0x01003008, 0x029F0004);
    auto mail = [&](uint32_t value) {
        bus.Write16(dsp, uint16_t(value >> 16));
        bus.Write16(dsp + 2, uint16_t(value));
    };
    mail(0x80F3A001); mail(0x81003000);
    mail(0x80F3A002); mail(12);
    mail(0x80F3D001); mail(0);
    bus.Write16(dsp + 10, 0);
    const auto timeout = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (!(bus.Read16(dsp + 4) & 0x8000) && std::chrono::steady_clock::now() < timeout)
        std::this_thread::yield();
    if (bus.Read16(dsp + 4) != 0x9234 || bus.Read16(dsp + 6) != 0x5678) return 40;
    bus.Write16(dsp + 10, 5);

    // Fetch the unity tap of phase zero through the Wii DSP data bus.
    bus.Write32(0x01003000, 0x00C01001); // LR AR0, 0x1001
    bus.Write32(0x01003004, 0x00E0FFFD); // SR mailbox low, AR0
    mail(0x80F3A001); mail(0x81003000);
    mail(0x80F3A002); mail(12);
    mail(0x80F3D001); mail(0);
    bus.Write16(dsp + 10, 0);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (!(bus.Read16(dsp + 4) & 0x8000) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    if (bus.Read16(dsp + 6) != 0x7FFF) return 81;
    bus.Write16(dsp + 10, 5);

    {
        console::DspInterface audio(bus);
        bus.Write32(0x6000, 0x0123FEDC);
        audio.Write32(dsp + 0x30, 0x6000);
        audio.Write32(dsp + 0x34, 0x8012);
        bool heard = false;
        audio.periodDone = [&](const auto& tv, int channels, const auto&) {
            heard = channels == 2 && tv[0] == 1 && tv[1] == 0x23 && tv[2] == 0xFE && tv[3] == 0xDC;
        };
        audio.Tick(5696);
        if (!heard) return 46;

        // Two periods at 32 kHz consume exactly 192 source frames. A ramp
        // crosses the period boundary and checks both signed stereo lanes.
        audio.Write32(dsp + 0x34, 0);
        audio.Write32(dsp + 8, 8);
        for (int i = 0; i < 192; ++i)
            bus.Write32(0x6000 + i * 4, (uint32_t(i * 120) << 16) | uint16_t(-i * 120));
        audio.SetWiiDmaRate32(true);
        audio.Write32(dsp + 0x34, 0x8018);
        int frames = 0;
        bool clean = true;
        audio.periodDone = [&](const auto& tv, int channels, const auto& pad) {
            for (int i = 0; i < 144; ++i, ++frames) {
                const auto* p = tv.data() + i * 4;
                const int expected = (frames - 18) * 80;
                if (frames >= 36 && (channels != 2 || p[0] != pad[i * 4] ||
                    std::abs(int16_t(p[0] * 256 + p[1]) - expected) > 1 ||
                    std::abs(int16_t(p[2] * 256 + p[3]) + expected) > 1)) clean = false;
            }
        };
        audio.Tick(5696);
        if ((audio.Read32(dsp + 8) & 8) || audio.Read32(dsp + 0x38) != (12u << 16)) return 82;
        audio.Tick(5696);
        if (!(audio.Read32(dsp + 8) & 8) || !clean || frames != 288) return 83;
    }

    // NTSC field boundary at line 263, pixel 430. Compare by crossing,
    // even when one scheduler slice spans the exact beam position.
    constexpr uint32_t vi = 0x0C002000;
    hw.Write32(vi + 4, 429);
    hw.Write32(vi + 12, 0x000501F6);
    hw.Write32(vi + 16, 0x000401F7);
    hw.Write32(vi + 48, 0x110701AE);
    hw.Write32(vi + 52, 0x10010001);
    hw.Write32(0x0C003004, 0x100);
    hw.Write32(vi, 0x00060001);
    hw.Tick(31672);
    if (hw.HasPpcPendingIRQ(1) || bus.Read16(vi + 44) != 263) return 31;
    hw.Tick(1);
    if (!hw.HasPpcPendingIRQ(1) || !(hw.Read32(vi + 48) & 0x80000000)) return 32;
    bus.Write16(vi + 48, 0x1107);
    if (hw.HasPpcPendingIRQ(1)) return 33;
    hw.Tick(31672);
    if (!(hw.Read32(vi + 52) & 0x80000000)) return 34;
    if (hw.WiiRefreshes() != 1) return 62;
    hw.Write32(vi, 2);
    if (hw.HasPpcPendingIRQ(1)) return 35;

    // Two interleaved fields, with the top-left pair black then white.
    hw.Write32(vi + 0x1C, 0x10000180);
    hw.Write32(vi + 0x24, 0x181);
    hw.Write32(vi + 0x48, 0x01020000);
    hw.Write32(vi, 0x00160001);
    bus.Write32(0x3000, 0x1080EB80);
    bus.Write32(0x3020, 0xEB801080);
    std::vector<uint8_t> pixels;
    uint32_t w = 0, h = 0;
    if (!hw.VideoInterface().Picture(bus, pixels, w, h) || w != 16 || h != 2 ||
        pixels[0] || pixels[3] != 255 || pixels[4] != 255 || pixels[64] != 255 || pixels[68]) return 36;
    if (hw.WiiRefreshes() != 1) return 62;
    hw.Write32(vi, 2);

    // Gather mixed-width stores. A finish split over two bursts must
    // wait for the second burst and the preceding framebuffer copy.
    constexpr uint32_t fifo = 0x0C008000;
    hw.Write32(0x0C00300C, 0x8000);
    hw.Write32(0x0C003010, 0x803C);
    hw.Write32(0x0C003014, 0x8000);
    for (int i = 0; i < 8; ++i) bus.Write32(0x0C008000, 0x98FFFFFF);
    if (bus.Read32(0x8000) != 0x98FFFFFF) return 79;
    bus.Write16(0x0C008000, 0xFFFF); // incomplete burst in the old pipe
    hw.Write32(0x0C003014, 0x8000);
    bus.Write16(0x0C000002, 0x15);
    hw.Write32(0x0C003004, 0x400);
    bus.Write16(0x0C00100A, 2);
    auto bp = [&](uint32_t word) {
        bus.Write8(fifo, 0x61);
        bus.Write32(fifo, word);
    };
    bp(0x4A00000F);
    bp(0x4D000001);
    bp(0x4B000200);
    bp(0x52004000);
    for (int i = 0; i < 5; ++i) bus.Write16(fifo, 0);
    bp(0x45000002);
    if (hw.HasPpcPendingIRQ(1) || bus.Read32(0x4000) != 0x10801080 ||
        hw.Read32(0x0C003014) != 0x8020 || bus.Read16(0x801E) != 0x6145) return 41;
    for (int i = 0; i < 29; ++i) bus.Write8(fifo, 0);
    if (!hw.HasPpcPendingIRQ(1) || hw.Read32(0x0C003014) != 0x8000) return 42;
    bus.Write16(0x0C00100A, 10);
    if (hw.HasPpcPendingIRQ(1)) return 43;

    // A display list issues a finish and returns to the next FIFO command.
    bus.Write32(0x7100, 0x61450000);
    bus.Write8(0x7104, 2);
    for (int i = 5; i < 32; ++i) bus.Write8(0x7100+i, 0);
    bus.Write8(fifo, 0x40);
    bus.Write32(fifo, 0x7100);
    bus.Write32(fifo, 32);
    for (int i = 9; i < 32; ++i) bus.Write8(fifo, 0);
    if (!hw.HasPpcPendingIRQ(1)) return 80;
    bus.Write16(0x0C00100A, 10);

    // Abandon a split command and an unfinished gather burst. Bytes
    // arriving during abort cannot issue a finish or poison the next FIFO.
    for (int i = 0; i < 31; ++i) bus.Write8(fifo, 0);
    bus.Write8(fifo, 0x10);
    bus.Write16(fifo, 0xFFFF);
    hw.Write32(0x0C003018, 1);
    bp(0x45000002);
    for (int i = 5; i < 32; ++i) bus.Write8(fifo, 0);
    if (hw.HasPpcPendingIRQ(1) || hw.Read32(0x0C003018) != 1) return 103;
    hw.Write32(0x0C003018, 0);
    bp(0x45000002);
    for (int i = 5; i < 32; ++i) bus.Write8(fifo, 0);
    if (!hw.HasPpcPendingIRQ(1)) return 104;
    bus.Write16(0x0C00100A, 10);

    // Draw a 16x1 red quad from direct floats. The output is packed
    // YCbCr with shared chroma and limited-range luma.
    auto cp = [&](uint8_t index, uint32_t value) {
        bus.Write8(fifo, 8);
        bus.Write8(fifo, index);
        bus.Write32(fifo, value);
    };
    auto xf = [&](uint32_t index, uint32_t value) {
        bus.Write8(fifo, 0x10);
        bus.Write32(fifo, index);
        bus.Write32(fifo, value);
    };
    cp(0x50, 0x200);
    cp(0x70, 9);
    constexpr uint32_t one = 0x3F800000, bias = 0x43AB0000;
    bus.Write32(0x7204, one);
    cp(0xAC, 0x7200);
    cp(0xBC, 4);
    bus.Write8(fifo, 0x20);
    bus.Write32(fifo, 0x00010000);
    for (auto index : {5, 0x101A, 0x101B, 0x1020, 0x1022}) xf(index, one);
    xf(0x101D, bias);
    xf(0x101E, bias);
    xf(0x1026, 1);
    xf(0x100C, 0xFF0000FF);
    bp(0x20156156);
    bp(0x21165156);
    bp(0x41000008);
    bp(0xC008FFFA);
    bp(0xC108FFD0);
    // Layouts can park a widget millions of pixels offscreen. The
    // following visible rectangle and finish must still execute.
    auto solid = [&] {
        bus.Write8(fifo, 0x80);
        bus.Write16(fifo, 4);
        for (int i = 0; i < 4; ++i) {
            bus.Write32(fifo, i == 1 || i == 2 ? 0x41800000 : 0);
            bus.Write32(fifo, i >= 2 ? one : 0);
            bus.Write32(fifo, 0);
        }
    };
    xf(3, 0xCA400000);
    solid();
    xf(3, 0);
    solid();
    // The RGB material is green but the alpha stage outputs zero.
    // Standard blending must preserve the previous red rectangle.
    xf(0x100C, 0x00FF00FF);
    bp(0xC108FFF0);
    bp(0x410004A9);
    solid();
    xf(0x100C, 0xFF0000FF);
    bp(0x52004000);
    bp(0x45000002);
    for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
    if (!hw.HasPpcPendingIRQ(1) || bus.Read32(0x4000) != 0x525A52F0) return 44;
    bus.Write16(0x0C00100A, 10);

    // Raster swap table 1 maps RGBA to BGRA. A single burst-spanning
    // command draws two adjacent rectangles, both of which must be blue.
    bp(0xF8000006);
    bp(0xF900000C);
    bp(0xC108FFD1);
    bp(0x41000008);
    bus.Write8(fifo, 0x80);
    bus.Write16(fifo, 8);
    for (unsigned i = 0; i < 8; ++i) {
        const bool right = i%4 == 1 || i%4 == 2;
        bus.Write32(fifo, i < 4 ? (right ? 0x41000000 : 0) : (right ? 0x41800000 : 0x41000000));
        bus.Write32(fifo, i%4 >= 2 ? one : 0);
        bus.Write32(fifo, 0);
    }
    bp(0x52004000);
    for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
    if (bus.Read8(0x4000) != 41 || bus.Read8(0x401E) != 41) return 111;
    bp(0xC108FFD0);
    solid();
    bp(0x410004A9);
    bp(0xC108FFF0);

    // Two I4 tiles. White at half opacity over red on the left,
    // transparent on the right. A constant-color write must leave
    // the ordinary TEV register bank intact.
    cp(0x50, 0x2200);
    cp(0x60, 1);
    cp(0x70, 0x41377008);
    bp(0x00000411);
    bp(0x28000040);
    bp(0x4100F4BD);
    bp(0x8800000F);
    bp(0x94000280);
    bp(0xC008248F);
    bp(0xC1082A70);
    bp(0xC208F0AF);
    bp(0xC308E2F0);
    bp(0xE40FF0FF);
    bp(0xE50FF0FF);
    bp(0xE4800000);
    bus.Write32(0x5000, 0xFFFFFFFF);
    bus.Write32(0x5020, 0);
    bus.Write8(fifo, 0x80);
    bus.Write16(fifo, 4);
    for (int i = 0; i < 4; ++i) {
        const bool right = i == 1 || i == 2;
        bus.Write32(fifo, right ? 0x41800000 : 0);
        bus.Write32(fifo, i >= 2 ? one : 0);
        bus.Write32(fifo, 0xFFFFFF80);
        bus.Write32(fifo, right ? one : 0);
        bus.Write32(fifo, i >= 2 ? one : 0);
    }
    bp(0x52004000);
    bp(0x45000002);
    for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
    if (!hw.HasPpcPendingIRQ(1) || bus.Read8(0x4000) != 159 ||
        bus.Read32(0x4010) != 0x525A52F0) return 45;
    bus.Write16(0x0C00100A, 10);

    // A quarter turn maps the U axis to Y and V to negative X.
    // The first four I4 rows are white. Only the right half changes.
    bp(0x00000011);
    bp(0x28000040);
    bp(0x88001C07);
    bp(0xC008FFF2);
    bp(0xC108E670);
    bp(0xE20FF0FF);
    bp(0xE30FF0FF);
    for (int i = 0; i < 8; ++i) bus.Write32(0x5000 + 4*i, i < 4 ? 0xFFFFFFFF : 0);
    bus.Write8(fifo, 0x80);
    bus.Write16(fifo, 4);
    for (int i = 0; i < 4; ++i) {
        const bool bottom = i == 1 || i == 2;
        bus.Write32(fifo, i < 2 ? 0x41800000 : 0);
        bus.Write32(fifo, bottom ? one : 0);
        bus.Write32(fifo, 0xFFFFFFFF);
        bus.Write32(fifo, bottom ? one : 0);
        bus.Write32(fifo, i >= 2 ? one : 0);
    }
    bp(0x52004000);
    bp(0x45000002);
    for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
    if (!hw.HasPpcPendingIRQ(1) || bus.Read8(0x4000) != 159 ||
        bus.Read32(0x4010) != 0xEB80EB80) return 55;
    bus.Write16(0x0C00100A, 10);

    // Three independent texture paths. RGBA8 stores alpha and red in
    // the first plane, then green and blue. IA4 takes fixed-point ST
    // and uses the upper nibble for coverage. Each CMPR sub-block
    // selects the red endpoint from a pair of RGB565 values.
    for (unsigned format : {6u, 2u, 14u}) {
        const bool font = format == 2;
        cp(0x50, font ? 0x2200 : 0x200);
        cp(0x70, font ? 0x5EB77009 : 0x41377008);
        bp(font ? 0x00000411 : 0x00000011);
        bp(format == 14 ? 0x88E01C07 : font ? 0x88201C07 : 0x88600C03);
        bp(0xC008248F);
        bp(0xC1082A70);
        bp(0xE2000000);
        bp(0xE3000000);
        for (int i = 0; i < 16; ++i) {
            const uint32_t block = (i & 1) ? 0x55555555 : 0x0000F800;
            bus.Write32(0x5000 + 4*i, format == 14 ? block : font ? 0xF0F0F0F0 : i < 8 ? 0xFFFFFFFF : 0);
        }
        bus.Write8(fifo, 0x80);
        bus.Write16(fifo, 4);
        for (int i = 0; i < 4; ++i) {
            const bool right = i == 1 || i == 2;
            bus.Write32(fifo, right ? 0x41800000 : 0);
            bus.Write32(fifo, i >= 2 ? one : 0);
            if (font) {
                bus.Write32(fifo, 0);
                bus.Write32(fifo, 0xFFFFFFFF);
                bus.Write16(fifo, right ? 0x8000 : 0);
                bus.Write16(fifo, i >= 2 ? 0x8000 : 0);
            } else {
                bus.Write32(fifo, right ? one : 0);
                bus.Write32(fifo, i >= 2 ? one : 0);
            }
        }
        bp(0x52004000);
        bp(0x45000002);
        for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
        if (!hw.HasPpcPendingIRQ(1) || bus.Read32(0x4000) !=
            (font ? 0x10801080u : 0x525A52F0u)) return format == 14 ? 59 : font ? 57 : 56;
        bus.Write16(0x0C00100A, 10);
    }

    // Three I4 texture coordinates, with a distinct red contribution
    // from the second texture and green from the third.
    cp(0x70, 0x41377008);
    cp(0x50, 0x2200);
    cp(0x60, 0x15);
    bp(0x00000813);
    bp(0x28049040);
    bp(0x29000052);
    bp(0xF70000CE);
    bp(0xC108FFA0);
    bp(0xC208F680);
    bp(0xC308FF80);
    bp(0xC408FE80);
    bp(0xC508FF80);
    bp(0xE60FF0FF);
    bp(0xE7000000);
    bp(0xE0800000);
    bp(0xE18FF000);
    for (unsigned unit = 0; unit < 3; ++unit) {
        bp(0x88001C07 + (unit << 24));
        bp(0x94000280 + (unit << 24) + unit);
        for (unsigned i = 0; i < 8; ++i)
            bus.Write32(0x5000 + unit*32 + 4*i, unit ? 0xFFFFFFFF : 0);
    }
    // Each accelerated texture equation must agree with the general
    // stage evaluator. Changing an unused raster selector on stage zero
    // forces that evaluator without altering any inputs.
    auto compareStages = [&](unsigned count, unsigned rgb, unsigned alpha,
                             unsigned nextRgb = 0, unsigned nextAlpha = 0) {
        bp(0x00000013 | ((count-1)<<10));
        bp(0xC0000000 | rgb);
        bp(0xC2000000 | nextRgb);
        bp(0xC3000000 | nextAlpha);
        auto draw = [&](unsigned selector) {
            bp(0xC1000000 | alpha | selector);
            bus.Write8(fifo, 0x80);
            bus.Write16(fifo, 4);
            for (unsigned i = 0; i < 4; ++i) {
                const bool right = i == 1 || i == 2;
                bus.Write32(fifo, right ? 0x41800000 : 0);
                bus.Write32(fifo, i >= 2 ? one : 0);
                bus.Write32(fifo, right ? 0xFF000040 : 0x00FF00E0);
                for (int j = 0; j < 3; ++j) {
                    bus.Write32(fifo, right ? one : 0);
                    bus.Write32(fifo, i >= 2 ? one : 0);
                }
            }
            bp(0x52000860);
            for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
            return std::array{bus.Read32(0x6000), bus.Read32(0x6020),
                              bus.Read32(0x60C4), bus.Read32(0x60E4)};
        };
        const auto fast = draw(0);
        return fast == draw(1) && fast != std::array<uint32_t,4>{};
    };
    bp(0x43000001);
    bp(0x41000018);
    bp(0x4D000008);
    bp(0x4B000300);
    bp(0xF6010004);
    for (unsigned i = 0; i < 8; ++i) {
        bus.Write32(0x5000 + 4*i, 0x37AF005C);
        bus.Write32(0x5020 + 4*i, 0x729DE3B2);
    }
    if (!compareStages(1, 0x08248F, 0x08FFA0) ||
        !compareStages(1, 0x00FFF4, 0x002A70) ||
        !compareStages(2, 0x08FFFF, 0x08FFC0, 0x08248F, 0x08FF80) ||
        !compareStages(2, 0xC0F8CF, 0x002A70, 0x0868EF, 0x08E2F0) ||
        !compareStages(3, 0x08248F, 0x08FFA0, 0x08F680, 0x08FF80)) return 121;
    bp(0x80000010);
    bp(0x81000010);
    bp(0x82000010);
    bp(0xE20C0030);
    bp(0xE3050080);
    if (!compareStages(1, 0x08F28F, 0x08E670) ||
        !compareStages(2, 0x08428F, 0x08BFF0, 0x08F680, 0x08BFF0) ||
        !compareStages(3, 0x08248F, 0x08FFA0, 0x08F680, 0x08FF80)) return 122;
    bp(0x28040040);
    bp(0x29000040);
    bp(0x2A049000);
    bp(0xF6010004);
    bp(0xF700004E);
    bp(0xF8000006);
    bp(0xC4888E4F);
    bp(0xC5081FF0);
    bp(0xC688CF64);
    bp(0xC7081FF0);
    bp(0xC89AF44F);
    bp(0xC9081FF0);
    bp(0xCA08E84F);
    bp(0xCB081FF0);
    if (!compareStages(6, 0xB38ECF, 0x002A70, 0xC8E84F, 0x081FF0)) return 123;
    bp(0xE2000000);
    bp(0xE3000000);
    bp(0x80000000);
    bp(0x81000000);
    bp(0x82000000);
    bp(0x28049040);
    bp(0x29000052);
    bp(0xF70000CE);
    bp(0xC008248F);
    bp(0xC208F680);
    bp(0xC308FF80);
    bp(0xC408FE80);
    bp(0xC508FF80);
    bp(0x4D000001);
    bp(0x4B000200);
    bp(0x43000000);
    bp(0x4100F4BD);
    bp(0xF6000004);
    bp(0xC108FFA0);
    bp(0x00000813);
    for (unsigned i = 0; i < 8; ++i) {
        bus.Write32(0x5000 + 4*i, 0);
        bus.Write32(0x5020 + 4*i, 0xFFFFFFFF);
    }
    bus.Write8(fifo, 0x80);
    bus.Write16(fifo, 4);
    for (int i = 0; i < 4; ++i) {
        const bool right = i == 1 || i == 2;
        bus.Write32(fifo, right ? 0x41800000 : 0);
        bus.Write32(fifo, i >= 2 ? one : 0);
        bus.Write32(fifo, 0xFFFFFFFF);
        for (int j = 0; j < 3; ++j) {
            bus.Write32(fifo, right ? one : 0);
            bus.Write32(fifo, i >= 2 ? one : 0);
        }
    }
    bp(0x52004000);
    bp(0x45000002);
    for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
    if (!hw.HasPpcPendingIRQ(1) || bus.Read8(0x4000) != 210) return 58;
    bus.Write16(0x0C00100A, 10);

    // Both texture generators read ST0. The second I4 texture
    // controls alpha, so the transparent half must stay yellow.
    cp(0x60, 1);
    cp(0x30, (60u << 6) | (60u << 12));
    xf(0x1040, 0x280);
    xf(0x1041, 0x280);
    bp(0x00000412);
    bp(0xC008248F);
    bp(0xC108FFF0);
    bp(0xC208F08F);
    bp(0xC308E670);
    bp(0xE20FF000);
    bp(0xE3000000);
    for (unsigned i = 0; i < 8; ++i) bus.Write32(0x5020 + 4*i, 0x0000FFFF);
    bus.Write8(fifo, 0x80);
    bus.Write16(fifo, 4);
    for (int i = 0; i < 4; ++i) {
        const bool right = i == 1 || i == 2;
        bus.Write32(fifo, right ? 0x41800000 : 0);
        bus.Write32(fifo, i >= 2 ? one : 0);
        bus.Write32(fifo, 0xFFFFFFFF);
        bus.Write32(fifo, right ? one : 0);
        bus.Write32(fifo, i >= 2 ? one : 0);
    }
    bp(0x52004000);
    bp(0x45000002);
    for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
    if (!hw.HasPpcPendingIRQ(1) || bus.Read8(0x4000) != 210 ||
        bus.Read8(0x4010) != 16) return 60;
    bus.Write16(0x0C00100A, 10);

    // A transition switches between 14-byte XYZ/ST vertices and
    // 16-byte XYZ/RGBA vertices. Finish must stay aligned across both.
    cp(0x70, 0x40377009);
    bp(0xE20FF0FF);
    bp(0xE30FF0FF);
    for (bool useST : {true, false}) {
        cp(0x50, useST ? 0x200 : 0x2200);
        cp(0x60, useST ? 1 : 0);
        bp(useST ? 0x00000001 : 0x00000010);
        bp(useST ? 0x28000040 : 0x28000000);
        bp(useST ? 0xC008F28F : 0xC008F2AF);
        bp(useST ? 0xC108E670 : 0xC108E6F0);
        bus.Write8(fifo, 0x80);
        bus.Write16(fifo, 4);
        for (int i = 0; i < 4; ++i) {
            const bool right = i == 1 || i == 2;
            bus.Write32(fifo, right ? 0x41800000 : 0);
            bus.Write32(fifo, i >= 2 ? one : 0);
            bus.Write32(fifo, 0);
            if (useST) bus.Write16(fifo, (right ? 256 : 0) | (i >= 2 ? 1 : 0));
            else bus.Write32(fifo, 0xFF0000FF);
        }
    }
    bp(0x52004000);
    bp(0x45000002);
    for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
    if (!hw.HasPpcPendingIRQ(1) || bus.Read32(0x4000) != 0x525A52F0) return 61;
    bus.Write16(0x0C00100A, 10);

    if (hw.WiiDisplayCopies() < 8) return 63;

    // A 128x128 CI4 rectangle across worker rows. Reuse it, overwrite the palette source
    // without loading it, then reload and finally change the index bytes.
    cp(0x50, 0x200);
    cp(0x60, 1);
    cp(0x70, 0x41377008);
    bp(0x211D51D5);
    bp(0x00000011);
    bp(0x28000040);
    bp(0xC008248F);
    bp(0xC1082A70);
    bp(0xE2000000);
    bp(0xE3000000);
    bp(0xE40FF0FF);
    bp(0xE50FF0FF);
    bp(0x88801C07);
    bp(0x94000280);
    bp(0x98000400);
    bp(0x64000300);
    bus.Write32(0x6000, 0xF8000000);
    bus.Write32(0x5000, 0);
    auto drawIndexed = [&](bool upload, bool clear = true) {
        if (upload) bp(0x65000400);
        bus.Write8(fifo, 0x80);
        bus.Write16(fifo, 4);
        for (int i = 0; i < 4; ++i) {
            const bool right = i == 1 || i == 2;
            bus.Write32(fifo, right ? 0x43000000 : 0);
            bus.Write32(fifo, i >= 2 ? 0x43000000 : 0);
            bus.Write32(fifo, right ? one : 0);
            bus.Write32(fifo, i >= 2 ? one : 0);
        }
        bp(clear ? 0x52004800 : 0x52004000);
        for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
        return bus.Read8(0x4000);
    };
    if (drawIndexed(true) != 82) return 71;
    // Select texture swap table 3. Rewriting only the swap registers
    // must invalidate the cached red layer, even in a one-stage draw.
    bp(0xC1082A7C);
    if (drawIndexed(false) != 82) return 112;
    bp(0xFC000006);
    bp(0xFD00000C);
    if (drawIndexed(false) != 41) return 113;
    bp(0xC1082A70);
    bus.Write32(0x6000, 0xFFFF0000);
    if (drawIndexed(false) != 82 || drawIndexed(true) != 235) return 72;
    bus.Write32(0x5000, 0x11111111);
    if (drawIndexed(false) != 16) return 73;

    bus.Write32(0x5000, 0);
    bp(0xF33C00FF); // greater than 255 AND always
    if (drawIndexed(false) != 16) return 74;
    bp(0xF33A00FF); // equal to 255 AND always, reusing the same fragments
    if (drawIndexed(false) != 235) return 75;
    bp(0xF3BA00FF); // XOR two true results
    if (drawIndexed(false) != 16) return 76;
    bp(0xF33F0000);

    // Alpha-only mask, followed by an RGB pass using destination alpha.
    bp(0x43000001);
    bp(0x42000180);
    bp(0x41000010);
    if (drawIndexed(false, false) != 16) return 82;
    bp(0x41000609);
    if (drawIndexed(false) != 126) return 83;
    bp(0x43000000);
    bp(0x42000000);
    bp(0x41000008);

    // Same geometry, changing only the two right-hand colors. The
    // interpolated red must change even when the left-hand color is cached.
    cp(0x50, 0x2200);
    cp(0x60, 0);
    cp(0x70, 0x40377009);
    bp(0x00000010);
    bp(0x28000000);
    bp(0xC008FFFA);
    bp(0xC108FFD0);
    auto fade = [&](uint32_t end) {
        bus.Write8(fifo, 0x80);
        bus.Write16(fifo, 4);
        for (int i = 0; i < 4; ++i) {
            const bool right = i == 1 || i == 2;
            bus.Write32(fifo, right ? 0x43000000 : 0);
            bus.Write32(fifo, i >= 2 ? 0x43000000 : 0);
            bus.Write32(fifo, 0);
            bus.Write32(fifo, right ? end : 255);
        }
        bp(0x52004800);
        for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
        return bus.Read8(0x401E);
    };
    if (fade(255) != 16 || fade(0xFF0000FF) != 24) return 81;

    bp(0xC008F2AF);
    bp(0xC108E6F0);
    bp(0xE20FF0FF);
    bp(0xE30FF0FF);
    if (fade(0xFF0000FF) != 24) return 84;
    bp(0xE20FF000);
    if (fade(0xFF0000FF) != 16) return 85;

    // XY, RGBA8 and signed 8.8 texture coordinates. A negative S clamps
    // to the first texel of the current CI4 tile.
    cp(0x60, 1);
    cp(0x70, 0x50F77008);
    bp(0x00000011);
    bp(0x28000040);
    bp(0xC008FFF8);
    bp(0xC108FFC0);
    bp(0x80000000);
    bus.Write32(0x5000, 0x01111111);
    auto sampleCI = [&](uint32_t coord, uint32_t tint = 0xFFFFFFFF) {
        bus.Write8(fifo, 0x80);
        bus.Write16(fifo, 4);
        for (int i = 0; i < 4; ++i) {
            bus.Write32(fifo, i == 1 || i == 2 ? 0x43000000 : 0);
            bus.Write32(fifo, i >= 2 ? 0x43000000 : 0);
            bus.Write32(fifo, tint);
            bus.Write32(fifo, coord);
        }
        bp(0x52004800);
        for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
        return bus.Read8(0x4000);
    };
    if (sampleCI(0xFF000000) != 235) return 86;
    // A quarter-turn, clipped to the same 128x128 scissor. Changing
    // only the vertical U edge must not reuse the old horizontal stripe.
    auto rotated = [&](uint32_t height) {
        bus.Write8(fifo, 0x80);
        bus.Write16(fifo, 4);
        for (unsigned i = 0; i < 4; ++i) {
            const bool bottom = i == 1 || i == 2;
            bus.Write32(fifo, i < 2 ? 0 : 0x43000000);
            bus.Write32(fifo, bottom ? height : 0);
            bus.Write32(fifo, 0xFFFFFFFF);
            bus.Write32(fifo, bottom ? 0x01000000 : 0);
        }
        bp(0x49006000); // read row 24
        bp(0x52004800);
        bp(0x49000000);
        for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
        return bus.Read8(0x4000);
    };
    if (rotated(0x43000000) != 16 || rotated(0x43800000) != 235 ||
        rotated(0x43000000) != 16) return 119;
    // At the edge between the white and black texels, nearest reads
    // black and bilinear averages the two. Then test a repeat seam.
    if (sampleCI(0x00200000) != 16) return 94;
    bp(0x80000010);
    if (sampleCI(0x00200000) != 126 || sampleCI(0) != 235) return 95;
    bp(0x80000011);
    if (sampleCI(0) != 126) return 96;
    // Mutate the CI4 image in place between scaled, filtered draws.
    bus.Write32(0x5000, 0x11111111);
    if (sampleCI(0) != 16) return 101;
    bus.Write32(0x5000, 0x01111111);
    if (sampleCI(0) != 126) return 102;
    bp(0x80000000);

    // Reuse the white tile during a fade. Modulation must apply on
    // the first draw and every hit, before testing the resulting alpha.
    bp(0x00000411);
    bp(0xC008248F);
    bp(0xC1082A70);
    bp(0xC208F0AF);
    bp(0xC308E2F0);
    bp(0xE2000000);
    bp(0xE3000000);
    if (sampleCI(0, 0x808080FF) != 126 || sampleCI(0, 0xFF0000FF) != 82 ||
        sampleCI(0, 0xFFFFFFFF) != 235) return 97;
    bp(0xF33A00FF);
    if (sampleCI(0, 0xFFFFFF80) != 16 || sampleCI(0) != 235) return 98;
    bp(0xF33F0000);
    bp(0x00000011);

    // Read all four components of a tinted cached layer through an
    // RGBA8 copy. Each draw starts with the same nonuniform clear color.
    bp(0x43000001);
    bp(0x410004B9);
    bp(0x4F002F11);
    bp(0x500077E3);
    bp(0x52004800);
    bp(0x4D000008);
    bp(0x4B000300);
    bp(0x00000411);
    for (unsigned opacity : {0, 1, 39, 127, 128, 201, 254, 255}) {
        bus.Write8(fifo, 0x80);
        bus.Write16(fifo, 4);
        for (unsigned i = 0; i < 4; ++i) {
            bus.Write32(fifo, i == 1 || i == 2 ? 0x43000000 : 0);
            bus.Write32(fifo, i >= 2 ? 0x43000000 : 0);
            bus.Write32(fifo, 0xFFFFFF00 | opacity);
            bus.Write32(fifo, 0);
        }
        bp(0x52000860);
        for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
        auto expected = [&](unsigned src, unsigned dst) {
            return (src*opacity + dst*(255-opacity) + 127)/255;
        };
        if (bus.Read8(0x6000) != expected(opacity, 47) || bus.Read8(0x6001) != expected(255, 17) ||
            bus.Read8(0x6020) != expected(255, 119) || bus.Read8(0x6021) != expected(255, 227)) return 120;
    }
    bp(0x4D000001);
    bp(0x4B000200);
    bp(0x4F000000);
    bp(0x50000000);
    bp(0x52004800);
    bp(0x43000000);
    bp(0x41000008);

    // Changing the first stage to sample unit 1 must not reuse the
    // cached white tile on unit 0. Both use the same ST coordinates.
    bp(0x00000411);
    bp(0x89801C07);
    bp(0x950002A0);
    bp(0x99000400);
    bus.Write32(0x5400, 0x11111111);
    bp(0x28000041);
    if (sampleCI(0) != 16) return 105;
    bp(0x28000040);
    if (sampleCI(0) != 235) return 106;
    // Bilinear samples on a scaled sprite, at an interior edge and a
    // wrap seam. Test the optimized route and the general stage path.
    bp(0x80000011);
    if (sampleCI(0x00200000) != 126 || sampleCI(0) != 126) return 107;
    bp(0x80000000);

    // Indexed triangle strip, projected through -Z. A second strip
    // at equal depth must fail a strict less-than comparison.
    cp(0x50, 0x1400);
    cp(0x60, 0);
    cp(0x70, 0x5AF76C87);
    cp(0xA0, 0x7400);
    cp(0xB0, 6);
    xf(10, one);
    xf(0x1026, 0);
    xf(0x101F, one);
    bp(0x00000000);
    bp(0x28000000);
    bp(0x40000013);
    bp(0x51000000 | 0xFFFFFF);
    bp(0xC008FFF2);
    bp(0xC108FF90);
    bp(0xE20FF0FF);
    bp(0xE3000000);
    for (unsigned i = 0; i < 4; ++i) {
        bus.Write16(0x7400+6*i, i >= 2 ? 4096 : 0);
        bus.Write16(0x7402+6*i, i & 1 ? 512 : 0);
        bus.Write16(0x7404+6*i, 0xFF00);
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (i) bp(0xE20FF000);
        bus.Write8(fifo, 0x98);
        bus.Write16(fifo, 4);
        for (unsigned j = 0; j < 4; ++j) bus.Write16(fifo, j << 8);
    }
    bp(0x4D000004);
    bp(0x4B000300);
    bp(0x52010053);
    bp(0x4D000001);
    bp(0x4B000200);
    bp(0x52004800);
    for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
    if (bus.Read8(0x4000) != 82 || bus.Read8(0x401E) != 82) return 87;

    if (bus.Read16(0x6000) != 0xFC00 || bus.Read16(0x6066) != 0xFC00) return 88;

    // Coplanar fragments exactly on the far plane must compare equal
    // to cleared depth across a strip of non-power-of-two width.
    xf(0x101F, 0x4B7FFFFF);
    bp(0x40000015);
    bp(0xE20FF0FF);
    for (int j : {2,3}) bus.Write16(0x7400+6*j, 15*256);
    bus.Write8(fifo, 0x98);
    bus.Write16(fifo, 4);
    for (unsigned j = 0; j < 4; ++j) bus.Write16(fifo, j << 8);
    bp(0x52004800);
    for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
    for (int x = 0; x < 15; ++x)
        if (bus.Read8(0x4000+2*x) != 82) return 108;
    xf(0x101F, one);
    bp(0x40000013);

    // Indexed floats with a position matrix and a texture matrix index
    // before every pair of vertex and normal indices.
    bp(0x00008000); // the strip winds toward the viewer
    cp(0x50, 0x1403);
    cp(0x70, 0x41377009);
    cp(0xB0, 12);
    for (unsigned i = 0; i < 4; ++i) {
        bus.Write32(0x7400+12*i, i >= 2 ? 0x41800000 : 0);
        bus.Write32(0x7404+12*i, i & 1 ? 0x40000000 : 0);
        bus.Write32(0x7408+12*i, 0xBF800000);
    }
    bp(0xE20FF0FF);
    bus.Write8(fifo, 0x98);
    bus.Write16(fifo, 4);
    for (unsigned j = 0; j < 4; ++j) bus.Write32(fifo, 0x001E0000 | (j<<8));
    bp(0x52004800);
    for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
    if (bus.Read8(0x4000) != 82 || bus.Read8(0x401E) != 82) return 91;

    // A diffuse red light facing a +Z normal. Keep the light far enough
    // away that its direction is effectively constant across the strip.
    cp(0xA1, 0x7600);
    cp(0xB1, 0);
    bus.Write32(0x7600, 0);
    bus.Write32(0x7604, 0);
    bus.Write32(0x7608, one);
    xf(0x408, one);
    xf(0x60C, 0x47800000);
    xf(0x603, 0xFF0000FF);
    xf(0x100C, 0xFFFFFFFF);
    xf(0x100E, 0x106);
    bp(0xC008FFFA);
    bp(0xC108FFD0);
    for (unsigned expected : {82,16}) {
        bus.Write8(fifo, 0x98);
        bus.Write16(fifo, 4);
        for (unsigned j = 0; j < 4; ++j) bus.Write32(fifo, 0x001E0000 | (j<<8));
        bp(0x52004800);
        for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
        if (bus.Read8(0x4000) != expected) return 92;
        bus.Write32(0x7608, 0xBF800000);
    }

    // Both a specular half vector at 60 degrees and a spotlight with a
    // constant distance divisor of two give half intensity.
    xf(0x605, one);
    xf(0x607, one);
    xf(0x60F, 0x3F000000);
    for (unsigned mode : {0x206, 0x606}) {
        xf(0x100E, mode);
        if (mode == 0x606) {
            xf(0x607, 0x40000000);
            xf(0x60F, one);
        }
        bus.Write32(0x7608, one);
        bus.Write8(fifo, 0x98);
        bus.Write16(fifo, 4);
        for (unsigned j = 0; j < 4; ++j) bus.Write32(fifo, 0x001E0000 | (j<<8));
        bp(0x52004800);
        for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
        if (bus.Read8(0x4000) != 49) return 133;
    }

    // Byte XY, RGBA and ST arrays form an orthographic strip. The
    // descriptor has a color index instead of a normal index.
    xf(0x1026, 1);
    xf(0x100E, 1);
    xf(0x1010, 1);
    cp(0x50, 0x4400);
    cp(0x60, 2);
    cp(0x70, 0x4E377002);
    cp(0xB0, 2);
    cp(0xA2, 0x7800);
    cp(0xB2, 4);
    cp(0xA4, 0x7900);
    cp(0xB4, 2);
    bus.Write32(0x7400, 0x00000002);
    bus.Write32(0x7404, 0x10001002);
    bus.Write32(0x7804, 0x00FF00FF);
    bus.Write16(0x7900, 0);
    bus.Write8(fifo, 0x98);
    bus.Write16(fifo, 4);
    for (unsigned j = 0; j < 4; ++j) {
        bus.Write8(fifo, j);
        bus.Write16(fifo, 0x0100);
    }
    bp(0x52004800);
    for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
    if (bus.Read8(0x4000) != 144 || bus.Read8(0x401E) != 144) return 93;

    // A translucent 2x2 strip crosses two pixel centers along its
    // shared diagonal. Both must be blended exactly once, even without Z.
    bp(0x40000000);
    bp(0x410004A9);
    bus.Write32(0x7404, 0x02000202);
    bus.Write32(0x7804, 0x00FF0080);
    bus.Write8(fifo, 0x98);
    bus.Write16(fifo, 4);
    for (unsigned j = 0; j < 4; ++j) {
        bus.Write8(fifo, j);
        bus.Write16(fifo, 0x0100);
    }
    bp(0x52004800);
    for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
    if (bus.Read8(0x4000) != 81 || bus.Read8(0x4002) != 81) return 99;

    // Magnify the same CI4 boundary as the quad test on the strip.
    bp(0x41000008);
    bp(0x00000011);
    bp(0x28000040);
    bp(0xC008FFF8);
    bp(0xC108FFC0);
    bus.Write16(0x7900, 0x1000);
    for (unsigned expected : {16,126}) {
        bp(expected == 16 ? 0x80000000 : 0x80000010);
        bus.Write8(fifo, 0x98);
        bus.Write16(fifo, 4);
        for (unsigned j = 0; j < 4; ++j) {
            bus.Write8(fifo, j);
            bus.Write16(fifo, 0x0100);
        }
        bp(0x52004800);
        for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
        if (bus.Read8(0x4000) != expected) return 100;
    }

    // Compare the optimized TEV routes against equivalent general
    // stages. Use nonzero ST to force per-pixel evaluation on the strip.
    auto stripPixel = [&] {
        bus.Write8(fifo, 0x98);
        bus.Write16(fifo, 4);
        for (unsigned j = 0; j < 4; ++j) {
            bus.Write8(fifo, j);
            bus.Write16(fifo, j < 2 ? 0x0100 : 0x0200);
        }
        bp(0x52004800);
        for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
        return bus.Read32(0x4000);
    };
    bus.Write32(0x7808, 0xFF0000FF);
    bp(0xC008AFFF);
    bp(0xC108BFF0);
    const auto interpolated = stripPixel();
    bp(0xC008FFFA);
    bp(0xC108FFD0);
    if (interpolated != stripPixel() || interpolated == 0x10801080) return 114;

    // With no raster input the low two alpha-op bits have no effect.
    bp(0xC008F882);
    bp(0xC108FFE0);
    bp(0xE2000000);
    bp(0xE3000000);
    const auto square = stripPixel();
    bp(0xC108FFE1);
    if (square != stripPixel() || (square >> 24) != 71) return 115;
    bp(0x00000411);
    bp(0x28040040);
    bp(0xC008FFF8);
    bp(0xC108FFC0);
    bp(0xC208F880);
    bp(0xC308FF8A);
    const auto highlighted = stripPixel();
    bp(0xC308FF8B);
    if (highlighted != stripPixel() || (highlighted >> 24) != 181) return 116;

    // Independent projected highlight coordinates. ST0 lies at the
    // CI4 boundary (1/8). ST1 has S=1/4, so only Q=2 samples that edge.
    cp(0x30, (60u << 6) | (30u << 12));
    xf(0x1041, 0x86);
    for (int i = 120; i < 132; ++i) xf(i, 0);
    xf(123, 0x3E800000);
    xf(131, one);
    bp(0x00000412);
    bp(0x28048040);
    const auto separate = stripPixel();
    bp(0xC308FF8A);
    if (separate != stripPixel() || (separate >> 24) != 126) return 134;
    xf(131, 0x40000000);
    if (stripPixel() != highlighted) return 135;
    // Switch to indexed normals and reverse the normal matrix used for
    // lighting. The second texture generator still sees object-space +Z.
    cp(0x50, 0x1400);
    xf(0x408, 0xBF800000);
    xf(123, 0);
    xf(122, 0x3E800000);
    if (stripPixel() != highlighted) return 136;

    // Normalize STQ and translate the second lookup in its post-matrix.
    xf(0x1012, 1);
    xf(0x1050, 0);
    xf(0x1051, 0x103);
    for (int i = 0x500; i < 0x518; ++i) xf(i, 0);
    for (int i : {0x500, 0x505, 0x50A, 0x50C, 0x511, 0x516}) xf(i, one);
    xf(0x50F, 0x3E800000);
    if (stripPixel() != separate) return 137;
    xf(0x1012, 0);
    xf(0x408, one);
    cp(0x50, 0x4400);
    xf(0x1041, 0x280);
    cp(0x30, (60u << 6) | (60u << 12));

    // A triangle with its hypotenuse passing through pixel centers.
    // Check every scanline of the large copy, including the row padding
    // and the second copy after clearing the source.
    bp(0x00000000);
    bp(0x28000000);
    bp(0xC008AFFF);
    bp(0xC108BFF0);
    bp(0x21255255);
    cp(0x70, 0x4E377000);
    bp(0x4A03FCFF);
    bp(0x4D000011);
    bp(0x4B008000);
    bp(0x4F000000);
    bp(0x50000000);
    bp(0x52004800);
    for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
    bus.Write32(0x7400, 0x0000FF00);
    bus.Write16(0x7404, 0x00FF);
    bus.Write32(0x7804, 0xFF0000FF);
    for (unsigned y = 0; y < 256; ++y)
        bus.Write32(0x100000 + y*544 + 512, 0xABCD1234);
    bus.Write8(fifo, 0x90);
    bus.Write16(fifo, 3);
    for (unsigned j = 0; j < 3; ++j) {
        bus.Write8(fifo, j);
        bus.Write16(fifo, 0x0100);
    }
    for (unsigned pass = 0; pass < 2; ++pass) {
        bp(0x52004800);
        for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
        for (unsigned y = 0; y < 256; ++y) {
            const auto row = 0x100000 + y*544;
            if (bus.Read32(row+512) != 0xABCD1234) return 117;
            for (unsigned x = 0; x < 256; ++x)
                if (bus.Read8(row+2*x) != (!pass && x+y < 254 ? 82 : 16)) return 118;
        }
    }

    // Mixed index widths: fetch positions and ST beyond index 255, with
    // byte colors in between. The fan, quad and list cover the same square.
    cp(0x50, 0x4600);
    cp(0x60, 3);
    cp(0xA0, 0x12000);
    cp(0xA4, 0x13000);
    bus.Write32(0x12200, 0x00001000);
    bus.Write32(0x12204, 0x10100010);
    bus.Write16(0x13200, 0);
    auto copyPolygon = [&] {
        bus.Write32(0x100000, 0);
        bp(0x52004800);
        for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
    };
    auto luma = [&](int x, int y) { return bus.Read8(0x100000 + 544*y + 2*x); };
    for (unsigned primitive : {0xA0, 0x80, 0x90}) {
        bus.Write8(fifo, primitive);
        bus.Write16(fifo, primitive == 0x90 ? 6 : 4);
        const unsigned order[] = {0,1,2,0,2,3};
        for (unsigned i = 0; i < (primitive == 0x90 ? 6 : 4); ++i) {
            bus.Write16(fifo, 256 + (primitive == 0x90 ? order[i] : i));
            bus.Write8(fifo, 1);
            bus.Write16(fifo, 256);
        }
        copyPolygon();
        for (int y = 0; y < 18; ++y)
            for (int x = 0; x < 18; ++x)
                if (luma(x,y) != (x < 16 && y < 16 ? 82 : 16)) return 124;
    }

    // Direct float XYZ and RGBA8. With the apex behind the eye, the
    // projected right boundary is x = 16 + y. A fully hidden primitive
    // leaves the cleared target untouched. A subsequent draw must run.
    cp(0x50, 0x2200);
    cp(0x60, 0);
    cp(0x70, 0x00016009);
    xf(0x1026, 0);
    for (unsigned pass = 0; pass < 3; ++pass) {
        bus.Write8(fifo, 0x90);
        bus.Write16(fifo, 3);
        for (unsigned i = 0; i < 3; ++i) {
            bus.Write32(fifo, i == 1 ? 0x41800000 : 0);
            bus.Write32(fifo, i == 2 ? 0x41800000 : 0);
            bus.Write32(fifo, pass == 1 || (!pass && i == 2) ? one : 0xBF800000);
            bus.Write32(fifo, 0xFF0000FF);
        }
        copyPolygon();
        if (luma(1,1) != (pass == 1 ? 16 : 82)) return 125;
        if (luma(24,16) != (pass == 0 ? 82 : 16) || luma(36,16) != 16) return 126;
    }

    // A perspective quad crossing the eye plane must not be rejected
    // by the affine rectangle path when its two far vertices are hidden.
    bus.Write8(fifo, 0x80);
    bus.Write16(fifo, 4);
    for (int j = 0; j < 4; ++j) {
        bus.Write32(fifo, j == 1 || j == 2 ? 0x41800000 : 0);
        bus.Write32(fifo, j >= 2 ? 0x41800000 : 0);
        bus.Write32(fifo, j >= 2 ? one : 0xBF800000);
        bus.Write32(fifo, 0xFF0000FF);
    }
    copyPolygon();
    if (luma(1,1) != 82 || luma(40,16) != 82 || luma(64,16) != 16) return 131;

    // Read all four PE output bytes back through a tiled RGBA8 copy.
    xf(0x1026, 1);
    cp(0x70, 0x00016008);
    bp(0x43000001);
    bp(0x41000018);
    bp(0x4A000C03);
    bp(0x4D000002);
    bp(0x4B000300);
    auto fillColor = [&](unsigned rgba) {
        bus.Write8(fifo, 0x80);
        bus.Write16(fifo, 4);
        for (int i = 0; i < 4; ++i) {
            bus.Write32(fifo, i == 1 || i == 2 ? 0x40800000 : 0);
            bus.Write32(fifo, i >= 2 ? 0x40800000 : 0);
            bus.Write32(fifo, rgba);
        }
    };
    auto readColor = [&] {
        bp(0x52000060);
        for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
        return (uint32_t(bus.Read16(0x6000)) << 16) | bus.Read16(0x6020);
    };
    // Compare red to green. R8 sees red win, GR16 and BGR24 see
    // green win. RGB8 and A8 evaluate each component separately.
    bp(0xE2000000);
    bp(0xE30FF000);
    const unsigned compared[] = {0xFFFFFFFF, 0, 0, 0xFFFF0000};
    for (unsigned mode = 0; mode < 4; ++mode) {
        bp(0xC00BA2CF | (mode << 20));
        bp(0xC10BA6F0 | (mode << 20));
        fillColor(0xFF0000FF);
        if (readColor() != compared[mode]) return 127;
    }
    // Duplicated bits 1100 and 1010 exercise every input combination
    // of each two-input logic operation on all four channels.
    bp(0xC008FFFA);
    bp(0xC108FFD0);
    const unsigned truth[] = {0,8,4,12,2,10,6,14,1,9,5,13,3,11,7,15};
    for (unsigned op = 0; op < 16; ++op) {
        bp(0x41000018);
        fillColor(0xAAAAAAAA);
        bp(0x4100001A | (op << 12));
        fillColor(0xCCCCCCCC);
        if (readColor() != truth[op]*0x11111111u) return 128;
    }

    // Each VAT color encoding has a different FIFO stride. The X byte
    // in RGBX is padding and must not become transparent alpha.
    bp(0x41000018);
    const unsigned sizes[] = {2,3,4,2,3,4};
    const unsigned colors[] = {0xF81F, 0xFF00FF, 0xFF00FF00, 0xF0F8, 0xFC0FE0, 0xFF00FF81};
    const unsigned alphas[] = {255,255,255,136,130,129};
    for (unsigned format = 0; format < 6; ++format) {
        cp(0x70, 8 | (format << 14) | (format >= 3 ? 0x2000 : 0));
        bus.Write8(fifo, 0x80);
        bus.Write16(fifo, 4);
        for (int j = 0; j < 4; ++j) {
            bus.Write32(fifo, j == 1 || j == 2 ? 0x40800000 : 0);
            bus.Write32(fifo, j >= 2 ? 0x40800000 : 0);
            for (unsigned n = sizes[format]; n; --n)
                bus.Write8(fifo, colors[format] >> (8*(n-1)));
        }
        if (readColor() != ((alphas[format] << 24) | 0xFF00FF)) return 132;
    }

    // The upper four texture units have a separate BP register bank.
    // Exercise both decoders with a different I8 value in each image.
    cp(0x50, 0x200);
    cp(0x60, 1);
    cp(0x70, 0x41200008);
    bp(0x41000018);
    bp(0xC008FFF8);
    bp(0xC108FFC0);
    for (unsigned i = 0; i < 8; ++i) {
        const unsigned slot = i < 4 ? i : 32+i-4;
        bp(0x80000000 + (slot << 24));
        bp(0x88100C07 + (slot << 24));
        bp(0x94000800 + (slot << 24) + i);
        const unsigned expected = (i+1)*0x11111111u;
        for (unsigned j = 0; j < 8; ++j) bus.Write32(0x10000 + 32*i + j*4, expected);
        bp(0x28000040 | i);
        for (unsigned primitive : {0x80, 0xA0}) {
            bp(0x52000860);
            bus.Write8(fifo, primitive);
            bus.Write16(fifo, 4);
            for (int j = 0; j < 4; ++j) {
                bus.Write32(fifo, j == 1 || j == 2 ? 0x40800000 : 0);
                bus.Write32(fifo, j >= 2 ? 0x40800000 : 0);
                bus.Write32(fifo, 0);
                bus.Write32(fifo, 0);
            }
            if (readColor() != expected) return 129;
        }
    }

    // Alternating rows across the worker boundary. The 1:2:1 vertical
    // filter must read its neighbors before any worker clears the EFB.
    cp(0x50, 0x2200);
    cp(0x60, 0);
    cp(0x70, 0x00016008);
    bp(0x28000000);
    bp(0xC008FFFA);
    bp(0xC108FFD0);
    bp(0x4A03FCFF);
    bp(0x4D000011);
    bp(0x4B008000);
    bp(0x52000800);
    bp(0x53000000 | 8 | (8 << 6) | (12 << 12) | (10 << 18));
    bp(0x54000000 | 10 | (8 << 6) | (8 << 12));
    auto floatBits = [](float x) {
        uint32_t bits;
        std::memcpy(&bits, &x, sizeof(bits));
        return bits;
    };
    bus.Write8(fifo, 0x80);
    bus.Write16(fifo, 512);
    for (int y = 0; y < 256; y += 2) {
        for (int j = 0; j < 4; ++j) {
            bus.Write32(fifo, j == 1 || j == 2 ? floatBits(256) : 0);
            bus.Write32(fifo, floatBits(y + (j >= 2)));
            bus.Write32(fifo, 0xFFFFFFFF);
        }
    }
    for (unsigned pass = 0; pass < 2; ++pass) {
        bp(0x52004803);
        for (int i = 0; i < 8; ++i) bus.Write32(fifo, 0);
        for (int y = 0; y < 256; ++y) {
            const unsigned gray = pass ? 0 : y == 0 ? 191 : y == 255 ? 63 : 127;
            for (int x : {0, 127, 255})
                if (luma(x,y) != 16 + ((220*gray + 128) >> 8)) return 130;
        }
    }

    // A probe of an empty slot finishes without asserting device presence.
    for (uint32_t exi : {0x0D006814u, 0x0D006828u}) {
        hw.Write32(exi, 0x80);
        hw.Write32(exi + 16, 0);
        hw.Write32(exi + 12, 0x15);
        if ((hw.Read32(exi + 12) & 1) || !(hw.Read32(exi) & 8)) return 37;
        hw.Write32(exi, 0x88);
        if (hw.Read32(exi) & 8) return 38;
        hw.Write32(exi + 12, 0x31);
        if (hw.Read32(exi + 16) != 0xFFFFFFFF) return 39;
    }

    // Serial transfers finish on each empty socket independently. Clear
    // the completion and no-response latches through their own registers.
    hw.Write32(0x0C003004, 8);
    for (unsigned channel = 0; channel < 4; ++channel) {
        const uint32_t bit = 0x08000000u >> (channel * 8);
        hw.Write32(0x0D006434, 0xC0010301u | (channel << 1));
        if (!hw.HasPpcPendingIRQ(1) || hw.Read32(0x0D006438) != bit ||
            (hw.Read32(0x0D006434) & 0xA0000001u) != 0xA0000000u) return 47;
        hw.Write32(0x0D006434, 0xC0000000);
        if (hw.HasPpcPendingIRQ(1) || hw.Read32(0x0D006438) != bit) return 48;
        hw.Write32(0x0D006438, bit);
        if (hw.Read32(0x0D006438)) return 49;
    }

    hw.Write32(0x0C003004, 0x10000);
    hw.Write32(0x0C003000, 0x10000);
    if (!(hw.Read32(0x0C003000) & 0x10000) || hw.HasPpcPendingIRQ(1)) return 50;

    // Wii IOS watches the power switch for a rising edge. An idle
    // console must not deliver a power event during the handoff.
    hw.Write32(0x0D8000EC, 1);
    hw.Write32(0x0D8000F4, 1);
    hw.Write32(0x0D8000F0, 1);
    hw.Write32(0x0D800038, 1 << 11);
    hw.Write32(0x0D80003C, 1 << 11);
    hw.Tick(1);
    if ((hw.Read32(0x0D8000E8) & 1) || hw.HasPendingIRQ()) return 51;
    hw.PressPower();
    hw.Tick(1);
    if (!(hw.Read32(0x0D8000E8) & 1) || !hw.HasPendingIRQ()) return 52;
    hw.Tick(20000);
    if ((hw.Read32(0x0D8000E8) & 1) || !(hw.Read32(0x0D8000F0) & 1)) return 53;
    hw.Write32(0x0D8000F0, 1);
    hw.Write32(0x0D800038, 1 << 11);
    if (hw.HasPendingIRQ()) return 54;

    // Broadway and Starlet share one mailbox. Status remains asserted while the source is high.
    hw.Write32(0x0D80003C, 0x80000000);
    hw.Write32(0x0D80000C, 0x30);
    hw.Write32(0x0D000034, 0x40000000);
    hw.Write32(0x0C003004, 0x4000);
    hw.Write32(0x0D000000, 0x12340);
    hw.Write32(0x0D000004, 0x31);
    if (hw.Read32(0x0D800000) != 0x12340 || !hw.HasPendingIRQ()) return 13;
    hw.Write32(0x0D800038, 0x80000000);
    if (!hw.HasPendingIRQ()) return 14;
    hw.Write32(0x0D80000C, 0x3C);
    hw.Write32(0x0D800038, 0x80000000);
    if (hw.HasPendingIRQ() || !hw.HasPpcPendingIRQ(1) || !(hw.Read32(0x0D000004) & 2)) return 15;
    hw.Write32(0x0D000004, 0x32);
    hw.Write32(0x0D000030, 0x40000000);
    if (hw.HasPpcPendingIRQ(1)) return 16;
    bus.PpcWrite32(0x01330000, 0x12345678);
    hw.Write32(0x0D8005B4, 0);
    if (bus.Read32(0x01000000) != 0x5678 || bus.Read32(0x01B30000) != 0x12345678) return 9;

    hw.Write32(0x0D8005B4, 1);
    // The two compatibility controllers discard IOS DMA state on combined
    // reset. A controller-local HCR instead enters USB suspend.
    hw.Write32(0x0D800194, 0x30);
    for (uint32_t base : {0x0D050000u, 0x0D060000u}) {
        hw.Write32(base+8, 1);
        if (hw.Read32(base+4) != 0xC0) return 77;
        hw.Write32(base+4, 0x2B7);
        hw.Write32(base+0x18, 0x2000);
    }
    hw.Write32(0x0D800194, 0);
    for (uint32_t base : {0x0D050000u, 0x0D060000u})
        if (hw.Read32(base+4) || hw.Read32(base+0x18)) return 78;
    return 0;
}
