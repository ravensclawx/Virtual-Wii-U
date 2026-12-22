#include "remote/wii_remote.h"
#include "host/platform.h"
#include "console/console.h"
#include "debug/switches.h"
#include "console/boot.h"
#include "console/scheduler.h"
#include "air/air.h"
#include "air/world_clock.h"
#include "console/drh/wifi.h"
#include "host/radio/usb_air_bridge.h"
#include "console/latte/starbuck.h"
#include "console/memory.h"
#include "cpu/powerpc/cpu.h"
#include "cpu/powerpc/jit.h"
#include "gamepad/gamepad.h"
#include "console/latte/latte.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <pthread.h>
#include <string>
#include <thread>
#include <vector>

namespace console {

namespace {

// Applies the AMD RV770 / Latte display controller hardware overlay blender (D*OVL + D*GRPH_ALPHA/D*OVL_ALPHA)
// onto an RGBA8 primary frame buffer of size w x h.
void ApplyOverlayBlend(Bus& bus, const LatteGpu::DisplaySurface& s, std::vector<uint8_t>& rgba, uint32_t w, uint32_t h) {
    if (!s.ovlEnabled || rgba.size() < size_t(w) * h * 4u) return;
    const uint32_t mode = s.alphaControl & 3u;
    const bool premult = (s.alphaControl & (1u << 8)) != 0;
    const bool inv = (s.alphaControl & (1u << 16)) != 0;

    // Fast path: Global Alpha mode (2) with null/black overlay surface (used by AVMExit shutdown fade-to-black).
    if (mode == 2u && s.ovlAddr == 0) {
        const uint32_t g = s.grphAlpha;
        const size_t n = size_t(w) * h;
        uint8_t* p = rgba.data();
        if (g == 0u) {
            for (size_t i = 0; i < n; i++) {
                p[i * 4 + 0] = 0; p[i * 4 + 1] = 0; p[i * 4 + 2] = 0; p[i * 4 + 3] = 0xFF;
            }
        } else if (g < 255u) {
            for (size_t i = 0; i < n; i++) {
                p[i * 4 + 0] = uint8_t((uint32_t(p[i * 4 + 0]) * g + 127u) / 255u);
                p[i * 4 + 1] = uint8_t((uint32_t(p[i * 4 + 1]) * g + 127u) / 255u);
                p[i * 4 + 2] = uint8_t((uint32_t(p[i * 4 + 2]) * g + 127u) / 255u);
                p[i * 4 + 3] = 0xFF;
            }
        }
        return;
    }

    // General path: overlay plane backed by a surface in GPU/guest memory (or black if ovlAddr == 0).
    const uint32_t ow = s.ovlWidth ? s.ovlWidth : w;
    const uint32_t oh = s.ovlHeight ? s.ovlHeight : h;
    std::vector<uint8_t> ovlGpu;
    const uint8_t* ovlSrc = nullptr;
    uint32_t ovlPitch = ow;
    if (s.ovlAddr != 0 && ow > 0 && oh > 0 && ow <= 4096u && oh <= 4096u) {
        if (bus.HW().Gpu().ReadScanoutRgba8(s.ovlAddr, ow, oh, ovlGpu)) {
            ovlSrc = ovlGpu.data();
            ovlPitch = ow;
        } else {
            bus.HW().Gpu().FlushScanout(s.ovlAddr);
            ovlPitch = s.ovlPitch ? s.ovlPitch : ow;
            ovlSrc = bus.GetPhysPtr(s.ovlAddr, ovlPitch * oh * 4u);
        }
    }

    const uint32_t y0 = std::min(s.ovlStartY, h);
    const uint32_t y1 = std::min(s.ovlStartY + oh, h);
    const uint32_t x0 = std::min(s.ovlStartX, w);
    const uint32_t x1 = std::min(s.ovlStartX + ow, w);
    const uint32_t ga = s.grphAlpha, oa = s.ovlAlpha;

    for (uint32_t y = y0; y < y1; y++) {
        uint8_t* dstRow = rgba.data() + size_t(y) * w * 4u;
        const uint8_t* ovlRow = ovlSrc ? (ovlSrc + size_t(y - s.ovlStartY) * ovlPitch * 4u) : nullptr;
        for (uint32_t x = x0; x < x1; x++) {
            uint8_t* px = dstRow + size_t(x) * 4u;
            const uint8_t or_ = ovlRow ? ovlRow[(x - s.ovlStartX) * 4 + 0] : 0;
            const uint8_t og  = ovlRow ? ovlRow[(x - s.ovlStartX) * 4 + 1] : 0;
            const uint8_t ob  = ovlRow ? ovlRow[(x - s.ovlStartX) * 4 + 2] : 0;
            const uint8_t oal = ovlRow ? ovlRow[(x - s.ovlStartX) * 4 + 3] : 0;
            uint32_t wGrph = ga, wOvl = oa;
            if (mode == 1u) { // Per-pixel graphic alpha
                uint32_t a = inv ? (255u - px[3]) : uint32_t(px[3]);
                wGrph = premult ? 255u : a;
                wOvl = 255u - a;
            } else if (mode == 3u) { // Per-pixel overlay alpha
                uint32_t a = inv ? (255u - oal) : uint32_t(oal);
                wOvl = premult ? 255u : a;
                wGrph = 255u - a;
            }
            px[0] = uint8_t(std::min<uint32_t>(255u, (uint32_t(px[0]) * wGrph + uint32_t(or_) * wOvl + 127u) / 255u));
            px[1] = uint8_t(std::min<uint32_t>(255u, (uint32_t(px[1]) * wGrph + uint32_t(og)  * wOvl + 127u) / 255u));
            px[2] = uint8_t(std::min<uint32_t>(255u, (uint32_t(px[2]) * wGrph + uint32_t(ob)  * wOvl + 127u) / 255u));
            px[3] = 0xFF;
        }
    }
}

// Copies a display controller surface out of guest memory at its own size (a title may give the
// TV controller a 1920x1080 surface; the controller's scaler fits it to the output mode).
bool ReadSurface(Bus& bus, const LatteGpu::DisplaySurface& s, std::vector<uint8_t>& dst, uint32_t& w, uint32_t& h) {
    if (!s.enabled && !s.ovlEnabled) return false;
    if (s.enabled && s.primaryAddr != 0) {
        bus.HW().Gpu().FlushScanout(s.primaryAddr);
        if (s.width == 0 || s.height == 0 || s.width > 4096u || s.height > 4096u) return false;
        const uint32_t pitch = (s.pitch > 0) ? s.pitch : s.width;
        const uint8_t* src = bus.GetPhysPtr(s.primaryAddr, pitch * s.height * 4u);
        if (!src) return false;
        w = s.width; h = s.height;
        dst.resize(size_t(w) * h * 4u);
        for (uint32_t y = 0; y < h; y++) {
            const uint8_t* row = src + size_t(y) * pitch * 4u;
            uint8_t* out = dst.data() + size_t(y) * w * 4u;
            for (uint32_t x = 0; x < w; x++) {
                // Wii U D1/D2 RGBA8888 scanout (preserve alpha until overlay blend)
                out[x * 4 + 0] = row[x * 4 + 0];
                out[x * 4 + 1] = row[x * 4 + 1];
                out[x * 4 + 2] = row[x * 4 + 2];
                out[x * 4 + 3] = s.ovlEnabled ? row[x * 4 + 3] : 0xFF;
            }
        }
    } else {
        w = s.ovlWidth ? s.ovlWidth : s.width;
        h = s.ovlHeight ? s.ovlHeight : s.height;
        if (w == 0 || h == 0 || w > 4096u || h > 4096u) return false;
        dst.assign(size_t(w) * h * 4u, 0);
    }
    if (s.ovlEnabled) ApplyOverlayBlend(bus, s, dst, w, h);
    return true;
}

void ScaleRgba8(const uint8_t* src, uint32_t sw, uint32_t sh, std::vector<uint8_t>& dst, uint32_t dw, uint32_t dh) {
    dst.resize(size_t(dw) * dh * 4);
    if (sw == dw && sh == dh) {
        std::memcpy(dst.data(), src, dst.size());
        return;
    }
    const uint32_t xStep = (sw > 1 && dw > 1) ? (((sw - 1u) << 16) / (dw - 1u)) : 0u;
    const uint32_t yStep = (sh > 1 && dh > 1) ? (((sh - 1u) << 16) / (dh - 1u)) : 0u;
    for (uint32_t y = 0; y < dh; ++y) {
        const uint32_t sy16 = (sh == dh) ? (y << 16) : (y * yStep);
        const uint32_t y0 = sy16 >> 16;
        const uint32_t y1 = std::min(y0 + 1u, sh - 1u);
        const uint32_t fy = sy16 & 0xFFFFu;
        const uint32_t iy = 65536u - fy;
        const uint8_t* row0 = src + size_t(y0) * sw * 4;
        const uint8_t* row1 = src + size_t(y1) * sw * 4;
        uint8_t* out = dst.data() + size_t(y) * dw * 4;
        if (fy == 0) {
            for (uint32_t x = 0; x < dw; ++x) {
                const uint32_t sx16 = x * xStep;
                const uint32_t x0 = sx16 >> 16;
                const uint32_t x1 = std::min(x0 + 1u, sw - 1u);
                const uint32_t fx = sx16 & 0xFFFFu;
                const uint32_t ix = 65536u - fx;
                const uint8_t* p0 = row0 + size_t(x0) * 4;
                const uint8_t* p1 = row0 + size_t(x1) * 4;
                out[0] = uint8_t((p0[0] * ix + p1[0] * fx + 32768u) >> 16);
                out[1] = uint8_t((p0[1] * ix + p1[1] * fx + 32768u) >> 16);
                out[2] = uint8_t((p0[2] * ix + p1[2] * fx + 32768u) >> 16);
                out[3] = 255;
                out += 4;
            }
        } else {
            for (uint32_t x = 0; x < dw; ++x) {
                const uint32_t sx16 = x * xStep;
                const uint32_t x0 = sx16 >> 16;
                const uint32_t x1 = std::min(x0 + 1u, sw - 1u);
                const uint32_t fx = sx16 & 0xFFFFu;
                const uint32_t ix = 65536u - fx;
                const uint8_t* p00 = row0 + size_t(x0) * 4;
                const uint8_t* p01 = row0 + size_t(x1) * 4;
                const uint8_t* p10 = row1 + size_t(x0) * 4;
                const uint8_t* p11 = row1 + size_t(x1) * 4;
                for (int c = 0; c < 3; ++c) {
                    const uint32_t top = (p00[c] * ix + p01[c] * fx + 32768u) >> 16;
                    const uint32_t bot = (p10[c] * ix + p11[c] * fx + 32768u) >> 16;
                    out[c] = uint8_t((top * iy + bot * fy + 32768u) >> 16);
                }
                out[3] = 255;
                out += 4;
            }
        }
    }
}

// In Wii compatibility mode, AVM's set_dc_to_compat blanks both Cafe R600 CRTCs
// (D1/D2CRTC_BLANK_CONTROL = 0x100) and muxes Hollywood's Video Interface (VI)
// through Latte's scaler to the 854x480 DRH video input.
bool ReadCompatGamepadPicture(Bus& bus, std::vector<uint8_t>& out, uint32_t& w, uint32_t& h) {
    std::vector<uint8_t> vi;
    uint32_t sw = 0, sh = 0;
    if (!bus.HW().VideoInterface().Picture(bus, vi, sw, sh) || !sw || !sh) return false;
    ScaleRgba8(vi.data(), sw, sh, out, 854u, 480u);
    w = 854u;
    h = 480u;
    return true;
}

}

uint64_t Console::ElapsedTb() const { return priorTb_ + espresso[1]->ElapsedTicks(); }
uint64_t Console::ElapsedSteps() const { return priorSteps_ + espresso[0]->steps + espresso[1]->steps + espresso[2]->steps; }

void Console::PressSync() {
    prepareControllers = true;
    bus.HW().PressSync();
}
void Console::PressPower() { bus.HW().PressPower(); }
void Console::PressEject() { bus.HW().PressEject(); }

bool Console::ReadTvPicture(std::vector<uint8_t>& rgba, uint32_t& w, uint32_t& h) {
    if (bus.CompatWindow()) return bus.HW().VideoInterface().Picture(bus, rgba, w, h);
    return ReadSurface(bus, bus.HW().Gpu().GetTvSurface(), rgba, w, h);
}

bool Console::ReadGamepadPicture(std::vector<uint8_t>& rgba, uint32_t& w, uint32_t& h) {
    if (bus.CompatWindow()) return ReadCompatGamepadPicture(bus, rgba, w, h);
    return ReadSurface(bus, bus.HW().Gpu().GetDrcSurface(), rgba, w, h);
}

void Console::FeedDrhPicture() {
    if (!bus.HW().DrhWantsPicture()) return;
    if (bus.CompatWindow()) {
        uint32_t w = 0, h = 0;
        if (ReadCompatGamepadPicture(bus, drhPicture_, w, h)) bus.HW().SetDrhPicture(drhPicture_);
        return;
    }
    auto drc = bus.HW().Gpu().GetDrcSurface();
    if (drc.enabled && drc.primaryAddr && drc.width == 854 && drc.height == 480 &&
        bus.HW().Gpu().ReadScanoutRgba8(drc.primaryAddr, 854, 480, drhPicture_, true)) {
        if (drc.ovlEnabled) ApplyOverlayBlend(bus, drc, drhPicture_, 854, 480);
        bus.HW().SetDrhPicture(drhPicture_);
        return;
    }
    uint32_t w = 0, h = 0;
    if (ReadGamepadPicture(drhPicture_, w, h) && w == 854 && h == 480) bus.HW().SetDrhPicture(drhPicture_);
}

// One stay of the console with its power on: from the boot chain to the moment the power goes or the host
// stops the run. Every chip is built here and gone at the end, as a chip without power keeps nothing; what the
// clock chip and the power controller keep on their own supply goes in and comes out through `kept`.
console::Bus::Ram& KeptRam() { static console::Bus::Ram r; return r; }

struct PowerCycle {
    enum class End { Stopped, PoweredOff, Reset, Failed };

