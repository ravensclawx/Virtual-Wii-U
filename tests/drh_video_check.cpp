// drh_video_check <out.h264> <source.yuv> [frames]
// Drives the DRH's video block (src/console/drh/video.h) the way the firmware's capture driver does, feeds it a moving
// test picture, takes the frames out of the ring the way the firmware's data handler does, and writes them as an
// ordinary H.264 stream: parameter sets and a slice header in front of each frame, escapes put back. That is the
// conversion cemu-gamepad's wupstream_camera does for the same block in the GamePad. A standard decoder must
// then give back the test picture (compare with source.yuv, 854 x 480 4:2:0).
#include "console/drh/video.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using console::DrhVideo;

struct Bits {
    std::vector<uint8_t> b; int n = 0;
    void Put(int count, unsigned v) { for (int i = count - 1; i >= 0; i--, n++) { if (n % 8 == 0) b.push_back(0); if (v >> i & 1u) b.back() |= uint8_t(0x80 >> n % 8); } }
    void Ue(unsigned v) { int len = 0; for (unsigned t = v + 1; t > 1; t >>= 1) len++; Put(len, 0); Put(len + 1, v + 1); }
};

int main(int argc, char** argv) {
    if (argc < 3) { std::printf("usage: drh_video_check <out.h264> <source.yuv> [frames]\n"); return 2; }
    const int count = argc > 3 ? std::atoi(argv[3]) : 120;
    std::vector<uint8_t> ram(0x400000);
    DrhVideo v;
    v.mem = [&](uint32_t a, uint32_t n) -> uint8_t* { return uint64_t(a) + n <= ram.size() ? &ram[a] : nullptr; };
    v.Reset();
    // What the firmware programs (its trace): the ring, the bit budget per macroblock, the picture's size.
    const uint32_t start = 0x170020u, end = 0x1978F0u;
    v.Write(0xF0008470u, end); v.Write(0xF000846Cu, start); v.Write(0xF0008474u, 0x69E); v.Write(0xF0008460u, 0);
    v.Write(0xF0008808u, 0xA7); v.Write(0xF0008C04u, 0x86531E36u); v.Write(0xF0008C08u, 0x01E00356u);
    v.Write(0xF0009028u, 0);                       // input events unmasked
    v.Write(0xF0008468u, 0);                       // encoder events unmasked
    v.Write(0xF0008C00u, v.Read(0xF0008C00u) | 1u);
    v.Write(0xF0009000u, v.Read(0xF0009000u) | 1u);
    v.Write(0xF000846Cu, start - 16);              // the firmware moves the wrap point back once the encoder runs

    // Sequence and picture parameter sets for 54 x 30 macroblocks cropped to 854 x 480: Main, CABAC, one
    // reference, picture QP 32, constrained intra prediction, deblocking control present.
    Bits sps; sps.Put(8, 0x67); sps.Put(8, 77); sps.Put(8, 0); sps.Put(8, 31);
    sps.Ue(0); sps.Ue(0); sps.Ue(2); sps.Ue(1); sps.Put(1, 0); sps.Ue(53); sps.Ue(29); sps.Put(1, 1); sps.Put(1, 1);
    sps.Put(1, 1); sps.Ue(0); sps.Ue(5); sps.Ue(0); sps.Ue(0);    // cropping: 10 pixels off the right
    sps.Put(1, 0); sps.Put(1, 1); while (sps.n % 8) sps.Put(1, 0);
    static const uint8_t pps[] = { 0x68, 0xEE, 0x06, 0x7A };
    static const uint8_t sc[] = { 0, 0, 0, 1 };

    FILE* out = std::fopen(argv[1], "wb"); FILE* src = std::fopen(argv[2], "wb");
    if (!out || !src) { std::printf("cannot write the output files\n"); return 1; }
    std::vector<uint8_t> rgb(size_t(DrhVideo::kW) * DrhVideo::kH * 4), frame;
    uint32_t rp = start - 16; int fn = 0, got = 0; size_t total = 0; bool wrapped = false;
    for (int f = 0; f < count; f++) {
        for (int y = 0; y < DrhVideo::kH; y++)
            for (int x = 0; x < DrhVideo::kW; x++) {
                uint8_t* p = &rgb[(size_t(y) * DrhVideo::kW + x) * 4];
                const int bx = 427 + int(300 * std::sin(f * 0.05)), by = 240 + int(150 * std::cos(f * 0.07));
                const bool box = std::abs(x - bx) < 60 && std::abs(y - by) < 60;
                p[0] = box ? 255 : uint8_t(x * 255 / DrhVideo::kW); p[1] = box ? 220 : uint8_t(y * 255 / DrhVideo::kH);
                p[2] = box ? 40 : uint8_t(128 + 100 * std::sin((x + y + f * 4) * 0.02)); p[3] = 255;
                if (((x / 8) ^ (y / 8)) & 1 && y > 400) { p[0] ^= 0x40; p[1] ^= 0x40; }
            }
        // the same conversion as the block's, for the comparison file
        std::vector<uint8_t> Y(size_t(DrhVideo::kW) * DrhVideo::kH), U(Y.size() / 4), V(Y.size() / 4);
        for (int y = 0; y < DrhVideo::kH; y += 2)
            for (int x = 0; x < DrhVideo::kW; x += 2) {
                int sr = 0, sg = 0, sb = 0;
                for (int j = 0; j < 2; j++) for (int k = 0; k < 2; k++) {
                    const uint8_t* a = &rgb[(size_t(y + j) * DrhVideo::kW + x + k) * 4];
                    Y[size_t(y + j) * DrhVideo::kW + x + k] = uint8_t((66 * a[0] + 129 * a[1] + 25 * a[2] + 128 + 4096) >> 8);
                    sr += a[0]; sg += a[1]; sb += a[2];
                }
                sr = (sr + 2) >> 2; sg = (sg + 2) >> 2; sb = (sb + 2) >> 2;
                U[size_t(y / 2) * (DrhVideo::kW / 2) + x / 2] = uint8_t((-38 * sr - 74 * sg + 112 * sb + 128 + 32768) >> 8);
                V[size_t(y / 2) * (DrhVideo::kW / 2) + x / 2] = uint8_t((112 * sr - 94 * sg - 18 * sb + 128 + 32768) >> 8);
            }
        std::fwrite(Y.data(), 1, Y.size(), src); std::fwrite(U.data(), 1, U.size(), src); std::fwrite(V.data(), 1, V.size(), src);

        v.Frame(rgb.data(), DrhVideo::kW * 4);
        if (!v.Line20()) { std::printf("frame %d: no input interrupt\n", f); return 1; }
        v.Write(0xF0009028u, 1u << 16);
        if (!(v.Read(0xF0008468u) & 1u)) { std::printf("frame %d: no frame start event\n", f); return 1; }
        v.Write(0xF0008468u, 1u << 8);
        if (!v.Line17()) { std::printf("frame %d: no encoder data interrupt\n", f); return 1; }
        // the firmware's data handler: status, the report (read once), the units, the read pointer, the acknowledge
        const uint32_t st = v.Read(0xF0008468u), rep = v.Read(0xF000847Cu), stop = rep & 0xFFFFFFu;
        if (!(st & 2u) || !(rep >> 27 & 1u) || stop < start - 16 || stop >= end) { std::printf("frame %d: status %x report %x\n", f, st, rep); return 1; }
        if (v.Read(0xF000847Cu) >> 27 & 1u) { std::printf("the report was not cleared by reading it\n"); return 1; }
        frame.clear();
        uint32_t a = rp;
        for (uint32_t i = 0; a != stop; i++) {
            if (i % (0x69E + 16) >= 16) frame.push_back(ram[a]);
            if (++a == end) { a = start - 16; wrapped = true; }
        }
        rp = stop;
        v.Write(0xF0008460u, rp);
        v.Write(0xF0008468u, (st & 3u) << 8);
        if (v.Line17()) { std::printf("the data interrupt did not clear\n"); return 1; }

        const bool key = f == 0;
        Bits hd; hd.Ue(0); hd.Ue(key ? 7 : 5); hd.Ue(0); hd.Put(4, unsigned(fn) & 15u);
        if (key) { hd.Ue(0); hd.Put(2, 0); } else { hd.Put(3, 0); hd.Ue(0); }
        hd.Ue(0); hd.Ue(0); hd.Ue(0); hd.Ue(0);
        while (hd.n % 8) hd.Put(1, 1);
        if (key) { std::fwrite(sc, 1, 4, out); std::fwrite(sps.b.data(), 1, sps.b.size(), out); std::fwrite(sc, 1, 4, out); std::fwrite(pps, 1, 4, out); }
        std::fwrite(sc, 1, 4, out); std::fputc(key ? 0x65 : 0x61, out);
        int z = 0;
        auto put = [&](uint8_t c) { if (z >= 2 && c <= 3) { std::fputc(3, out); z = 0; } std::fputc(c, out); z = c ? 0 : z + 1; };
        for (uint8_t c : hd.b) put(c);
        for (uint8_t c : frame) put(c);
        fn++; got++; total += frame.size();
    }
    std::fclose(out); std::fclose(src);
    std::printf("%d frames taken from the ring, %zu bytes (%.0f kbit/s at 59.94), keys %llu, dropped %llu, ring wrapped: %s\n",
                got, total, total * 8.0 * 59.94 / got / 1000.0, (unsigned long long)v.keys, (unsigned long long)v.dropped, wrapped ? "yes" : "no");
    return 0;
}
