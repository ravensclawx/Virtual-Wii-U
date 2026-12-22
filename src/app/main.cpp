#include "app/install.h"
#include "host/platform.h"
// Virtual Wii U: the entry point. The machine runs on a thread of its own (app/machine.h); this thread has the
// window, the menu bar and the settings, or, with --headless, only waits.
//
//   --headless          no window and no sound; the machine is worked through the control pipe
//   --control <fifo>    scripted input and screenshots (the commands are listed in app/control.h)
//   --data <folder>     override the system data folder for this run (default: app/prefs.h, DataFolder)
//   --debug <switch>    a debug switch (debug/switches.h); --debug-list prints them all
//   --test-jit [n], --test-arm-jit [n]    the translators' self-tests
//   --bench-jit [millions]                the speed of translated PowerPC code
#include "app/camera.h"
#include "debug/switches.h"
#include "app/audio.h"
#include "app/frontend.h"
#include "app/machine.h"
#include "app/settings.h"
#include "console/media_slots.h"
#include "console/usb_keyboard.h"
#include "app/ui.h"
#include "app/control.h"
#include "app/gui/dialogs.h"
#include <SDL3/SDL.h>
#include "app/window.h"
#if defined(VWU_WINDOWED)
#include <QApplication>
#include <QMainWindow>
#include <QProcess>
#include <QTimer>
#include <QWindow>
#endif
#include <memory>
#include <utility>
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
#include <pthread.h>
#include <string>
#include <thread>
#include "host/posix.h"

namespace {

std::atomic<bool> g_stop{false}, g_dump{false};
int g_consoleLock = -1;

void ReleaseConsoleLock() {
    if (g_consoleLock >= 0) {
        ::flock(g_consoleLock, LOCK_UN);
        ::close(g_consoleLock);
        g_consoleLock = -1;
    }
}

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
    cfg.customNetwork = s.customNetwork;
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

#if defined(VWU_WINDOWED)
// The window: Qt's event loop on this thread, and a turn every 4 ms (a QTimer) for what the SDL loop did: the
// view's picture and the controls, the GamePad's buttons and the host's camera and microphone, the toolbar.
int RunWindowed(MachineThread& m, app::Settings settings, std::string folder, int argc, char** argv) {
    const bool needsSetup = !app::MissingSystemFiles(folder, settings.gamepad).empty();
    // SDL for sound, the camera and game controllers only: Qt has the window and the keyboard.
    if (!SDL_Init(SDL_INIT_EVENTS)) { std::fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError()); return 1; }
    app::Window window;
    // With a real GamePad (USB Wi-Fi) or none, default the window to TV Only since the built-in GamePad emulator is off.
    const app::ViewMode startView = (settings.gamepad == console::GamepadMode::UsbWifi || settings.gamepad == console::GamepadMode::None)
        ? app::ViewMode::Tv : settings.view;
    if (!window.Init(startView)) {
        app::ShowAlert("Virtual Wii U can’t show its window", "It needs a graphics card with Vulkan 1.3.");
        return 1;
    }
    app::Audio audio;
    app::Ui ui;
    ui.settings = settings;
    ui.input = app::InputConfig::Load();
    ui.frontend = &m.fe;
    ui.window = &window;
    ui.audio = &audio;
    ui.dataFolder = folder;
    app::InstallMenus(ui);