    static End Run(const Config& cfg, Host& host, Latte::Kept& kept, PowerCause cause, uint64_t& tb, uint64_t& steps, bool& padOn) {
        const std::string consoleDir = cfg.root + "/system/console";

        console::Bus bus;
        bus.LoadOTP(consoleDir + "/otp.bin");
        bus.LoadSEEPROM(consoleDir + "/seeprom.bin");
        auto mount = [&](const char* name, auto load) {
            if ((bus.*load)(consoleDir + "/" + name)) return true;
            host.StorageOpenFailed(name);
            return false;
        };
        if (!mount("slc.bin", &Bus::LoadSLC) || !mount("slccmpt.bin", &Bus::LoadSLCCMPT) ||
            !mount("mlc.bin", &Bus::LoadMLC)) return End::Failed;
        bus.HW().Restore(kept);
        bus.HW().SetTvSurround(cfg.tvSurround || debug::On("tv.surround"));
        bus.HW().SetCustomNetwork(cfg.customNetwork);
        if (cfg.bluetooth == BluetoothMode::UsbPassthrough || debug::On("bt.passthrough")) {
            const uint16_t btVid = uint16_t(cfg.usbBtVidPid >> 16);
            const uint16_t btPid = uint16_t(cfg.usbBtVidPid & 0xFFFFu);
            bus.HW().EnableBluetoothPassthrough(btVid, btPid, consoleDir + "/bt_passthrough_memory.bin");
        }
        if (cause == PowerCause::Reset) bus.GiveRam(std::move(KeptRam()));
        uint32_t entry = 0;
        if (!StarbuckBootChain(bus, entry, cause, &kept.bootInfo)) return End::Failed;

        bus.HW().SetTimeSlaved(true);   // Latte time follows the Espresso timebase
        console::Starbuck cpu(bus);
        bus.HW().armTranslate = [&cpu](uint32_t va, uint32_t& pa) { return cpu.TranslateAddress(va, false, false, pa); };
        cpu.Reset(entry);

        espresso::EspressoCore ppc0(bus, 0), ppc1(bus, 1), ppc2(bus, 2);
        espresso::EspressoCore* ppcCores[3] = { &ppc0, &ppc1, &ppc2 };
        Console board(cfg, bus, cpu, ppcCores);
        for (auto* core : ppcCores) core->sharedTb = &board.sharedTb;
        board.priorTb_ = tb;            // the host's clocks go on from where the last stay ended
        board.priorSteps_ = steps;
        board.padOn_ = padOn;

        bus.HW().SetEspressoHaltCallback([&]() { for (auto* core : ppcCores) core->halted = true; });
        bus.HW().SetEspressoResetCallback([&]() {
            // The security processor has released the main processor from reset: its boot ROM runs (console/boot.h),
            // hardware reset clears Espresso's instruction cache, then the boot core starts at the image body.
            uint32_t entry;
            const char* missingKey = nullptr;
            if (!EspressoBootRom(bus, consoleDir, entry, missingKey)) {
                if (missingKey) host.MissingBootKey(missingKey);
                return false;
            }
            espresso::jit::NotifyFlushAll();
            board.priorTb_ = board.ElapsedTb();
            board.priorSteps_ = board.ElapsedSteps();
            board.sharedTb.store(0, std::memory_order_release);
            for (auto* core : ppcCores) {
                core->Reset(entry);
                core->halted = bus.CompatWindow() && core != &ppc1;
            }
            return true;
        });

        // The GamePad host chip (DRH) gets its firmware, and the first time the GamePad is switched on. The two
        // meet on the air (air/air.h) and nowhere else. With the air on UDP the station is outside this process
        // and the built-in GamePad stays off.
        if (cfg.gamepad != GamepadMode::None) {
            const std::string drhFw = consoleDir + "/drh_fw.bin";
            if (cfg.gamepad == GamepadMode::External) air_listen_udp(cfg.airAddress.c_str(), cfg.airPort);
            else if (cfg.gamepad == GamepadMode::UsbWifi && !host::radio::UsbAirBridge::Instance().Active()) {
                std::string radioErr;
                if (!host::radio::UsbAirBridge::Instance().Start(cfg.usbWifiLocation, radioErr)) {
                    std::printf("[USB-WIFI] Could not start USB Wi-Fi SoftAP: %s\n", radioErr.c_str());
                }
            }
            if (!std::filesystem::exists(drhFw)) std::printf("[DRH] %s is missing: no GamePad host chip on the bus\n", drhFw.c_str());
            else if (bus.HW().PowerDrh(drhFw, consoleDir + "/drh_flash.bin") && cfg.gamepad == GamepadMode::BuiltIn && !air_external() && !padOn) {
                std::string error;
                const char* mode = debug::Value("pad.mode");   // experiments: the start mode the button controller gives
                padOn = board.padOn_ = gamepad::Start(cfg.root + "/system/gamepad", true, cfg.padOnAfter, error, mode ? std::atoi(mode) : 0);
                if (!padOn) std::printf("[GAMEPAD] %s: the GamePad stays off\n", error.c_str());
            }
            // Capture the fresh 854x480 DRC picture right at Latte's exact 59.94 Hz vsync (zero 1-frame-stale lag,
            // direct GPU readback without touching guest RAM).
            bus.HW().SetDrhCaptureCallback([&bus](std::vector<uint8_t>& out) -> bool {
                if (bus.CompatWindow()) {
                    uint32_t w = 0, h = 0;
                    return ReadCompatGamepadPicture(bus, out, w, h);
                }
                auto drc = bus.HW().Gpu().GetDrcSurface();
                if (!drc.enabled && !drc.ovlEnabled) return false;
                if (drc.enabled && drc.primaryAddr && drc.width == 854 && drc.height == 480 &&
                    bus.HW().Gpu().ReadScanoutRgba8(drc.primaryAddr, 854, 480, out, true)) {
                    if (drc.ovlEnabled) ApplyOverlayBlend(bus, drc, out, 854, 480);
                    return true;
                }
                uint32_t w = 0, h = 0;
                return ReadSurface(bus, drc, out, w, h) && w == 854 && h == 480;
            });
        }
        // The host's loudspeaker for the television is fed by the console's TV output. (The GamePad's own gets the
        // console's GamePad sound only through the host chip, the air and the GamePad's firmware.)
        if (host.PowerOn(board))
            bus.HW().SetAudioCallback([&host](const auto& tv, int channels, const auto&) { host.TvSound(tv.data(), size_t(144) * 2 * size_t(channels), channels); });

        const auto started = RunProcessors(board, host);

        const bool off = bus.HW().PowerOffAsked() && !host.StopAsked();
        const bool reset = off && bus.HW().ResetAsked();
        if (reset) {
            // Wii IOS uses this range as ordinary memory. Only IOSU
            // provides a Cafe boot record for the next reset.
            kept.bootInfo.clear();
            if (!bus.CompatWindow()) {
                kept.bootInfo.resize(0x58);
                for (uint32_t i = 0; i < 0x58; ++i)
                    kept.bootInfo[i] = bus.Read8(0x100FFFA8u + i);
            }
        }
        FinishRun(board, started, steps);
        if (cpu.halted) cpu.DumpState();
        host.PowerOff();
        bus.HW().SetAudioCallback(nullptr);
        bus.HW().Save(kept);
        tb = board.ElapsedTb();
        steps = board.ElapsedSteps();
        if (reset) KeptRam() = bus.TakeRam();
        return reset ? End::Reset : off ? End::PoweredOff : End::Stopped;
    }
};

namespace {

// The console in stand-by: no processor runs. What still has power: the clock chip and the power controller
// (their registers are in `kept`), the POWER button, and the GamePad host chip's Wi-Fi module, which listens
// for the GamePad's wake packet (drh/wifi.h). Time goes on at the host's pace. Returns what woke the console;
// false when the host stops the run instead.
bool Standby(const Config& cfg, Host& host, Latte::Kept& kept, uint64_t& tb, PowerCause& cause) {
    const uint32_t timer = Smc::StandbyTimer(kept.smc);
    double left = double(timer);
    if (timer) std::printf("[POWER] the console is in stand-by; the power controller's timer wakes it in %u s\n", timer);
    else std::printf("[POWER] the console is in stand-by\n");
    std::fflush(stdout);
    const bool module = cfg.gamepad != GamepadMode::None && std::filesystem::exists(cfg.root + "/system/console/drh_fw.bin");
    auto last = std::chrono::steady_clock::now();
    uint64_t shown = gamepad::ScreenGeneration();
    if (host.HasScreens()) host.ShowScreens(); // clear the TV even if the GamePad is off
    double tbPart = 0, tickPart = 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        const auto now = std::chrono::steady_clock::now();
        const double dt = std::chrono::duration<double>(now - last).count();
        last = now;
        if (!host.Paused()) {
            tbPart += dt * 62156250.0; const uint64_t t = uint64_t(tbPart); tbPart -= double(t); tb += t;
            tickPart += dt * 1898437.5; const uint64_t k = uint64_t(tickPart); tickPart -= double(k); world_clock_add_ticks(k);
            left -= dt;
        }
        if (host.Service(tb) || host.StopAsked()) return false;
        host.TakeSyncPress(); host.TakeDumpRequest();
        if (host.TakeEjectPress()) TheDiscSlot().Eject();     // nothing there to take them
        const auto generation = gamepad::ScreenGeneration();
        if (host.HasScreens() && generation != shown) { shown = generation; host.ShowScreens(); }
        const bool wake = module && DrhWifiStandbyPoll();
        if (host.Paused()) continue;
        if (host.TakePowerPress()) { cause = PowerCause::PowerButton; std::printf("[POWER] the POWER button switches the console on\n"); break; }
        if (remote::CallsSleepingConsole(cfg.root + "/system/console/")) { cause = PowerCause::Bluetooth; std::printf("[POWER] a paired controller's call switches the console on\n"); break; }
        if (wake) { cause = PowerCause::Gamepad; std::printf("[POWER] the GamePad's wake packet switches the console on\n"); break; }
        if (timer && left <= 0) { cause = PowerCause::Timer; std::printf("[POWER] the power controller's timer switches the console on\n"); break; }
    }
    Smc::ClearStandbyTimer(kept.smc);
    std::fflush(stdout);
    return true;
}

}

