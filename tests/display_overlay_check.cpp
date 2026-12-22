// cmake --build build --target display_overlay_check && build/display_overlay_check
// Verifies Latte D1/D2 display controller CRTC blanking/master enable, overlay plane
// update-lock latching (D*OVL_UPDATE_LOCK), and global/per-pixel alpha blender registers.
#include "console/memory.h"
#include "console/latte/latte.h"
#include "console/latte/gpu/gpu.h"
#include <cstdio>

static bool Check(bool cond, const char* msg) {
    if (!cond) { std::fprintf(stderr, "FAIL: %s\n", msg); return false; }
    return true;
}

int main() {
    console::Bus bus;
    auto& gpu = bus.HW().Gpu();

    auto testPipe = [&](uint32_t base, bool isDrc) -> bool {
        auto getSurf = [&]() { return isDrc ? gpu.GetDrcSurface() : gpu.GetTvSurface(); };

        // 1. Default state before programming
        auto s = getSurf();
        if (!Check(!s.enabled && !s.ovlEnabled, "default disabled")) return false;
        if (!Check(s.grphAlpha == 0xFF && s.ovlAlpha == 0x00 && s.alphaControl == 0x02, "default alpha")) return false;

        // 2. Program active primary scanout (as AVM / GX2 does)
        gpu.Write32(base + 0x080u, 0x10400311u); // CRTC_MASTER_EN = 1
        gpu.Write32(base + 0x084u, 0x00000000u); // BLANK_DATA_EN = 0
        gpu.Write32(base + 0x100u, 1u);          // GRPH_ENABLE = 1
        gpu.Write32(base + 0x110u, 0x17500000u); // PRIMARY_SURFACE_ADDRESS
        gpu.Write32(base + 0x120u, isDrc ? 896u : 1280u);
        gpu.Write32(base + 0x12Cu, 0u);
        gpu.Write32(base + 0x130u, 0u);
        gpu.Write32(base + 0x134u, isDrc ? 854u : 1280u);
        gpu.Write32(base + 0x138u, isDrc ? 480u : 720u);
        s = getSurf();
        if (!Check(s.enabled && !s.ovlEnabled, "primary enabled")) return false;
        if (!Check(s.primaryAddr == 0x17500000u && s.width == (isDrc ? 854u : 1280u) && s.height == (isDrc ? 480u : 720u), "primary geometry")) return false;

        // 3. D*OVL_UPDATE_LOCK (bit 16) defers latching until cleared
        gpu.Write32(base + 0x1ACu, 0x00010000u); // lock
        gpu.Write32(base + 0x180u, 1u);          // OVL_ENABLE = 1
        gpu.Write32(base + 0x184u, 0x00400002u); // OVL_CONTROL
        gpu.Write32(base + 0x190u, 0x00000000u); // OVL_SURFACE_ADDRESS = 0 (black fade)
        gpu.Write32(base + 0x198u, isDrc ? 896u : 1280u);
        gpu.Write32(base + 0x1A4u, 0x00000000u);
        gpu.Write32(base + 0x1A8u, isDrc ? 0x035601E0u : 0x050002D0u);
        gpu.Write32(base + 0x308u, 0x00000000u);
        gpu.Write32(base + 0x30Cu, 0x00000002u); // Global Alpha
        s = getSurf();
        if (!Check(!s.ovlEnabled, "overlay must not latch while D*OVL_UPDATE_LOCK is set")) return false;

        gpu.Write32(base + 0x1ACu, 0x00000000u); // unlock -> latch
        s = getSurf();
        if (!Check(s.ovlEnabled && s.ovlAddr == 0u, "overlay latched on unlock")) return false;
        if (!Check(s.ovlWidth == (isDrc ? 854u : 1280u) && s.ovlHeight == (isDrc ? 480u : 720u), "overlay geometry")) return false;
        if (!Check(s.alphaControl == 0x02u && s.grphAlpha == 0xFF && s.ovlAlpha == 0x00, "initial fade alpha")) return false;

        // 4. Unlocked fade ramp (as AVMExit writes on each vsync)
        const uint8_t steps[] = {200, 175, 150, 125, 100, 75, 50, 25, 0};
        for (uint8_t ga : steps) {
            uint8_t oa = uint8_t(255u - ga);
            gpu.Write32(base + 0x304u, ga);
            gpu.Write32(base + 0x308u, oa);
            s = getSurf();
            if (!Check(s.ovlEnabled && s.grphAlpha == ga && s.ovlAlpha == oa, "fade step latched")) return false;
        }

        // 5. D*CRTC_BLANK_CONTROL bit 8 (BLANK_DATA_EN) blanks both planes
        gpu.Write32(base + 0x084u, 0x00000100u);
        s = getSurf();
        if (!Check(!s.enabled && !s.ovlEnabled, "BLANK_DATA_EN blanks primary and overlay")) return false;
        gpu.Write32(base + 0x084u, 0x00000000u);
        s = getSurf();
        if (!Check(s.enabled && s.ovlEnabled, "unblank restores primary and overlay")) return false;

        // 6. D*CRTC_CONTROL bit 0 (CRTC_MASTER_EN = 0) turns off both planes (AVMExit end)
        gpu.Write32(base + 0x080u, 0x10400310u);
        s = getSurf();
        if (!Check(!s.enabled && !s.ovlEnabled, "CRTC_MASTER_EN=0 disables primary and overlay")) return false;

        return true;
    };

    if (!testPipe(0x6000u, false)) return 1;
    if (!testPipe(0x6800u, true)) return 2;
    return 0;
}
