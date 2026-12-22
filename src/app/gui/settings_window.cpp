// The Audio, GamePad Connection and Camera & Microphone windows (gui/settings_window.mm and gamepad_access.mm at
// macos-final). On Linux and Windows nothing asks the person for the camera and microphone: the third window has
// two switches in place of the Mac's permission requests.
#include "app/audio.h"
#include "app/camera.h"
#include "app/gui/design.h"
#include "app/gui/real_gamepad.h"
#include "console/bluetooth_passthrough.h"
#include "app/gui/dialogs.h"
#include "app/ui.h"
#include <QComboBox>
#include <QDialog>
#include <QLabel>
#include <QMainWindow>
#include <QPointer>
#include <QPushButton>
#include <QSlider>
#include <QVBoxLayout>
#include <cmath>
#ifdef _WIN32
#include "host/radio/windows_adapter.h"
#include <QTimer>
#include <QAbstractItemView>
#endif

namespace app::gui {

namespace {

QString Str(const std::string& s) { return QString::fromStdString(s); }

// A settings window: a form beside the main window.
QDialog* MakeWindow(const char* name, const QString& title, Form* form) {
    auto* w = new QDialog(nullptr, Qt::Window | Qt::WindowTitleHint | Qt::WindowCloseButtonHint);
    w->setObjectName(name);
    w->setWindowTitle(title);
    w->setAttribute(Qt::WA_DeleteOnClose, false);
    auto* l = new QVBoxLayout(w);
    l->setContentsMargins(0, 0, 0, 0);
    l->addWidget(ScrollBody(form));
    FitDialog(w);
    if (QWidget* mw = MainWindow()) {
        w->move(mw->frameGeometry().center() - w->rect().center());
    }
    ApplyDarkTitleBar(w);
    return w;
}

QComboBox* Popup(const char* name, std::initializer_list<const char*> items, int width = 260) {
    auto* c = new QComboBox;
    c->setObjectName(name);
    for (const char* i : items) c->addItem(i);
    c->setFixedWidth(width);
    c->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    return c;
}

QString Percent(double v) { return QString("%1%").arg(int(v * 100 + 0.5)); }

// ---- Audio
class AudioWindow {
public:
    explicit AudioWindow(Ui& ui) : ui_(ui) {
        auto* form = new Form(480);
        form->Section("Playback");
        speakers_ = Popup("audioSource", {});
        speakers_->addItem("Disabled", 3);
        speakers_->addItem("TV and GamePad", 0);
        speakers_->addItem("TV Only", 1);
        speakers_->addItem("GamePad Only", 2);
        form->Row("Audio Source", speakers_);
        tvSound_ = Popup("tvAudioFormat", {"Stereo", "5.1 Surround"});
        form->Row("TV Audio Format", tvSound_);
        form->Footer("Changes to the TV audio format take effect the next time the console starts.");
        form->Section("Volume");
        auto volume = [&](const char* name, const QString& title, QLabel*& label) {
            auto* s = new QSlider(Qt::Horizontal);
            s->setObjectName(name);
            s->setRange(0, 1000);
            s->setFixedWidth(168);
            s->setAccessibleName(title);
            label = new QLabel("100%");
            label->setMinimumWidth(label->fontMetrics().horizontalAdvance("100%") + 4);
            label->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
            QFont f = label->font();
            f.setStyleHint(QFont::Monospace);
            label->setFont(f);
            QObject::connect(s, &QSlider::valueChanged, s, [this] { Changed(); });
            return s;
        };
        tvVolume_ = volume("tvVolume", "TV Volume", tvLabel_);
        form->Row("TV", {tvVolume_, tvLabel_});
        padVolume_ = volume("padVolume", "GamePad Volume", padLabel_);
        form->Row("GamePad", {padVolume_, padLabel_});
        QObject::connect(speakers_, &QComboBox::currentIndexChanged, speakers_, [this] { Changed(); });
        QObject::connect(tvSound_, &QComboBox::currentIndexChanged, tvSound_, [this] { Changed(); });
        window_ = MakeWindow("audioWindow", "Audio", form);
    }
    void Refresh() {
        const Settings& s = ui_.settings;
        refreshing_ = true;
        const int srcIdx = speakers_->findData(s.speakers);
        speakers_->setCurrentIndex(srcIdx >= 0 ? srcIdx : 1);
        tvVolume_->setValue(int(std::lround(s.tvVolume * 1000)));
        tvLabel_->setText(Percent(s.tvVolume));
        // The GamePad's own volume slider, which its firmware reads.
        padVolume_->setValue(int(std::lround(s.padVolume / 255.0 * 1000)));
        padLabel_->setText(Percent(s.padVolume / 255.0));
        tvSound_->setCurrentIndex(s.tvSurround ? 1 : 0);
        const bool enabled = s.speakers != 3;
        tvVolume_->setEnabled(enabled && s.speakers != 2);
        padVolume_->setEnabled(enabled && s.speakers != 1);
        refreshing_ = false;
    }
    QDialog* window_;
private:
    void Changed() {
        if (refreshing_) return;
        Settings& s = ui_.settings;
        s.tvVolume = float(tvVolume_->value() / 1000.0);
        s.padVolume = int(std::lround(padVolume_->value() / 1000.0 * 255));
        s.speakers = speakers_->currentData().toInt();
        s.tvSurround = tvSound_->currentIndex() == 1;
        ApplySettings(ui_);
    }
    Ui& ui_;
    QComboBox *speakers_, *tvSound_;
    QSlider *tvVolume_, *padVolume_;
    QLabel *tvLabel_, *padLabel_;
    bool refreshing_ = false;
};

// ---- Network
class ConnectionWindow {
public:
    explicit ConnectionWindow(Ui& ui) : ui_(ui) {
        auto* form = new Form(480);
        form->Section("GamePad");
        adapters_ = Popup("usbWifiAdapter", {"Built-in (Emulated)"});
        form->Row("Connection", adapters_);
#if defined(_WIN32)
        const char* driver = " Windows will ask for administrator approval the first time you set up an adapter.";
        setup_ = new QPushButton("Set Up Adapter…");
        setup_->setObjectName("manageAdapter");
        form->Row("Windows Driver", setup_);
        auto* timer = new QTimer(setup_);
        QObject::connect(timer, &QTimer::timeout, setup_, [this] {
            if (window_->isVisible() && !adapters_->view()->isVisible() && !btAdapters_->view()->isVisible()) Refresh();
        });
        timer->start(2000);
        QObject::connect(setup_, &QPushButton::clicked, adapters_, [this] {
            const uint32_t loc = adapters_->currentData().isNull() ? 0u : adapters_->currentData().toUInt();
            PrepareWindowsAdapter(window_, loc, true);
            Refresh();
        });
#elif defined(__APPLE__)
        const char* driver = "";
#else
        const char* driver = " On Linux, give yourself access to the adapter with a udev rule.";
#endif
        form->Footer(QString("Select a supported 5 GHz USB Wi-Fi adapter to pair a physical GamePad. "
                             "Switching modes restarts the console.") + driver);
        QObject::connect(adapters_, &QComboBox::activated, adapters_, [this] {
            if (refreshing_ || ui_.restart) return;
            const QVariant data = adapters_->currentData();
            const bool wantReal = !data.isNull();
            const bool isReal = ui_.settings.gamepad == GamepadMode::UsbWifi;
            if (wantReal) ui_.settings.usbWifiLocation = data.toUInt();
            if (wantReal != isReal) {
                ToggleRealGamePad(ui_, window_);
            } else if (wantReal) {
                ApplySettings(ui_);
            }
            Refresh();
        });
        form->Section("Bluetooth");
        btAdapters_ = Popup("btAdapters", {});
        form->Row("Connection", btAdapters_);
#ifdef _WIN32
        btSetup_ = new QPushButton("Set Up Adapter…");
        btSetup_->setObjectName("manageBtAdapter");
        form->Row("Windows Driver", btSetup_);
        QObject::connect(btSetup_, &QPushButton::clicked, btAdapters_, [this] {
            const uint32_t vp = btAdapters_->currentData().isNull() ? 0u : btAdapters_->currentData().toUInt();
            PrepareWindowsBluetoothAdapter(window_, vp, true);
            Refresh();
        });
#endif
        form->Footer("Select a dedicated USB Bluetooth adapter to pair real Wii Remotes and Wii U Pro Controllers. "
                     "Switching modes restarts the console.");
        QObject::connect(btAdapters_, &QComboBox::activated, btAdapters_, [this] {
            if (refreshing_ || ui_.restart) return;
            const QVariant data = btAdapters_->currentData();
            const bool wantPassthrough = !data.isNull();
            const bool isPassthrough = ui_.settings.bluetooth == BluetoothMode::UsbPassthrough;
            const uint32_t vp = wantPassthrough ? data.toUInt() : 0u;
            if (wantPassthrough != isPassthrough || (wantPassthrough && vp != ui_.settings.usbBtVidPid)) {
                SwitchBluetoothMode(ui_, window_, wantPassthrough, vp);
            }
            Refresh();
        });
        form->Section("Virtual Nintendo Network");
        customNetwork_ = new Switch;
        customNetwork_->setObjectName("customNetwork");
        customNetwork_->setAccessibleName("Use Virtual Nintendo Network");
        QObject::connect(customNetwork_, &QAbstractButton::toggled, customNetwork_, [this](bool on) {
            if (refreshing_) return;
            ui_.settings.customNetwork = on;
            ApplySettings(ui_);
        });
        form->Row("Use Virtual Nintendo Network", customNetwork_);
        form->Footer("Redirects online services to your local Virtual Nintendo Network server (127.0.0.1). Restart the console to apply.");
        window_ = MakeWindow("connectionWindow", "Network", form);
    }
    void Refresh() {
        refreshing_ = true;
        customNetwork_->setChecked(ui_.settings.customNetwork);
        const bool isReal = ui_.settings.gamepad == GamepadMode::UsbWifi;
        const uint32_t saved = ui_.settings.usbWifiLocation;
        const auto& adapters = RealGamePadAdapters();
        adapters_->clear();
        adapters_->addItem("Built-in (Emulated)", QVariant());
        int select = 0;
        for (const auto& a : adapters) {
            QString title = Str(a.displayName);
            for (int n = 2; adapters_->findText(title) >= 0; ++n) title = QString("%1 (%2)").arg(Str(a.displayName)).arg(n);
            adapters_->addItem(title, a.locationId);
            if (isReal && (saved == 0 || a.locationId == saved) && select == 0) select = adapters_->count() - 1;
        }
#ifdef _WIN32
        int winCount = 0;
        bool winBound = false;
        QString winName;
        winadapter::Visit([&](const auto& device, auto, auto&) {
            ++winCount;
            winBound = device.winusb;
            winName = QString::fromUtf8(device.model->name);
            return true;
        });
        if (adapters.empty() && winCount > 0) {
            const QString label = winCount == 1 ? winName : "USB Wi-Fi Adapter";
            adapters_->addItem(label, 0u);
            if (isReal) select = adapters_->count() - 1;
        }
        setup_->setEnabled(winCount > 0 && !isReal);
        setup_->setText(isReal ? "In Use" : winCount > 1 ? "Manage Adapter…" :
                        winBound ? "Restore Previous Driver…" : "Set Up Adapter…");
        setup_->setToolTip(isReal ? "Switch to Built-in (Emulated) to change the driver." : "");
#endif
        if (isReal && select == 0) {
            adapters_->addItem("Real GamePad (Not Connected)", saved);
            select = adapters_->count() - 1;
        }
        adapters_->setCurrentIndex(select);
        adapters_->setEnabled(!ui_.restart);

        // ---- Bluetooth section
        const bool isBtPass = ui_.settings.bluetooth == BluetoothMode::UsbPassthrough;
        const uint32_t savedBt = ui_.settings.usbBtVidPid;
        btAdapters_->clear();
        btAdapters_->addItem("Built-in (Emulated)", QVariant());
        int btSelect = 0;
#ifdef _WIN32
        std::vector<winadapter::BtDevice> btDevs;
        winadapter::VisitBluetooth([&](const auto& d, auto, auto&) {
            btDevs.push_back(d);
            return true;
        });
        // Show dedicated/external USB Bluetooth dongles before the active system Bluetooth radio.
        std::stable_sort(btDevs.begin(), btDevs.end(), [](const auto& a, const auto& b) {
            return !a.activeSystemBth && b.activeSystemBth;
        });
        for (const auto& d : btDevs) {
            const uint32_t vp = (uint32_t(d.vid) << 16) | d.pid;
            QString label = QString::fromWCharArray(d.name);
            if (d.activeSystemBth) label += " (System)";
            btAdapters_->addItem(label, vp);
            if (isBtPass && (savedBt == 0 || savedBt == vp) && btSelect == 0)
                btSelect = btAdapters_->count() - 1;
        }
        if (isBtPass && btSelect == 0) {
            btAdapters_->addItem("USB Bluetooth (Not Connected)", savedBt);
            btSelect = btAdapters_->count() - 1;
        }
        btAdapters_->setCurrentIndex(btSelect);
        btAdapters_->setEnabled(!ui_.restart);

        const uint32_t targetVp = btAdapters_->currentData().isNull() ? 0u : btAdapters_->currentData().toUInt();
        const winadapter::BtDevice* targetBt = nullptr;
        for (const auto& d : btDevs) {
            const uint32_t vp = (uint32_t(d.vid) << 16) | d.pid;
            if ((targetVp && vp == targetVp) || (!targetVp && !d.activeSystemBth)) {
                targetBt = &d;
                break;
            }
        }
        if (!targetBt && !btDevs.empty()) targetBt = &btDevs.front();
        btSetup_->setEnabled(targetBt != nullptr && !isBtPass);
        btSetup_->setText(isBtPass ? "In Use" :
                          (targetBt && targetBt->winusb) ? "Restore Previous Driver…" : "Set Up Adapter…");
        btSetup_->setToolTip(isBtPass ? "Switch to Built-in (Emulated) to change the driver." : "");
#else
        for (const auto& a : console::BtPassthrough::ListAdapters()) {
            const uint32_t vp = (uint32_t(a.vid) << 16) | a.pid;
            btAdapters_->addItem(Str(a.displayName), vp);
            if (isBtPass && (savedBt == 0 || savedBt == vp) && btSelect == 0)
                btSelect = btAdapters_->count() - 1;
        }
        if (isBtPass && btSelect == 0) {
            btAdapters_->addItem("USB Bluetooth (Not Connected)", savedBt);
            btSelect = btAdapters_->count() - 1;
        }
        btAdapters_->setCurrentIndex(btSelect);
        btAdapters_->setEnabled(!ui_.restart);
#endif
        refreshing_ = false;
    }
    QDialog* window_;
private:
#ifdef _WIN32
    QPushButton* setup_;
    QPushButton* btSetup_;
#endif
    Ui& ui_;
    QComboBox* adapters_;
    QComboBox* btAdapters_;
    Switch* customNetwork_ = nullptr;
    bool refreshing_ = false;
};

// ---- Camera & Mic
class AccessWindow {
public:
    explicit AccessWindow(Ui& ui) : ui_(ui) {
        auto* form = new Form(480);
        form->Section("Built-in GamePad");
        cameraDevice_ = Popup("cameraDevice", {"Disabled", "Default"});
        form->Row("Camera", cameraDevice_);
        micDevice_ = Popup("accessMicDevice", {"Disabled", "Default"});
        form->Row("Microphone", micDevice_);
        form->Footer("Choose which camera and microphone the built-in GamePad uses. Changes apply immediately.");
        QObject::connect(cameraDevice_, &QComboBox::activated, cameraDevice_, [this] {
            if (refreshing_) return;
            const QVariant v = cameraDevice_->currentData();
            ui_.settings.padCamera = !v.isNull();
            ui_.settings.cameraDevice = v.isNull() ? std::string() : v.toString().toStdString();
            ApplySettings(ui_);
        });
        QObject::connect(micDevice_, &QComboBox::activated, micDevice_, [this] {
            if (refreshing_) return;
            const QVariant v = micDevice_->currentData();
            ui_.settings.padMicrophone = !v.isNull();
            ui_.settings.micDevice = v.isNull() ? std::string() : v.toString().toStdString();
            ApplySettings(ui_);
        });
        window_ = MakeWindow("accessWindow", "Camera & Mic", form);
    }
    void Refresh() {
        refreshing_ = true;
        cameraDevice_->clear();
        cameraDevice_->addItem("Disabled", QVariant());
        cameraDevice_->addItem("Default", QString());
        int camIdx = ui_.settings.padCamera ? 1 : 0;
        for (const auto& name : ListCameras()) {
            const QString qname = Str(name);
            cameraDevice_->addItem(qname, qname);
            if (ui_.settings.padCamera && !ui_.settings.cameraDevice.empty() && ui_.settings.cameraDevice == name)
                camIdx = cameraDevice_->count() - 1;
        }
        cameraDevice_->setCurrentIndex(camIdx);

        micDevice_->clear();
        micDevice_->addItem("Disabled", QVariant());
        micDevice_->addItem("Default", QString());
        int micIdx = ui_.settings.padMicrophone ? 1 : 0;
        for (const auto& name : Audio::ListMicrophones()) {
            const QString qname = Str(name);
            micDevice_->addItem(qname, qname);
            if (ui_.settings.padMicrophone && !ui_.settings.micDevice.empty() && ui_.settings.micDevice == name)
                micIdx = micDevice_->count() - 1;
        }
        micDevice_->setCurrentIndex(micIdx);
        refreshing_ = false;
    }
    QDialog* window_;
private:
    Ui& ui_;
    QComboBox *cameraDevice_, *micDevice_;
    bool refreshing_ = false;
};

AudioWindow* g_audio = nullptr;
ConnectionWindow* g_connection = nullptr;
AccessWindow* g_access = nullptr;

template <typename W>
void Show(W*& w, Ui& ui) {
    if (!w) w = new W(ui);
    w->Refresh();
    w->window_->show();
    w->window_->raise();
    w->window_->activateWindow();
}

} // namespace

void DropSettingsWindows() {
    auto drop = [](auto*& w) { if (w) { delete w->window_; delete w; w = nullptr; } };
    drop(g_audio);
    drop(g_connection);
    drop(g_access);
}

void RefreshSettingsWindows(Ui&) {
    if (g_audio && g_audio->window_->isVisible()) g_audio->Refresh();
    if (g_connection && g_connection->window_->isVisible()) g_connection->Refresh();
    if (g_access && g_access->window_->isVisible()) g_access->Refresh();
}

} // namespace app::gui

namespace app {

void ShowAudioSettings(Ui& ui) { gui::Show(gui::g_audio, ui); }
void ShowNetworkSettings(Ui& ui) { gui::Show(gui::g_connection, ui); }
void ShowGamePadAccess(Ui& ui) { gui::Show(gui::g_access, ui); }

}
