#include "app/machine.h"
#include "app/audio.h"
#include "app/control.h"
#include "app/frontend.h"
#include "app/screens.h"
#include "app/status.h"
#include "debug/switches.h"
#include <cstdio>
#include "app/window.h"
#include "console/smc.h"
#include "console/memory.h"
#include "gamepad/gamepad.h"
#include "host/storage/image_file.h"
#include "provision/isfs_builder.h"
#include "provision/otp_seeprom.h"
#include "remote/speaker.h"
#include "remote/wii_remote.h"

namespace app {

namespace {

// What the console's board asks of this program, answered from the front end, the window, the sound output
// and the control pipe.
class Machine final : public console::Host {
public:
    Machine(const MachineConfig& cfg, Frontend& fe)
        : cfg_(cfg), fe_(fe),
          control_(fe, [this] { if (board_) board_->PressSync(); }, [this](const std::string& prefix) { screens_.Write(board_, prefix); }) {}
    ~Machine() override {
        control_.Close();
        if (cfg_.audio) { cfg_.audio->SetPadSource(nullptr); cfg_.audio->SetRemoteSource(nullptr); }
    }

    void StorageOpenFailed(const char* image) override { fe_.failedImage = image; }

    void MissingBootKey(const char* file) override {
        fe_.missingBootKey = file;
        fe_.quit.store(true); // save and stop instead of waiting forever in reset
    }

    void EnsureOpened() {
        if (opened_) return;
        opened_ = true;
        sound_ = cfg_.audio && cfg_.audio->Init(48000, cfg_.tvSurround);
        control_.Open(cfg_.controlPipe);
        if (sound_) cfg_.audio->SetRemoteSource([](int16_t* out, int max) { return remote::TheSpeaker().Take(out, max); });
    }

    // The sound output and the control pipe are opened at the first service/power-on and stay through stand-by:
    // the GamePad's loudspeaker and the person's controls do not depend on the console's power.
    bool PowerOn(console::Console& board) override {
        board_ = &board;
        fe_.consoleOn.store(true);
        EnsureOpened();
        // Two loudspeakers: the television's, fed by the console's TV output, and the GamePad's own (the
        // console's GamePad sound reaches it only through the host chip, the air and the GamePad's firmware).
        if (sound_ && board.GamepadOn() && !padAudio_) { padAudio_ = true; cfg_.audio->SetPadSource(gamepad::Speaker); }
        return sound_;
    }
    void TvSound(const uint8_t* data, size_t bytes, int channels) override { cfg_.audio->PushSamplesBe16(data, bytes, channels); }
    void PowerOff() override { board_ = nullptr; fe_.consoleOn.store(false); }

    bool StopAsked() override { return fe_.quit.load(std::memory_order_relaxed); }
    bool Paused() override { return fe_.paused.load(); }
    bool TakeSyncPress() override {
        if (fe_.consoleSync.load(std::memory_order_relaxed) > 0) { fe_.consoleSync.fetch_sub(1); return true; }
        return false;
    }
    bool TakeEjectPress() override {
        if (fe_.consoleEject.load(std::memory_order_relaxed) > 0) { fe_.consoleEject.fetch_sub(1); return true; }
        return false;
    }
    bool TakePowerPress() override {
        if (fe_.consolePower.load(std::memory_order_relaxed) > 0) { fe_.consolePower.fetch_sub(1); return true; }
        return false;
    }
    bool TakeDumpRequest() override {
        if (!fe_.dumpState.load(std::memory_order_relaxed)) return false;
        fe_.dumpState.store(false);
        return true;
    }
    // What the window's thread asks for and the control pipe.
    bool Service(uint64_t tb) override {
        EnsureOpened();
        if (sound_ && !padAudio_ && gamepad::Running()) { padAudio_ = true; cfg_.audio->SetPadSource(gamepad::Speaker); }
        // What the Wii Remote's camera can see of the GamePad: its Sensor Bar lights.
        remote::TheHands().wiiTv.store(board_ && board_->bus.CompatWindow(), std::memory_order_relaxed);
        remote::TheHands().gamePadLights.store(gamepad::SensorBarOn(), std::memory_order_relaxed);
        bool quit = false;
        control_.Poll(tb, quit);
        {
            const console::Lamps l = console::TheLamps();
            fe_.lamps.store(uint32_t(l.power) | uint32_t(l.pulsing) << 8 | uint32_t(l.notification) << 16, std::memory_order_relaxed);
        }
        // Debug (lamps): the status line, available in the screen selector tooltip, each time it changes.
        static const bool lamps = debug::Value("lamps") != nullptr;
        if (lamps && tb - statusTb_ >= 62156250u / 50) {
            statusTb_ = tb;
            if (std::string now = StatusText(fe_.lamps.load()); now != status_) { status_.swap(now); std::printf("[STATUS] %s\n", status_.empty() ? "(nothing)" : status_.c_str()); }
        }
        return quit;
    }
    bool HasScreens() override { return cfg_.window != nullptr; }
    void ShowScreens() override { screens_.Present(board_, *cfg_.window); }

private:
    const MachineConfig& cfg_;
    Frontend& fe_;
    console::Console* board_ = nullptr;   // null: the console is in stand-by
    bool opened_ = false, sound_ = false, padAudio_ = false;
    Screens screens_;
    std::string status_; uint64_t statusTb_ = 0;   // (lamps)
    Control control_;
};

}

static void RepairConsoleFiles(const std::string& consoleDir) {
    provision::VirtualConsoleIdentity id;
    provision::Region region;
    std::string error;
    host::PageImage slc;
    if (!provision::LoadConsoleIdentity(consoleDir + "/otp.bin", consoleDir + "/seeprom.bin", id, region, error) ||
        !slc.Open(consoleDir + "/slc.bin", "SLC")) return;
    if (!provision::RepairWirelessCountry(id.slcKey, id.slcHmac,
            [&](uint32_t page, uint8_t* out) { slc.ReadPage(page, out); },
            [&](uint32_t page, const uint8_t* in) { slc.WritePage(page, in); })) return;
    slc.Save();
    std::printf("[SLC] sys_prod.xml: the 5 GHz country code is now EU/24, which the GamePad host chip accepts\n");
}

int RunMachine(const MachineConfig& cfg, Frontend& fe) {
    RepairConsoleFiles(cfg.root + "/system/console");
    Machine machine(cfg, fe);
    int status = console::Run(cfg, machine);
    return fe.missingBootKey.empty() ? status : 1;
}

}
