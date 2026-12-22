// cmake --build build --target restart_check && build/restart_check
#include "console/memory.h"
#include "console/latte/latte.h"
#include "console/bluetooth.h"
#include "console/latte/ohci.h"

#include "cpu/powerpc/cpu.h"
#include <memory>
#include <cstdio>

int main() {
    console::Bus bus;
    auto& hw = bus.HW();
    auto core = std::make_unique<espresso::EspressoCore>(bus, 1);
    auto setTb = [&](unsigned spr, uint32_t value) {
        core->gpr[3] = value;
        core->ExecInsn((31u << 26) | (3u << 21) | ((spr & 31) << 16) | ((spr >> 5) << 11) | (467u << 1));
    };
    core->AdvanceTicks(17);
    setTb(285, 0x123456);
    setTb(284, 0xFFFFFFFE);
    if (core->ElapsedTicks() != 17 || core->ReadTimeBase() != 0x123456FFFFFFFEull) return 28;
    core->AdvanceTicks(5);
    setTb(285, 0);
    setTb(284, 0);
    if (core->ElapsedTicks() != 22 || core->ReadTimeBase()) return 29;
    core->Reset();
    if (core->ElapsedTicks()) return 30;
    core.reset();
    constexpr uint32_t selector = 0x0D800620, data = 0x0D800624;
    hw.Write32(selector, 0x03000020);
    const auto board = hw.Read32(data);
    hw.Write32(selector, 0x00000020);
    hw.Write32(data, 0x1234);
    hw.Write32(selector, 0x03000020);
    if (!(board & 0x4000) || hw.Read32(data) != board) return 4;
    hw.Write32(selector, 0x00000020);
    if (hw.Read32(data) != 0x1234) return 5;

    // While Espresso is held in reset, an alarm several milliseconds
    // away must not cause the USB frame clock to stop.
    constexpr uint32_t ohci = 0x0D060000;
    hw.Write32(ohci + 4, 0x80);
    hw.Write32(0x0D800010, 0);
    hw.Write32(0x0D800014, 7592);
    hw.Write32(0x0D80003C, 1);
    for (unsigned i = 0; i < 100 && !hw.HasPendingIRQ(); ++i)
        hw.FastForwardToAlarm();
    if (!hw.HasPendingIRQ() || hw.Read32(ohci + 0x3C) != 4) return 6;

    // A reset release without a bootable image must leave Starbuck's timer running.
    hw.SetTimeSlaved(true);
    bool ready = false;
    hw.SetEspressoResetCallback([&] { return ready; });
    for (bool threaded : {false, true}) {
        hw.SetThreaded(threaded);
        for (bool canBoot : {false, true}) {
            ready = canBoot;
            hw.Write32(0x0D800194, 0);
            hw.Write32(0x0D800194, 0x10);
            hw.RunDeferred();
            if (hw.TimeSlavedActive() != ready) return 7;
        }
    }
    hw.SetThreaded(false);
    console::BtModule bt;
    console::Ohci hc;
    hc.Attach(0, &bt);
    for (int boot = 0; boot < 2; ++boot) {
        hc.Write32(0x08, 1); // HCR
        const uint32_t desc = hc.Read32(0x48);
        if ((desc >> 24) == 0 || (desc & 0xff) != console::Ohci::kPorts) {
            std::fprintf(stderr, "Invalid root hub descriptor A: %08x\n", desc);
            return 1;
        }
        // IOSU preserves the power-good delay while setting hub policy,
        // then uses the high byte to arm the port enumeration timer.
        hc.Write32(0x48, desc | 0x900);
        hc.Write32(0x48, (hc.Read32(0x48) & ~0x900u) | 0x200);
        hc.Write32(0x04, 0x283);
        hc.Write32(0x54, 0x100);
        const uint32_t delayUs = (hc.Read32(0x48) >> 24) * 2000;
        if (!delayUs || delayUs != (desc >> 24) * 2000) return 2;
        if ((hc.Read32(0x54) & 0x101) != 0x101) return 3;
    }
}
