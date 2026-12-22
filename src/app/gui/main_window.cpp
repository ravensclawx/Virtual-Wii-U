// The main window: the Qt version of the macOS app's (gui/menu.mm and window.mm at macos-final). A menu bar on the
// window (File, View, Console, GamePad, Settings, Window, Help: the Mac's application and Edit menus' items are
// in File, Settings and Help, the macOS-only ones are left out), a toolbar on the stage's colour (Insert Disc,
// POWER and its lamp, the screen layout, Input, Audio, GamePad Connection, Real GamePad), and the view of the two
// screens. Ctrl stands for the Mac's Command key; F11 is full screen.
#include "app/gui/dialogs.h"
#include "app/audio.h"
#include "app/frontend.h"
#include "app/gui/design.h"
#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#endif
#include "app/gui/keys.h"
#include "app/gui/real_gamepad.h"
#include "app/prefs.h"
#include "app/ui.h"
#include "app/window.h"
#include "console/disc_drive.h"
#include "console/media_slots.h"
#include "console/sd_card.h"
#include "console/smc.h"
#include "console/usb_keyboard.h"
#include "gamepad/gamepad.h"
#include <QActionGroup>
#include <QApplication>
#include <QButtonGroup>
#include <QCloseEvent>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QMainWindow>
#include <QMenuBar>
#include <QMessageBox>
#include <QPainter>
#include <QScreen>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QWindow>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <map>
#include <numbers>
#include <tuple>
#include <QElapsedTimer>
#include <QMimeData>

namespace app {

namespace gui {

namespace {

QString Str(const std::string& s) { return QString::fromStdString(s); }

class Main;
Main* g_main = nullptr;

// A file to open, starting in the folder the last one of its kind came from (the home folder at first).
QString ChooseFile(QWidget* parent, const char* kind, const QString& prompt, const QString& filter = {}) {
    const std::string key = std::string("LastFolder.") + kind;
    const QString start = QString::fromStdString(prefs::Get(key).value_or(QDir::homePath().toStdString()));
    const QString path = QFileDialog::getOpenFileName(parent, prompt, start, filter);
    if (!path.isEmpty()) prefs::Set(key, QFileInfo(path).absolutePath().toStdString());
    return path;
}

class Main final : public QMainWindow {
public:
    explicit Main(Ui& ui) : ui_(ui) {
        g_main = this;
        setWindowTitle("Virtual Wii U");
        setContextMenuPolicy(Qt::NoContextMenu);
        setAcceptDrops(true);
        BuildMenus();

        container_ = QWidget::createWindowContainer(ui.window->View(), this);
        container_->setObjectName("view");
        container_->setMinimumSize(320, 180);
        container_->setFocusPolicy(Qt::StrongFocus);
        setCentralWidget(container_);
        ui.window->SetFullScreenHook([this](bool on) { SetFullScreen(on); });

        // The first size: 85% of the screen at most, shaped to the screens.
        const int barH = menuBar()->sizeHint().height();
        const QRect avail = QGuiApplication::primaryScreen() ? QGuiApplication::primaryScreen()->availableGeometry() : QRect(0, 0, 1440, 900);
        int w = 0, h = 0;
        Window::FirstSize(ui.window->GetViewMode(), avail.width(), avail.height() - barH, w, h);
        resize(w, h + barH);

        qApp->installEventFilter(this);
    }

    ~Main() override {
#ifdef _WIN32
        if (sdWatch_ != INVALID_HANDLE_VALUE) {
            FindCloseChangeNotification(sdWatch_);
            sdWatch_ = INVALID_HANDLE_VALUE;
        }
#endif
        qApp->removeEventFilter(this);
        g_main = nullptr;
    }

    void Finish() { finished_ = true; close(); }