    // The control pipe's front-end commands (ui...): taken by the machine's pipe once it runs; before (the installer
    // at the first start) by a pipe of the window's own, closed again before the machine opens it.
    QTimer uiCommands;
    uiCommands.setInterval(20);
    QObject::connect(&uiCommands, &QTimer::timeout, [&] {
        for (const std::string& line : m.fe.TakeUi())
            QTimer::singleShot(0, [&ui, line] { app::UiCommand(ui, line); });
    });
    uiCommands.start();
    if (needsSetup) {
        std::unique_ptr<app::Control> setupPipe;
        QTimer setupPoll;
        if (!m.cfg.controlPipe.empty()) {
            setupPipe = std::make_unique<app::Control>(m.fe, [] {}, [](const std::string&) {});
            setupPipe->Open(m.cfg.controlPipe);
            QObject::connect(&setupPoll, &QTimer::timeout, [&] { bool quit = false; setupPipe->Poll(0, quit); });
            setupPoll.start(20);
        }
        const bool installed = app::RunSetup(folder);
        setupPoll.stop();
        if (setupPipe) setupPipe->Close();
        setupPipe.reset();
        if (!installed) { app::CloseMainWindow(); window.Shutdown(); SDL_Quit(); return 0; }
        // Camera & Microphone needs no permission here (the Mac asked macOS for it at this point): see its window.
    }
    ui.dataFolder = folder;
    m.cfg.root = folder;
    ApplySettings(m.cfg, ui.settings);
    // A successful setup goes straight to the console and GamePad first-boot flow.
    m.cfg.startInStandby = !needsSetup;
    m.cfg.window = &window;
    m.cfg.audio = &audio;
    // The SD card and the USB drive that were in when the program was last used are in again. (A headless
    // session starts with neither: its script puts them in.)
    if (!console::TheSdSlot().Occupied() && !ui.settings.sdCard.empty()) console::TheSdSlot().Insert(ui.settings.sdCard);
    if (!ui.settings.usbDrive.empty()) console::TheUsbPort().Insert(ui.settings.usbDrive);
    console::TheUsbKeyboard().SetConnected(ui.settings.usbKeyboard);
    window.SetUsbKeyboard(ui.settings.usbKeyboard);
    app::ShowMainWindow(ui);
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
    QTimer tick;
    tick.setInterval(4);
    tick.setTimerType(Qt::PreciseTimer);
    QObject::connect(&tick, &QTimer::timeout, [&] {
        if (m.fe.finished.load()) { tick.stop(); QCoreApplication::exit(0); return; }   // (quit() would ask the windows to close)
        QWindow* focus = QGuiApplication::focusWindow();
        window.SetFocused(focus && (focus == window.View() || (app::gui::MainWindow() && focus == app::gui::MainWindow()->windowHandle())));
        window.Tick();
        const bool close = std::exchange(ui.closeRequested, false);
        if ((close || g_stop.load() || m.fe.turnOff.exchange(false)) && !stopping) turnOff();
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
            // The host's camera and microphone are opened only while the built-in GamePad's software uses its own
            // (and the person allows them: GamePad > Camera & Microphone).
            const bool builtIn = ui.settings.gamepad == console::GamepadMode::BuiltIn;
            audio.Microphone(builtIn && ui.settings.padMicrophone && gamepad::MicrophoneOn(), gamepad::Microphone, ui.settings.micDevice);
            app::HostCamera(builtIn && ui.settings.padCamera && gamepad::CameraOn(), gamepad::Camera, ui.settings.cameraDevice);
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
    });
    tick.start();
    QApplication::exec();
    tick.stop();
    uiCommands.stop();
    m.Join();
    app::HostCamera(false, gamepad::Camera);
    audio.Shutdown();
    app::CloseMainWindow();
    window.Shutdown();
    SDL_Quit();
    if (!m.fe.missingBootKey.empty()) {
        const bool wii = m.fe.missingBootKey == "vwii_ancast.key";
        app::ShowAlert(wii ? "Wii mode couldn’t start" : "The Wii U couldn’t start",
                       "The file system/console/" + m.fe.missingBootKey +
                       " is missing or unreadable. Restore it from your backup, or reopen Virtual Wii U and enter your " +
                       (wii ? "vWii Ancast" : "Espresso Ancast") + " key in Settings → Install System Software.");
        return 1;
    }
    if (!m.fe.failedImage.empty()) {
        app::ShowStorageError(m.fe.failedImage);
        return 1;
    }
    if (ui.applyStagedSystem) {
        std::printf("[APP] installing the new system software\n");
        if (auto ec = app::InstallSystem(ui.dataFolder)) {
            app::ShowAlert("Couldn’t install system software", ec.message());
            return 1;
        }
    }
    if (ui.restart) {
        static std::string path = host::ExecutablePath();
        std::printf("[APP] restarting\n");
        std::fflush(stdout);
        // On Windows, execv spawns a child instead of replacing this process, so unlock first
        // to prevent the new instance from hitting "This console is already in use."
        ReleaseConsoleLock();
        if (!path.empty()) {
#ifdef _WIN32
            QStringList args;
            for (int i = 1; i < argc; i++) args.push_back(QString::fromLocal8Bit(argv[i]));
            if (QProcess::startDetached(QString::fromStdString(path), args)) return 0;
            std::fprintf(stderr, "[APP] failed to restart: %s\n", path.c_str());
            return 1;
#else
            (void)argc;
            argv[0] = path.data();
            ::execv(path.c_str(), argv);
#endif
        }
    }
    return m.status;
}
#endif

} // namespace

