#include "app/install.h"
#include "app/gui/downloader_window.h"
#include "app/gui/gamepad_access.h"
// Virtual Wii U: the entry point. The machine runs on a thread of its own (app/machine.h); this thread has the
// window, the menu bar and the settings, or, with --headless, only waits.
//
//   --headless          no window and no sound; the machine is worked through the control pipe
//   --control <fifo>    scripted input and screenshots (the commands are listed in app/control.h)
//   --data <folder>     override the system data folder for this run (default: ~/Library/Application Support/Virtual Wii U)
//   --debug <switch>    a debug switch (debug/debug.h); --debug-list prints them all
#include "app/camera.h"
#include "debug/debug.h"
#include "app/audio.h"
#include "app/frontend.h"
#include "app/machine.h"
#include "app/settings.h"
#include "console/media_slots.h"
#include "console/usb_keyboard.h"
#include "app/ui.h"
#include <SDL2/SDL.h>
#include "app/window.h"
#include "cpu/arm926/jit.h"
#include "cpu/powerpc/jit.h"
#include "gamepad/gamepad.h"
#include "provision/keys.h"
#include "provision/provisioner.h"
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>

namespace {

std::atomic<bool> g_stop{false}, g_dump{false};

struct MachineThread {
    app::MachineConfig cfg;
    app::Frontend fe;
    pthread_t thread{};
    int status = 0;
    void Start() {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, size_t(64) << 20);   // the translators and the shader compiler recurse
        pthread_create(&thread, &attr, [](void* p) -> void* {
            auto* self = static_cast<MachineThread*>(p);
            self->status = app::RunMachine(self->cfg, self->fe);
            self->fe.finished.store(true);
            return nullptr;
        }, this);
        pthread_attr_destroy(&attr);
    }
    void Join() { pthread_join(thread, nullptr); }
};

void ApplySettings(app::MachineConfig& cfg, const app::Settings& s) {
    cfg.gamepad = s.gamepad;
    cfg.airAddress = s.airAddress;
    cfg.airPort = s.airPort;
    cfg.usbWifiLocation = s.usbWifiLocation;
    cfg.tvSurround = s.tvSurround;
}

std::string List(const std::vector<std::string>& items) {
    std::string out;
    for (const auto& i : items) out += "\n    " + i;
    return out;
}