    // Fits the window's height to its screens (after the screen layout changes), keeping its width.
    void Reshape() {
        if (isFullScreen() || isMaximized()) return;
        const int need = int(std::lround(Window::FitHeight(ui_.window->GetViewMode(), container_->width())));
        const int have = container_->height();
        if (need != have) resize(width(), height() + need - have);
    }

    void SetFullScreen(bool on) {
        if (on == isFullScreen()) return;
        if (on) {
            wasMaximized_ = isMaximized();
            menuBar()->hide();
            showFullScreen();
        } else if (wasMaximized_) {
            showMaximized();
        } else {
            showNormal();
        }
    }

    // The menu items' and toolbar's state (the Mac's validateMenuItem), every tenth of a second and before a menu opens.
    void Refresh(bool stopping) {
        Ui& ui = ui_;
        const bool pad = gamepad::Running();
        const bool builtIn = ui.settings.gamepad == GamepadMode::BuiltIn;
        A("fullScreen")->setText(isFullScreen() ? "Exit Full Screen" : "Enter Full Screen");
        const int view = builtIn ? int(ui.settings.view) : int(ViewMode::Tv);
        for (int i = 0; i < 3; i++) {
            QAction* a = A(i == 0 ? "viewBoth" : i == 1 ? "viewTv" : "viewGamePad");
            a->setChecked(i == view);
            a->setEnabled(builtIn);
        }
        A("virtualUsb")->setChecked(console::TheUsbPort().Occupied());
        PollSdFolderWatch();
        for (QAction* a : padButtons_) a->setEnabled(pad);
        A("scanAmiibo")->setEnabled(pad);
        A("removeAmiibo")->setEnabled(pad && gamepad::TagPresent());
        const bool power = !stopping && !ui.restart && !ui.frontend->quit.load();
        A("consolePower")->setEnabled(power);
    }

    QAction* A(const char* name) const { return actions_.at(name); }
    QWidget* Container() const { return container_; }

protected:
    void showEvent(QShowEvent* e) override {
        QMainWindow::showEvent(e);
        ApplyDarkTitleBar(this);
#ifdef _WIN32
        if (HWND hwnd = reinterpret_cast<HWND>(winId())) {
            LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
            if (!(style & WS_CLIPCHILDREN)) {
                SetWindowLongPtrW(hwnd, GWL_STYLE, style | WS_CLIPCHILDREN);
                SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
            }
        }
#endif
    }

    void closeEvent(QCloseEvent* e) override {
        if (finished_) { e->accept(); return; }
        // Quitting turns the console off first, as its POWER button does (main.cpp).
        e->ignore();
        ui_.closeRequested = true;
    }

    void changeEvent(QEvent* e) override {
        if (e->type() == QEvent::PaletteChange || e->type() == QEvent::ApplicationPaletteChange) {
            ApplyDarkTitleBar(this);
        } else if (e->type() == QEvent::WindowStateChange) {
            const bool fs = isFullScreen();
            menuBar()->setVisible(!fs);
            ui_.window->FullScreenChanged(fs);
            A("fullScreen")->setText(fs ? "Exit Full Screen" : "Enter Full Screen");
        }
        QMainWindow::changeEvent(e);
    }

    void dragEnterEvent(QDragEnterEvent* e) override { if (e->mimeData()->hasUrls()) e->acceptProposedAction(); }
    void dropEvent(QDropEvent* e) override {
        for (const QUrl& url : e->mimeData()->urls())
            if (url.isLocalFile()) dropped_.push_back(url.toLocalFile().toStdString());
        e->acceptProposedAction();
    }