int main(int argc, char** argv) {
    ::umask(0077);
#ifdef __APPLE__
    // Qt opens the Vulkan loader by name separately from our linked renderer.
    // Use the same packaged loader and MoltenVK for both, even from Finder.
    const auto executableDir = std::filesystem::path(host::ExecutablePath()).parent_path();
    if (executableDir.filename() == "MacOS") {
        const auto contents = executableDir.parent_path();
        const auto loader = contents / "Frameworks/libvulkan.1.dylib";
        const auto driver = contents / "Resources/vulkan/icd.d/MoltenVK_icd.json";
        std::error_code ec;
        if (std::filesystem::is_regular_file(loader, ec))
            ::setenv("QT_VULKAN_LIB", loader.c_str(), 0);
        if (!std::getenv("VK_ICD_FILENAMES") && std::filesystem::is_regular_file(driver, ec))
            ::setenv("VK_DRIVER_FILES", driver.c_str(), 0);
    }
    if (argc == 2 && std::string(argv[1]) == "--test-window") {
        QApplication appInstance(argc, argv);
        app::Window window;
        return window.Init(app::ViewMode::Both) ? 0 : 1;
    }
#endif
    bool headless = false;
    bool usbWifiFlag = false;
    std::string dataArg, control, sdImage;
    std::string provisionDir, provisionKeys, provisionRegion = "usa", provisionVersion = "latest", provisionOtp, provisionSeeprom;
    for (int i = 1; i < argc; i++) {
        const std::string arg = argv[i];
        const uint32_t count = (i + 1 < argc) ? uint32_t(std::strtoul(argv[i + 1], nullptr, 10)) : 0;
        if (arg == "--test-jit") return espresso::jit::SelfTest(count ? count : 200000u) ? 0 : 1;
        if (arg == "--bench-jit") return espresso::jit::Bench(count) ? 0 : 1;
        if (arg == "--test-arm-jit") return console::armjit::SelfTest(count ? count : 200000u) ? 0 : 1;
        if (arg == "--headless") headless = true;
        else if (arg == "--usb-wifi") usbWifiFlag = true;
        else if (arg == "--control" && i + 1 < argc) control = argv[++i];
        else if (arg == "--sdcard" && i + 1 < argc) sdImage = argv[++i];
        else if (arg == "--data" && i + 1 < argc) dataArg = argv[++i];
        else if (arg == "--provision" && i + 1 < argc) provisionDir = argv[++i];
        else if (arg == "--keys" && i + 1 < argc) provisionKeys = argv[++i];
        else if (arg == "--region" && i + 1 < argc) provisionRegion = argv[++i];
        else if (arg == "--version" && i + 1 < argc) provisionVersion = argv[++i];
        else if (arg == "--otp" && i + 1 < argc) provisionOtp = argv[++i];
        else if (arg == "--seeprom" && i + 1 < argc) provisionSeeprom = argv[++i];
        else if (arg == "--debug" && i + 1 < argc) { if (!debug::Set(argv[++i])) return 2; }
        else if (arg == "--debug-list") { debug::List(stdout); return 0; }
        else { std::fprintf(stderr, "usage: %s [--headless] [--control <fifo>] [--data <folder>] [--sdcard <image>] [--provision <dir> --keys <file> [--region usa|eur|jpn] [--version latest|5.5.6|...|2.0.0|1.0.x] [--otp <otp.bin> --seeprom <seeprom.bin>]] [--debug <switch>[=<value>]]... | --debug-list | --test-jit [n] | --test-arm-jit [n] | --bench-jit [millions]\n", argv[0]); return 2; }
    }
    if (!sdImage.empty()) {
        std::error_code error;
        const auto size = std::filesystem::file_size(sdImage, error);
        if (!provisionDir.empty() || error || !size || size % 512) {
            std::fprintf(stderr, "--sdcard requires a sector-aligned image and cannot be used during provisioning.\n");
            return 2;
        }
        console::TheSdSlot().Insert(sdImage);
    }
#if defined(VWU_WINDOWED)
    // The window's toolkit, made first so the lock's alert can be shown. Not with --headless (no display needed).
    std::unique_ptr<QApplication> qtApp;
    if (!headless && provisionDir.empty()) {
        QApplication::setApplicationName("Virtual Wii U");
        QApplication::setOrganizationName("Virtual Wii U");
        QApplication::setApplicationVersion(VWU_VERSION);
        QGuiApplication::setDesktopFileName("virtual-wii-u");
        qtApp = std::make_unique<QApplication>(argc, argv);
    }
#endif
    // Hold the lock until exit. A restart via exec closes the descriptor.
    std::string folder = !provisionDir.empty() ? provisionDir : dataArg.empty() ? app::DefaultDataFolder() : dataArg;
    std::error_code ec;
    if (!folder.empty()) std::filesystem::create_directories(folder, ec);
    g_consoleLock = (folder.empty() || ec) ? -1 :
        ::open((folder + "/.console.lock").c_str(), O_CLOEXEC | O_CREAT | O_RDWR | O_NOFOLLOW, 0600);
    if (g_consoleLock < 0 || ::flock(g_consoleLock, LOCK_EX | LOCK_NB) != 0) {
        auto message = g_consoleLock < 0 ? "Can’t open the console data folder." : "This console is already in use.";
        std::fprintf(stderr, "%s\n", message);
#if defined(VWU_WINDOWED)
        if (!headless && provisionDir.empty()) app::ShowAlert("Virtual Wii U", message);
#endif
        return 1;
    }
    if (!provisionDir.empty()) {
        std::ifstream kf(provisionKeys, std::ios::binary);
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
        if (!provision::ParseEspressoBank(ss.str(), opts.keys)) provision::ParseKeysText(ss.str(), opts.keys);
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
#if !defined(VWU_WINDOWED)
    if (!headless) {
        std::fprintf(stderr, "The windowed front end is not on this host yet: running headless.\n");
        headless = true;
    }
#endif
#if !defined(_WIN32)
    // A write to a socket whose peer has gone must fail with EPIPE, not end the program.
    std::signal(SIGPIPE, SIG_IGN);
#endif
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::signal(SIGINT, [](int) { g_stop.store(true); });
    std::signal(SIGTERM, [](int) { g_stop.store(true); });
#if defined(SIGUSR1)
    std::signal(SIGUSR1, [](int) { g_dump.store(true); });   // a state dump (Windows: the control pipe's "dump")
#endif

    app::Settings settings = app::Settings::Load();
    if (usbWifiFlag) settings.gamepad = console::GamepadMode::UsbWifi;
    static MachineThread machine;
    machine.cfg.controlPipe = control;
    gamepad::Battery(settings.padBattery);
    gamepad::SetVolume(settings.padVolume);

#if defined(VWU_WINDOWED)
    if (!headless) return RunWindowed(machine, settings, folder, argc, argv);
#endif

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
