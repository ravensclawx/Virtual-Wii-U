#include "app/screens.h"
#include "app/png.h"
#include "app/window.h"
#include "console/console.h"
#include "console/latte/latte.h"
#include "console/memory.h"
#include "gamepad/gamepad.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace app {

Screens::Screens()
    : padFb_(size_t(gamepad::kScreenWidth) * gamepad::kScreenHeight * 4, 0x18), tvFb_(1280 * 720 * 4, 0x10), drcFb_(854 * 480 * 4, 0x18) {}

void Screens::Present(console::Console* boardOrNone, Window& window) {
    if (!window.Visible()) return;  // The scheduler feeds the GamePad independently.
    if (!boardOrNone) {
        Window::Screen tv{}, pad{nullptr, gamepad::kScreenWidth, gamepad::kScreenHeight, padFb_.data()};
        tv.poweredOff = true;
        pad.poweredOff = !gamepad::Running() || !gamepad::Screen(padFb_.data());
        window.Present(tv, pad);
        return;
    }
    console::Console& board = *boardOrNone;
    console::Bus& bus = board.bus;
    auto& padFb = padFb_; auto& tvFb = tvFb_; auto& drcFb = drcFb_; auto& scanCols = scanCols_;
    const bool padOn = board.GamepadOn();
    // Straight from guest memory, one pass (this runs on the CPU thread for every frame shown while
    // a title draws into memory, such as the loading screens, or when a display pipe is blanked/disabled).
    auto scanSurface = [&](const console::LatteGpu::DisplaySurface& s, std::vector<uint8_t>& dst, uint32_t maxW, uint32_t maxH) {
        if (!s.enabled && !s.ovlEnabled) {
            std::fill(dst.begin(), dst.end(), uint8_t(0));
            for (size_t i = 3; i < dst.size(); i += 4) dst[i] = 0xFF;
            return;
        }
        if (s.enabled && s.primaryAddr != 0) {
            bus.HW().Gpu().FlushScanout(s.primaryAddr);
            const uint32_t w = s.width, h = s.height;
            if (w == 0 || h == 0 || w > 4096u || h > 4096u) return;
            const uint32_t pitch = (s.pitch > 0) ? s.pitch : w;
            const uint8_t* src = bus.GetPhysPtr(s.primaryAddr, pitch * h * 4u);
            if (!src) return;
            const bool sameW = (w == maxW);
            if (!sameW) {
                scanCols.resize(maxW);
                for (uint32_t x = 0; x < maxW; x++) scanCols[x] = uint32_t(uint64_t(x) * w / maxW);
            }
            for (uint32_t y = 0; y < maxH; y++) {
                const uint8_t* row = src + size_t(uint64_t(y) * h / maxH) * pitch * 4u;
                uint8_t* out = dst.data() + size_t(y) * maxW * 4u;
                // RGBA8888 in memory order; preserve alpha if overlay blending needs it.
                for (uint32_t x = 0; x < maxW; x++) {
                    uint32_t px;
                    std::memcpy(&px, row + size_t(sameW ? x : scanCols[x]) * 4u, 4u);
                    if (!s.ovlEnabled) px |= 0xFF000000u;
                    std::memcpy(out + size_t(x) * 4u, &px, 4u);
                }
            }
        } else {
            std::fill(dst.begin(), dst.end(), uint8_t(0));
        }
        if (s.ovlEnabled) {
            const uint32_t mode = s.alphaControl & 3u;
            const bool premult = (s.alphaControl & (1u << 8)) != 0;
            const bool inv = (s.alphaControl & (1u << 16)) != 0;
            const uint32_t ow = s.ovlWidth ? s.ovlWidth : maxW;
            const uint32_t oh = s.ovlHeight ? s.ovlHeight : maxH;
            const uint8_t* ovlSrc = nullptr;
            uint32_t ovlPitch = ow;
            if (s.ovlAddr != 0 && ow > 0 && oh > 0 && ow <= 4096u && oh <= 4096u) {
                bus.HW().Gpu().FlushScanout(s.ovlAddr);
                ovlPitch = s.ovlPitch ? s.ovlPitch : ow;
                ovlSrc = bus.GetPhysPtr(s.ovlAddr, ovlPitch * oh * 4u);
            }
            const uint32_t ga = s.grphAlpha, oa = s.ovlAlpha;
            for (uint32_t y = 0; y < maxH; y++) {
                uint8_t* out = dst.data() + size_t(y) * maxW * 4u;
                const uint8_t* ovlRow = ovlSrc ? (ovlSrc + size_t(uint64_t(y) * oh / maxH) * ovlPitch * 4u) : nullptr;
                for (uint32_t x = 0; x < maxW; x++) {
                    uint8_t* px = out + size_t(x) * 4u;
                    const uint32_t ox = ovlRow ? uint32_t(uint64_t(x) * ow / maxW) : 0u;
                    const uint8_t or_ = ovlRow ? ovlRow[ox * 4 + 0] : 0;
                    const uint8_t og  = ovlRow ? ovlRow[ox * 4 + 1] : 0;
                    const uint8_t ob  = ovlRow ? ovlRow[ox * 4 + 2] : 0;
                    const uint8_t oal = ovlRow ? ovlRow[ox * 4 + 3] : 0;
                    uint32_t wg = ga, wo = oa;
                    if (mode == 1u) {
                        uint32_t a = inv ? (255u - px[3]) : uint32_t(px[3]);
                        wg = premult ? 255u : a;
                        wo = 255u - a;
                    } else if (mode == 3u) {
                        uint32_t a = inv ? (255u - oal) : uint32_t(oal);
                        wo = premult ? 255u : a;
                        wg = 255u - a;
                    }
                    px[0] = uint8_t(std::min<uint32_t>(255u, (uint32_t(px[0]) * wg + uint32_t(or_) * wo + 127u) / 255u));
                    px[1] = uint8_t(std::min<uint32_t>(255u, (uint32_t(px[1]) * wg + uint32_t(og)  * wo + 127u) / 255u));
                    px[2] = uint8_t(std::min<uint32_t>(255u, (uint32_t(px[2]) * wg + uint32_t(ob)  * wo + 127u) / 255u));
                    px[3] = 0xFF;
                }
            }
        }
    };
    auto buildScreen = [&](const console::LatteGpu::DisplaySurface& s, std::vector<uint8_t>& fb, uint32_t defW, uint32_t defH) -> Window::Screen {
        auto& g = bus.HW().Gpu();
        void* tex = (s.enabled && s.primaryAddr) ? g.ScanoutTexture(s.primaryAddr) : nullptr;
        void* ovlTex = (s.ovlEnabled && s.ovlAddr) ? g.ScanoutTexture(s.ovlAddr) : nullptr;
        // Straight from the renderer: the primary plane is its picture, and the overlay is off, black (address 0) or
        // also its picture. The window blends the two.
        if (tex && (!s.ovlEnabled || s.ovlAddr == 0 || ovlTex != nullptr)) {
            return {
                tex, s.width ? s.width : defW, s.height ? s.height : defH, fb.data(),
                ovlTex, s.ovlWidth ? s.ovlWidth : defW, s.ovlHeight ? s.ovlHeight : defH,
                float(s.grphAlpha) / 255.0f, float(s.ovlAlpha) / 255.0f, s.alphaControl, s.ovlEnabled
            };
        }
        scanSurface(s, fb, defW, defH);
        return {nullptr, defW, defH, fb.data()};
    };
    auto& g = bus.HW().Gpu();
    auto tv = g.GetTvSurface();
    auto drc = g.GetDrcSurface();
    Window::Screen tvScreen{};
    if (bus.CompatWindow()) {
        uint32_t w = 0, h = 0;
        if (board.ReadTvPicture(wiiFb_, w, h)) tvScreen = {nullptr, w, h, wiiFb_.data()};
        else tvScreen.poweredOff = true;
    } else {
        tvScreen = buildScreen(tv, tvFb, 1280u, 720u);
    }
    // The lower pane is the GamePad's own screen. Without the built-in GamePad (none started, or one outside
    // this process) it shows the picture the console puts out for it.
    if (padOn) {
        Window::Screen pad{nullptr, gamepad::kScreenWidth, gamepad::kScreenHeight, padFb.data()};
        pad.poweredOff = !gamepad::Screen(padFb.data());
        window.Present(tvScreen, pad);
        return;
    }
    Window::Screen drcScreen{};
    if (bus.CompatWindow()) {
        uint32_t w = 0, h = 0;
        if (board.ReadGamepadPicture(drcFb, w, h)) drcScreen = {nullptr, w, h, drcFb.data()};
        else drcScreen.poweredOff = true;
    } else {
        drcScreen = buildScreen(drc, drcFb, 854u, 480u);
    }
    window.Present(tvScreen, drcScreen);
}