int RunHeadless(MachineThread& m) {
    m.Start();
    while (!m.fe.finished.load()) {
        if (g_stop.load()) m.fe.quit.store(true);
        if (g_dump.exchange(false)) m.fe.dumpState.store(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    m.Join();
    return m.status;
}

int RunWindowed(MachineThread& m, app::Settings settings, std::string folder, char** argv) {
    const bool needsSetup = !app::MissingSystemFiles(folder, settings.gamepad).empty();
    // SDL makes the application object (its own class, which turns Quit into a request to stop the machine and
    // save); appearance follows macOS global Light/Dark mode automatically.
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) return 1;
    app::Window window;
    // With a real GamePad (USB Wi-Fi) or none, default the window to TV Only since the built-in GamePad emulator is off.
    const app::ViewMode startView = (settings.gamepad == console::GamepadMode::UsbWifi || settings.gamepad == console::GamepadMode::None)
        ? app::ViewMode::Tv : settings.view;
    // Shown only once its toolbar and first frame are in place.
    if (!window.Init("Virtual Wii U", startView, true)) return 1;
    app::Audio audio;
    app::Ui ui;
    ui.settings = settings;
    ui.input = app::InputConfig::Load();
    ui.frontend = &m.fe;
    ui.window = &window;
    ui.audio = &audio;
    ui.dataFolder = folder;
    app::InstallMenus(ui);
    if (needsSetup) {
        if (!app::gui::RunDownloaderModal(folder)) return 0;
        if (ui.settings.gamepad == console::GamepadMode::BuiltIn) app::gui::ShowGamePadAccess(true);
    }
    window.Show(true);
    ui.dataFolder = folder;
    m.cfg.root = folder;
    ApplySettings(m.cfg, ui.settings);
    // A successful setup goes straight to the console and GamePad first-boot flow.
    m.cfg.startInStandby = !needsSetup;
    m.cfg.window = &window;
    m.cfg.audio = &audio;
    // The SD card and the USB drive that were in when the program was last used are in again. (A headless
    // session starts with neither: its script puts them in.)
    if (!ui.settings.sdCard.empty()) console::TheSdSlot().Insert(ui.settings.sdCard);
    if (!ui.settings.usbDrive.empty()) console::TheUsbPort().Insert(ui.settings.usbDrive);
    console::TheUsbKeyboard().SetConnected(ui.settings.usbKeyboard);
    window.SetUsbKeyboard(ui.settings.usbKeyboard);
    m.Start();

    double nextStatus = 0;
    bool stopping = false;
    // Quitting, closing the window or switching GamePads turns the console off as its POWER button does: its own
    // software shuts down and turns the GamePad (built-in or real) off over the air. Once the console is off the
    // machine stops and saves. A console that does not go off in 20 s is stopped as it is.
    double offBy = 0, offAt = 0;
    auto turnOff = [&] {
        stopping = true;
        if (!m.fe.consoleOn.load()) { m.fe.quit.store(true); return; }   // already in stand-by
        std::printf("[APP] turning the console off before quitting\n");
        m.fe.paused.store(false);
        m.fe.consolePower.fetch_add(1);
        offBy = app::HostSeconds() + 20;
    };
    while (!m.fe.finished.load()) {
        const bool open = window.PumpEvents();
        if ((!open || g_stop.load() || m.fe.turnOff.exchange(false)) && !stopping) turnOff();
        if (m.fe.quit.load()) stopping = true;
        if (offBy && !m.fe.quit.load()) {
            const double now = app::HostSeconds();
            // A moment in stand-by first, for the GamePad's last words on the air.
            if (!m.fe.consoleOn.load() && !offAt) offAt = now + 1.0;
            if ((offAt && now >= offAt) || now >= offBy) {
                if (now >= offBy && !offAt) std::printf("[APP] the console did not turn off in time: stopping it as it is\n");
                m.fe.quit.store(true);
            }
        }
        if (g_dump.exchange(false)) m.fe.dumpState.store(true);
        if (!stopping) {
            if (window.TakeConsoleSync()) m.fe.consoleSync.fetch_add(1);
            const auto access = ui.settings.gamepad == console::GamepadMode::BuiltIn
                ? app::gui::CurrentGamePadAccess() : app::gui::GamePadAccess{};
            audio.Microphone(access.microphone && gamepad::MicrophoneOn(), gamepad::Microphone);
            app::HostCamera(access.camera && gamepad::CameraOn(), gamepad::Camera);
            if (window.TakePadSync()) gamepad::PressSync();
            if (window.TakePadTv()) gamepad::PressTv();
            if (const int steps = window.TakeVolumeSteps()) app::PadVolumeStep(ui, steps);
            if (!m.fe.scripted.load()) {   // the control pipe holds the GamePad until it lets go
                gamepad::Input in = window.Input();
                if (app::HostSeconds() < ui.padPowerUntil) in.power = true;
                gamepad::SetInput(in);
            }
        }
        if (app::HostSeconds() >= nextStatus) {
            nextStatus = app::HostSeconds() + 0.1;
            app::UpdateToolbar(ui, stopping);
        }
    }
    m.Join();
    app::HostCamera(false, gamepad::Camera);
    audio.Shutdown();
    window.Shutdown();
    if (ui.applyStagedSystem) {
        if (auto ec = app::InstallSystem(ui.dataFolder)) {
            app::ShowAlert("Couldn’t install system software", ec.message());
            return 1;
        }
    }
    if (ui.restart) {
        char path[4096]; uint32_t len = sizeof path;
        if (_NSGetExecutablePath(path, &len) == 0) { argv[0] = path; ::execv(path, argv); }
    }
    return m.status;
}

} // namespace