    // The keys that reach the main window (its own window or the view's) are the controllers': they go to the view.
    // Shortcuts (the menus' Ctrl keys) are taken by Qt before this sees them.
    bool eventFilter(QObject* o, QEvent* e) override {
        const QEvent::Type t = e->type();
        if (t == QEvent::KeyPress || t == QEvent::KeyRelease) {
            auto* w = qobject_cast<QWindow*>(o);
            if (w && (w == windowHandle() || w == ui_.window->View())) {
                auto* k = static_cast<QKeyEvent*>(e);
                if (k->isAutoRepeat()) return true;
                const int sc = ScancodeOf(*k);
                const Qt::KeyboardModifiers m = k->modifiers();
                ui_.window->Key(sc, t == QEvent::KeyPress, (m & Qt::ControlModifier) != 0, (m & Qt::AltModifier) != 0);
                return true;
            }
        }
        return QMainWindow::eventFilter(o, e);
    }

public:
    std::vector<std::string> dropped_;

private:
    QAction* Act(QMenu* menu, const char* name, const QString& text, std::function<void()> fn,
                 const QList<QKeySequence>& keys = {}) {
        auto* a = new QAction(text, this);
        a->setObjectName(name);
        if (!keys.isEmpty()) {
            a->setShortcuts(keys);
            // Wherever the focus is, as the Mac's menu bar; and while the menu bar is hidden in full screen.
            a->setShortcutContext(Qt::ApplicationShortcut);
            addAction(a);
        }
        connect(a, &QAction::triggered, this, [fn = std::move(fn)] { fn(); });
        if (menu) menu->addAction(a);
        actions_[name] = a;
        return a;
    }
    QAction* Check(QMenu* menu, const char* name, const QString& text, std::function<void()> fn, const QList<QKeySequence>& keys = {}) {
        QAction* a = Act(menu, name, text, std::move(fn), keys);
        a->setCheckable(true);
        return a;
    }
    void PadButton(QMenu* menu, const char* name, const QString& title, std::function<void()> fn, QKeySequence key) {
        padButtons_.push_back(Act(menu, name, title, std::move(fn), {key}));
    }

    void BuildMenus();
    void PollSdFolderWatch() {
#ifdef _WIN32
        uint32_t gen = 0;
        const std::string cur = console::TheSdSlot().Current(gen);
        if (cur != sdWatchPath_) {
            if (sdWatch_ != INVALID_HANDLE_VALUE) {
                FindCloseChangeNotification(sdWatch_);
                sdWatch_ = INVALID_HANDLE_VALUE;
            }
            sdWatchPath_ = cur;
            sdReloadAt_ = 0.0;
            if (!cur.empty() && QFileInfo(Str(cur)).isDir()) {
                sdWatch_ = FindFirstChangeNotificationW(
                    Str(cur).toStdWString().c_str(), TRUE,
                    FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                    FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE);
            }
        }
        if (sdWatch_ != INVALID_HANDLE_VALUE) {
            bool changed = false;
            while (WaitForSingleObject(sdWatch_, 0) == WAIT_OBJECT_0) {
                changed = true;
                if (!FindNextChangeNotification(sdWatch_)) break;
            }
            if (changed && !console::SdCard::IsFolderSyncActive())
                sdReloadAt_ = HostSeconds() + 1.5;
            if (sdReloadAt_ > 0.0 && HostSeconds() >= sdReloadAt_) {
                sdReloadAt_ = 0.0;
                if (!sdWatchPath_.empty() && QFileInfo(Str(sdWatchPath_)).isDir()) {
                    std::printf("[APP] SD card folder changed; reloading\n");
                    console::TheSdSlot().Insert(sdWatchPath_);
                }
            }
        }
#endif
    }