void Screens::Write(console::Console* board, const std::string& prefix) {
    const bool padOn = board ? board->GamepadOn() : gamepad::Running();
    auto write = [](const std::string& path, const uint8_t* rgba, uint32_t w, uint32_t h) {
        if (WritePng(path, rgba, w, h)) std::printf("[SCREENSHOT] %s (%ux%u)\n", path.c_str(), w, h);
        else std::printf("[SCREENSHOT] could not write %s\n", path.c_str());
    };
    auto writeBlack = [&](const std::string& path, uint32_t w, uint32_t h) {
        std::vector<uint8_t> blk(size_t(w) * h * 4, 0);
        for (size_t i = 3; i < blk.size(); i += 4) blk[i] = 0xFF;
        write(path, blk.data(), w, h);
    };
    std::vector<uint8_t> img;
    uint32_t w = 0, h = 0;
    if (board && board->ReadTvPicture(img, w, h)) write(prefix + "_tv.png", img.data(), w, h);
    else writeBlack(prefix + "_tv.png", 1280, 720);
    if (board && board->ReadGamepadPicture(img, w, h)) write(prefix + "_drc.png", img.data(), w, h);
    else writeBlack(prefix + "_drc.png", 854, 480);
    // _drc is the picture the console puts out for the GamePad; _pad is what the GamePad's screen shows.
    if (padOn) { std::vector<uint8_t> pad(size_t(gamepad::kScreenWidth) * gamepad::kScreenHeight * 4); gamepad::Screen(pad.data()); write(prefix + "_pad.png", pad.data(), gamepad::kScreenWidth, gamepad::kScreenHeight); }
    std::fflush(stdout);
}

}