int main(int argc, char** argv) {
    ::umask(0077);
    bool headless = false;
    bool usbWifiFlag = false;
    std::string dataArg, control;
    std::string provisionDir, provisionKeys, provisionRegion = "usa", provisionVersion = "latest", provisionOtp, provisionSeeprom;
    for (int i = 1; i < argc; i++) {
        const std::string arg = argv[i];
        if (arg == "--headless") headless = true;
        else if (arg == "--usb-wifi") usbWifiFlag = true;
        else if (arg == "--control" && i + 1 < argc) control = argv[++i];
        else if (arg == "--data" && i + 1 < argc) dataArg = argv[++i];
        else if (arg == "--provision" && i + 1 < argc) provisionDir = argv[++i];
        else if (arg == "--keys" && i + 1 < argc) provisionKeys = argv[++i];
        else if (arg == "--region" && i + 1 < argc) provisionRegion = argv[++i];
        else if (arg == "--version" && i + 1 < argc) provisionVersion = argv[++i];
        else if (arg == "--otp" && i + 1 < argc) provisionOtp = argv[++i];
        else if (arg == "--seeprom" && i + 1 < argc) provisionSeeprom = argv[++i];
        else if (arg == "--debug" && i + 1 < argc) { if (!debug::Set(argv[++i])) return 2; }
        else if (arg == "--debug-list") { debug::List(stdout); return 0; }
        else if (arg.rfind("-psn", 0) == 0) {}   // (the Finder's, on old systems)
        else { std::fprintf(stderr, "usage: %s [--headless] [--control <fifo>] [--data <folder>] [--provision <dir> --keys <file> [--region usa|eur|jpn] [--version latest|5.5.6|...|2.0.0|1.0.x] [--otp <otp.bin> --seeprom <seeprom.bin>]] [--debug <switch>[=<value>]]... | --debug-list\n", argv[0]); return 2; }
    }
    // Hold the lock until exit. A restart via exec closes the descriptor.
    std::string folder = !provisionDir.empty() ? provisionDir : dataArg.empty() ? app::DefaultDataFolder() : dataArg;
    std::error_code ec;
    if (!folder.empty()) std::filesystem::create_directories(folder, ec);
    const int lock = (folder.empty() || ec) ? -1 :
        ::open((folder + "/.console.lock").c_str(), O_CLOEXEC | O_CREAT | O_RDWR | O_NOFOLLOW, 0600);
    if (lock < 0 || ::flock(lock, LOCK_EX | LOCK_NB) != 0) {
        auto message = lock < 0 ? "Can’t open the console data folder." : "This console is already in use.";
        std::fprintf(stderr, "%s\n", message);
        if (!headless && provisionDir.empty()) app::ShowAlert("Virtual Wii U", message);
        return 1;
    }
    if (!provisionDir.empty()) {
        std::ifstream kf(provisionKeys);
        if (!kf) { std::fprintf(stderr, "[PROVISION] cannot open keys file: %s\n", provisionKeys.c_str()); return 1; }
        std::ostringstream ss; ss << kf.rdbuf();
        provision::ProvisionOptions opts;
        opts.outputRoot = provisionDir;
        opts.systemSubdir = "system.staging";
        std::filesystem::remove_all(std::filesystem::path(folder) / opts.systemSubdir, ec);
        if (ec) { std::fprintf(stderr, "Cannot prepare the download: %s\n", ec.message().c_str()); return 1; }
        opts.otpPath = provisionOtp;
        opts.seepromPath = provisionSeeprom;
        if (provisionRegion == "eur" || provisionRegion == "EUR") opts.region = provision::Region::EUR;
        else if (provisionRegion == "jpn" || provisionRegion == "JPN") opts.region = provision::Region::JPN;
        else opts.region = provision::Region::USA;
        opts.versionId = provisionVersion.empty() ? "latest" : provisionVersion;
        provision::ParseKeysText(ss.str(), opts.keys);
        if (opts.otpPath.empty() && !opts.keys.Complete()) { std::fprintf(stderr, "[PROVISION] keys file missing one or more required keys\n"); return 1; }
        std::string err;
        const bool ok = provision::ProvisionFromNus(opts, err, &g_stop, [](const provision::Progress& p) {
            std::printf("[PROVISION] %3.0f%%  %s: %s\n", p.fraction * 100.0, p.stage.c_str(), p.detail.c_str());
        });
        if (ok) {
            if (auto error = app::InstallSystem(folder)) {
                std::fprintf(stderr, "Install failed: %s\n", error.message().c_str());
                return 1;
            }
        }
        if (!ok) { std::fprintf(stderr, "[PROVISION] FAILED: %s\n", err.c_str()); return 1; }
        return 0;
    }
    if (::getppid() == 1 && !headless) {
        // Started from the Finder or the Dock: there is no terminal, so what the emulator and the guest's
        // software print goes to a log file.
        if (const char* home = std::getenv("HOME")) {
            const std::string dir = std::string(home) + "/Library/Logs/Virtual Wii U";
            std::filesystem::create_directories(dir, ec);
            if (std::freopen((dir + "/Virtual Wii U.log").c_str(), "w", stdout)) ::dup2(::fileno(stdout), 2);
        }
    }
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::signal(SIGINT, [](int) { g_stop.store(true); });
    std::signal(SIGTERM, [](int) { g_stop.store(true); });
    std::signal(SIGUSR1, [](int) { g_dump.store(true); });

    app::Settings settings = app::Settings::Load();
    if (usbWifiFlag) settings.gamepad = console::GamepadMode::UsbWifi;
    static MachineThread machine;
    machine.cfg.controlPipe = control;
    gamepad::Battery(settings.padBattery);
    gamepad::SetVolume(settings.padVolume);

    if (!headless) return RunWindowed(machine, settings, folder, argv);

    if (folder.empty()) { std::fprintf(stderr, "No system data folder available.\n"); return 1; }
    if (const auto missing = app::MissingSystemFiles(folder, settings.gamepad); !missing.empty()) {
        std::fprintf(stderr, "Missing system files from %s:%s\nRun with --provision \"%s\" --keys <keys.txt> first.\n",
                     folder.c_str(), List(missing).c_str(), folder.c_str());
        return 1;
    }
    machine.cfg.root = folder;
    ApplySettings(machine.cfg, settings);
    return RunHeadless(machine);
}