    Ui& ui_;
    QWidget* container_ = nullptr;
    std::map<std::string, QAction*> actions_;
    std::vector<QAction*> padButtons_;
    bool finished_ = false, wasMaximized_ = false;
#ifdef _WIN32
    HANDLE sdWatch_ = INVALID_HANDLE_VALUE;
    std::string sdWatchPath_;
    double sdReloadAt_ = 0.0;
#endif
};

void OpenFolder(const QString& path) { QDesktopServices::openUrl(QUrl::fromLocalFile(path)); }

bool EnsureSparseUsbImage(const QString& path, uint64_t bytes) {
    if (QFileInfo::exists(path)) return true;
    QDir().mkpath(QFileInfo(path).absolutePath());
#ifdef _WIN32
    HANDLE h = CreateFileW(path.toStdWString().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return QFileInfo::exists(path);
    DWORD returned = 0;
    DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr);
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(bytes);
    const bool ok = SetFilePointerEx(h, li, nullptr, FILE_BEGIN) && SetEndOfFile(h);
    CloseHandle(h);
    if (!ok) DeleteFileW(path.toStdWString().c_str());
    return ok;
#else
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    const bool ok = f.resize(static_cast<qint64>(bytes));
    f.close();
    if (!ok) QFile::remove(path);
    return ok;
#endif
}

void InsertDisc(Ui& ui, const std::string& path) {
    console::TheDiscSlot().Insert(path);
    std::printf("[APP] disc inserted: %s\n", path.c_str());
    RefreshOpenWindows(ui);
}

void Main::BuildMenus() {
    Ui& ui = ui_;
    QMenuBar* bar = menuBar();
    const auto ctrl = [](int key) { return QKeySequence(Qt::CTRL | key); };
    const auto ctrlShift = [](int key) { return QKeySequence(Qt::CTRL | Qt::SHIFT | key); };

    // File: media, folders, closing and quitting.
    QMenu* file = bar->addMenu("&File");
    Act(file, "insertDisc", "Insert Disc…", [this, &ui] {
        const QString path = ChooseFile(this, "Disc", "Choose a Wii U or Wii disc image. Keep a Wii U disc's key in the same folder.",
                                        "Disc images (*.wud *.wux *.iso *.WUD *.WUX *.ISO)");
        if (!path.isEmpty()) InsertDisc(ui, path.toStdString());
    }, {ctrl(Qt::Key_O)});
    Act(file, "ejectDisc", "Eject Disc", [&ui] {
        ui.frontend->consoleEject.fetch_add(1);
        QTimer::singleShot(150, [&ui] { RefreshOpenWindows(ui); });
    }, {ctrl(Qt::Key_E)});
    file->addSeparator();
    Check(file, "virtualUsb", "Virtual USB Drive", [this, &ui] {
        if (console::TheUsbPort().Occupied()) {
            ui.settings.usbDrive.clear();
            console::TheUsbPort().Remove();
        } else {
            const QString path = QDir(Str(ui.dataFolder)).filePath("usb.img");
            constexpr uint64_t kUsbBytes = 512ull * 1024 * 1024 * 1024;
            if (!EnsureSparseUsbImage(path, kUsbBytes)) {
                QMessageBox::warning(this, "Virtual USB Drive", "Could not create the virtual USB drive image.");
                Refresh(false);
                return;
            }
            ui.settings.usbDrive = path.toStdString();
            console::TheUsbPort().Insert(ui.settings.usbDrive);
        }
        ApplySettings(ui);
    }, {ctrl(Qt::Key_U)});
    file->addSeparator();
    Act(file, "openSdFolder", "Open SD Card Folder", [&ui] {
        uint32_t gen = 0;
        const std::string cur = console::TheSdSlot().Current(gen);
        QString dir = !cur.empty() && QFileInfo(Str(cur)).isDir()
            ? Str(cur)
            : QDir(Str(ui.dataFolder)).filePath("sdcard");
        QDir().mkpath(dir);
        OpenFolder(dir);
    });
    Act(file, "showDataFolder", "Open System Data Folder", [&ui] { if (!ui.dataFolder.empty()) OpenFolder(Str(ui.dataFolder)); });
    file->addSeparator();
    Act(file, "quit", "E&xit", [this] { close(); }, {QKeySequence(Qt::ALT | Qt::Key_F4)});

    QMenu* view = bar->addMenu("&View");
    auto* layouts = new QActionGroup(this);
    const char* names[3] = {"viewBoth", "viewTv", "viewGamePad"};
    const char* titles[3] = {"Both Screens", "TV Only", "GamePad Only"};
    for (int i = 0; i < 3; i++) {
        QAction* a = Check(view, names[i], titles[i], [&ui, i] { ui.settings.view = ViewMode(i); ApplySettings(ui); }, {ctrl(Qt::Key_1 + i)});
        layouts->addAction(a);
    }
    view->addSeparator();
    Act(view, "fullScreen", "Enter Full Screen", [this] { SetFullScreen(!isFullScreen()); },
        {QKeySequence(Qt::Key_F11), QKeySequence(Qt::ALT | Qt::Key_Return)});

    // Console: its buttons.
    QMenu* console = bar->addMenu("&Console");
    Act(console, "consolePower", "Press Power", [&ui] {
        if (ui.restart || ui.frontend->quit.load()) return;
        ui.frontend->consolePower.fetch_add(1);
    }, {ctrl(Qt::Key_P)});
    Act(console, "consoleSync", "Press Sync", [&ui] { ui.frontend->consoleSync.fetch_add(1); }, {ctrl(Qt::Key_Y)});
    Act(console, "consoleEject", "Press Eject", [&ui] { ui.frontend->consoleEject.fetch_add(1); });

    // GamePad: core hardware buttons, NFC reader, and real GamePad toggle.
    QMenu* pad = bar->addMenu("&GamePad");
    PadButton(pad, "padPower", "Press Power", [&ui] { ui.padPowerUntil = HostSeconds() + 0.4; }, ctrlShift(Qt::Key_P));
    PadButton(pad, "padSync", "Press Sync", [] { gamepad::PressSync(); }, ctrlShift(Qt::Key_Y));
    PadButton(pad, "padTv", "Press TV", [] { gamepad::PressTv(); }, ctrl(Qt::Key_T));
    pad->addSeparator();
    Act(pad, "scanAmiibo", "Scan amiibo…", [this] {
        const QString path = ChooseFile(this, "Amiibo", "Choose an amiibo file.");
        std::string error;
        if (!path.isEmpty() && !gamepad::Tag(path.toStdString().c_str(), &error))
            QMessageBox::warning(this, "Unable to scan amiibo", QString::fromStdString(error));
    }, {ctrl(Qt::Key_B)});
    Act(pad, "removeAmiibo", "Remove amiibo", [] { gamepad::Tag(nullptr); }, {ctrlShift(Qt::Key_B)});

    // Settings.
    QMenu* settings = bar->addMenu("&Settings");
    Act(settings, "input", "Input…", [&ui] { ShowInputSettings(ui); }, {ctrl(Qt::Key_I)});
    Act(settings, "audio", "Audio…", [&ui] { ShowAudioSettings(ui); }, {ctrlShift(Qt::Key_A)});
    Act(settings, "connection", "Network…", [&ui] { ShowNetworkSettings(ui); }, {ctrlShift(Qt::Key_N)});
    Act(settings, "devices", "Camera && Mic…", [&ui] { ShowGamePadAccess(ui); });
    settings->addSeparator();
    Act(settings, "install", "Install System Software…", [&ui] { ShowDownloader(ui); });

    QMenu* help = bar->addMenu("&Help");
    Act(help, "about", "About Virtual Wii U", [] { ShowAbout(); });

    for (QMenu* m : {file, view, console, pad, settings, help})
        connect(m, &QMenu::aboutToShow, this, [this] { Refresh(false); });
}

} // namespace

QMainWindow* MainWindow() { return g_main; }

void CloseAllDialogs() {
    DropSettingsWindows();
    DropInputWindow();
    DropDownloader();
    DropAbout();
}

QWidget* FindWidget(const QString& name) {
    for (QWidget* top : QApplication::topLevelWidgets()) {
        if (top->objectName() == name) return top;
        if (auto* w = top->findChild<QWidget*>(name)) return w;
    }
    return nullptr;
}

} // namespace gui

using namespace gui;

double HostSeconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

void InstallMenus(Ui& ui) {
    if (!g_main) new Main(ui);
    WatchRealGamePadAdapters([&ui] {
        if (g_main) g_main->Refresh(false);
        RefreshOpenWindows(ui);
    });
    ApplySettings(ui);
}

void ShowMainWindow(Ui&) {
    if (!g_main) return;
    g_main->show();
    g_main->raise();
    g_main->activateWindow();
    QTimer::singleShot(0, g_main, [] { if (g_main) g_main->Reshape(); });
}

void CloseMainWindow() {
    StopWatchingRealGamePadAdapters();
    CloseAllDialogs();
    if (g_main) {
        g_main->Finish();
        delete g_main;
    }
}

void UpdateToolbar(Ui& ui, bool stopping) {
    if (!g_main) return;
    // Files dropped on the window: disc images go in the drive.
    std::vector<std::string> dropped = ui.window->TakeDroppedFiles();
    dropped.insert(dropped.end(), g_main->dropped_.begin(), g_main->dropped_.end());
    g_main->dropped_.clear();
    for (const std::string& file : dropped) {
        const QString ext = QFileInfo(Str(file)).suffix().toLower();
        if (ext == "wud" || ext == "wux" || ext == "iso") InsertDisc(ui, file);
        else std::printf("[APP] not a disc image: %s\n", file.c_str());
    }
    UpdatePairingStatus();
    g_main->Refresh(stopping);
}

void ApplySettings(Ui& ui) {
    const bool hideVirtualPad = ui.settings.gamepad == GamepadMode::UsbWifi || ui.settings.gamepad == GamepadMode::None;
    const ViewMode effectiveView = hideVirtualPad ? ViewMode::Tv : ui.settings.view;
    if (ui.audio) {
        ui.audio->SetTvVolume(ui.settings.tvVolume);
        const bool audioOn = ui.settings.speakers != 3;
        ui.audio->SetSpeakers(audioOn && ui.settings.speakers != 2, audioOn && ui.settings.speakers != 1);
    }
    if (ui.window) {
        const bool changed = ui.window->GetViewMode() != effectiveView;
        if (changed && g_main && g_main->isVisible()) {
            ui.window->SetViewMode(effectiveView);
            g_main->Reshape();
        } else {
            ui.window->SetViewMode(effectiveView);
        }
        ui.window->SetInputConfig(ui.input);
        ui.window->SetUsbKeyboard(ui.settings.usbKeyboard);
    }
    console::TheUsbKeyboard().SetConnected(ui.settings.usbKeyboard);
    gamepad::Battery(ui.settings.padBattery);
    gamepad::SetVolume(ui.settings.padVolume);
    ui.settings.Save();
    ui.input.Save();
    if (g_main) g_main->Refresh(false);
    RefreshOpenWindows(ui);
}

void PadVolumeStep(Ui& ui, int steps) {
    gamepad::Volume(steps);
    ui.settings.padVolume = gamepad::VolumeSlider();
    ui.settings.Save();
    RefreshOpenWindows(ui);
}

void RefreshOpenWindows(Ui& ui) {
    RefreshSettingsWindows(ui);
    RefreshInputWindow(ui);
}

void ShowStorageError(const std::string& image) {
    ShowAlert("Couldn’t open console storage",
              "Check that " + image + " and its saved changes (" + image + ".overlay) are readable in "
              "system/console. An incomplete overlay can also prevent startup. Back up both files before "
              "attempting a repair.");
}

void ShowAlert(const std::string& title, const std::string& text) {
    QMessageBox box(g_main);
    box.setIcon(QMessageBox::Information);
    box.setWindowTitle("Virtual Wii U");
    box.setText(Str(title));
    if (title != text) box.setInformativeText(Str(text));
    box.exec();
}

} // namespace app
