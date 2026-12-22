// Runs the GamePad host chip (DRH) model on its own with Nintendo's firmware file and reports how far it gets.
//   drh_boot <drh_fw.bin> [milliseconds of chip time, default 3000]
// Touches nothing but the file it is given.
#include "debug/switches.h"
#include "console/drh/soc.h"
#include "console/drh/usb_function.h"
#include <vector>
#include <cstdio>
#include <algorithm>
#include <cstdlib>

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: drh_boot <drh_fw.bin> [ms]\n"); return 2; }
    console::DrhSoc soc;
    std::string err;
    if (!soc.LoadFirmware(argv[1], "", &err)) { std::fprintf(stderr, "drh_boot: %s\n", err.c_str()); return 1; }
    const unsigned ms = argc > 2 ? unsigned(std::strtoul(argv[2], nullptr, 10)) : 3000u;
    // test.drh.host: a small USB host for testing. It powers the port once the firmware is up, resets the bus
    // when the pull-up appears, and reads the device and configuration descriptors.
    const bool host = debug::Value("test.drh.host") != nullptr;
    console::DrhUsbf& usb = soc.Usb();
    // test.drh.frames: the console's GamePad picture output is live (a blank picture 59.94 times a second).
    const bool frames = debug::Value("test.drh.frames") != nullptr;
    uint64_t sinceFrame = 0;
    auto runMs = [&](unsigned n) {
        for (unsigned i = 0; i < n; i++) {
            soc.Run(108000);
            sinceFrame += 108000;
            if (frames && sinceFrame >= 1801800) { sinceFrame -= 1801800; soc.VideoFrame(nullptr, 0); }
        }
    };
    auto control = [&](const std::vector<uint8_t>& setup, std::vector<uint8_t>* in, const std::vector<uint8_t>& out = {}) {
        usb.Setup(setup.data());
        const unsigned want = setup[6] | setup[7] << 8;
        if (setup[0] & 0x80) {
            in->clear();
            for (int tries = 0; tries < 400 && in->size() < want; tries++) {
                uint8_t buf[64];
                const int n = usb.In(0, buf, 64);
                if (n == console::DrhUsbf::kStall) { std::printf("host: STALL\n"); return false; }
                if (n < 0) { runMs(1); continue; }
                in->insert(in->end(), buf, buf + n);
                if (n < 64) break;
            }
            for (int tries = 0; tries < 400; tries++) { const int n = usb.Out(0, nullptr, 0); if (n >= 0) break; if (n == console::DrhUsbf::kStall) return false; runMs(1); }
        } else {
            for (size_t pos = 0; pos < out.size();) {
                const int len = int(std::min<size_t>(64, out.size() - pos));
                const int n = usb.Out(0, out.data() + pos, len);
                if (n == console::DrhUsbf::kStall) { std::printf("host: STALL\n"); return false; }
                if (n < 0) { runMs(1); continue; }
                pos += size_t(n);
            }
            int tries = 0;
            for (; tries < 400; tries++) { uint8_t b[64]; const int n = usb.In(0, b, 64); if (n >= 0) break; if (n == console::DrhUsbf::kStall) { std::printf("host: STALL\n"); return false; } runMs(1); }
            if (tries == 400) { std::printf("host: no status stage\n"); return false; }
        }
        std::printf("host: %02x %02x %02x%02x ->", setup[0], setup[1], setup[3], setup[2]);
        if (in) for (uint8_t b : *in) std::printf(" %02x", b);
        std::printf("\n");
        return true;
    };
    if (!host) runMs(ms);
    else {
        runMs(1500);
        usb.SetBusPower(true);
        unsigned t = 0;
        for (; t < 3000 && !usb.PullUp(); t++) runMs(1);
        std::printf("host: pull-up %s after %u ms\n", usb.PullUp() ? "on" : "never came", t);
        if (usb.PullUp()) {
            usb.BusReset(); runMs(50);
            std::vector<uint8_t> d;
            if (control({ 0x80, 6, 0, 1, 0, 0, 18, 0 }, &d) && control({ 0x00, 5, 1, 0, 0, 0, 0, 0 }, nullptr)
                && control({ 0x80, 6, 0, 2, 0, 0, 9, 0 }, &d) && d.size() >= 4) {
                const uint8_t lo = d[2], hi = d[3];
                control({ 0x80, 6, 0, 2, 0, 0, lo, hi }, &d);
                control({ 0x00, 9, 1, 0, 0, 0, 0, 0 }, nullptr);
            }
        }
        runMs(ms);
    }
    const auto s = soc.GetStats();
    std::printf("after %u ms: %llu instructions, %llu interrupts served, %llu flash reads, %llu Wi-Fi control messages, pc %x%s\n", ms,
                (unsigned long long)s.instructions, (unsigned long long)s.interrupts, (unsigned long long)s.flashReads,
                (unsigned long long)s.wifiMessages, s.pc, s.waiting ? " (waiting for an interrupt)" : "");
    if (debug::Value("test.drh.unknown")) soc.DumpUnknown();
    return 0;
}