int Run(const Config& cfg, Host& host) {
    host::SetThreadName("Machine");
    host::SetThreadInteractive();
    Latte::Kept kept;
    PowerCause cause = PowerCause::First;
    uint64_t tb = 0, steps = 0;
    bool padOn = false;
    int status = 0;
    const std::string consoleDir = cfg.root + "/system/console";
    // Prepare the stand-by wireless endpoints before the first stand-by so a real GamePad's wake packet,
    // an external UDP station, or the built-in GamePad can wake the console straight from startup.
    if (cfg.gamepad != GamepadMode::None) {
        ModuleMemory().Load(consoleDir + "/drh_wifi_memory.bin");
        if (cfg.gamepad == GamepadMode::External) {
            air_listen_udp(cfg.airAddress.c_str(), cfg.airPort);
        } else if (cfg.gamepad == GamepadMode::UsbWifi && !host::radio::UsbAirBridge::Instance().Active()) {
            std::string radioErr;
            if (!host::radio::UsbAirBridge::Instance().Start(cfg.usbWifiLocation, radioErr))
                std::printf("[USB-WIFI] Could not start USB Wi-Fi SoftAP: %s\n", radioErr.c_str());
        } else if (cfg.startInStandby && cfg.gamepad == GamepadMode::BuiltIn && !air_external() &&
                   std::filesystem::exists(consoleDir + "/drh_fw.bin")) {
            std::string error;
            const char* mode = debug::Value("pad.mode");
            padOn = gamepad::Start(cfg.root + "/system/gamepad", true, 0.0, error, mode ? std::atoi(mode) : 0, true);
            if (!padOn) std::printf("[GAMEPAD] %s: the GamePad stays off\n", error.c_str());
        }
    }
    if (cfg.startInStandby) {
        Smc::PowerWentOff(kept.smc);
        if (!Standby(cfg, host, kept, tb, cause)) {
            gamepad::Stop();
            host::radio::UsbAirBridge::Instance().Stop();
            return 0;
        }
    }
    for (;;) {
        if (cause != PowerCause::Reset) Smc::PowerCameOn(kept.smc, cause == PowerCause::Timer);   // (the POWER lamp)
        const PowerCycle::End end = PowerCycle::Run(cfg, host, kept, cause, tb, steps, padOn);
        if (end == PowerCycle::End::Failed) status = 1;
        if (end == PowerCycle::End::Reset) { cause = PowerCause::Reset; std::printf("[POWER] the console starts again after its reset\n"); continue; }
        if (end == PowerCycle::End::PoweredOff) Smc::PowerWentOff(kept.smc);
        if (end != PowerCycle::End::PoweredOff || !Standby(cfg, host, kept, tb, cause)) break;
    }
    gamepad::Stop();
    host::radio::UsbAirBridge::Instance().Stop();
    return status;
}

}
