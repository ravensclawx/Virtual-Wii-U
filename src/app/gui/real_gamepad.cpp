#include "app/gui/real_gamepad.h"
#include "app/frontend.h"
#include "app/gui/design.h"
#include "app/prefs.h"
#include "app/ui.h"
#include "console/bluetooth_passthrough.h"
#include "host/radio/usb_air_bridge.h"
#include <QApplication>
#include <QCheckBox>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace app::gui {

namespace {

std::vector<host::radio::RadioAdapterInfo> g_adapters;
std::function<void()> g_changed;
std::thread g_watcher;
std::mutex g_lock;
std::condition_variable g_wake;
bool g_stop = false;

constexpr const char* kSkipConfirm = "RealGamePadSkipConfirm";

void Take(std::vector<host::radio::RadioAdapterInfo> now) {
    const bool same = now.size() == g_adapters.size() &&
        std::equal(now.begin(), now.end(), g_adapters.begin(), [](const auto& a, const auto& b) {
            return a.locationId == b.locationId && a.vid == b.vid && a.pid == b.pid;
        });
    g_adapters = std::move(now);
    if (!same && g_changed) g_changed();
}

void SwitchGamePad(Ui& ui) {
    Settings& s = ui.settings;
    if (s.gamepad == GamepadMode::UsbWifi) {
        s.gamepad = GamepadMode::BuiltIn;
    } else {
        s.gamepad = GamepadMode::UsbWifi;
        // The adapter chosen in Settings, if it is the one plugged in; otherwise the first one there.
        const bool present = std::any_of(g_adapters.begin(), g_adapters.end(),
            [&](const auto& a) { return a.locationId == s.usbWifiLocation; });
        if (!present) s.usbWifiLocation = 0;
    }
    s.Save();
    ui.restart = true;
    ui.frontend->turnOff.store(true);   // the console and GamePad turn off and save; the program then starts again
}

} // namespace

const std::vector<host::radio::RadioAdapterInfo>& RealGamePadAdapters() { return g_adapters; }

void WatchRealGamePadAdapters(std::function<void()> changed) {
    g_changed = std::move(changed);
    if (g_watcher.joinable()) return;
    Take(host::radio::UsbAirBridge::ListAdapters());   // the first look, on this thread (it registers the drivers)
    g_watcher = std::thread([] {
        std::unique_lock lock(g_lock);
        while (!g_stop) {
            g_wake.wait_for(lock, std::chrono::seconds(2), [] { return g_stop; });
            if (g_stop) break;
            lock.unlock();
            auto now = host::radio::UsbAirBridge::ListAdapters();
            QMetaObject::invokeMethod(qApp, [now = std::move(now)]() mutable { Take(std::move(now)); }, Qt::QueuedConnection);
            lock.lock();
        }
    });
}

void StopWatchingRealGamePadAdapters() {
    {
        std::lock_guard lock(g_lock);
        g_stop = true;
    }
    g_wake.notify_all();
    if (g_watcher.joinable()) g_watcher.join();
    g_changed = nullptr;
}

void ToggleRealGamePad(Ui& ui, QWidget* parent) {
    if (ui.restart || ui.frontend->quit.load() || ui.frontend->turnOff.load()) return;
    const bool toReal = ui.settings.gamepad != GamepadMode::UsbWifi;
#ifdef _WIN32
    if (toReal) {
        if (!PrepareWindowsAdapter(parent, ui.settings.usbWifiLocation, false)) return;
        Take(host::radio::UsbAirBridge::ListAdapters());
    }
#endif
    if (toReal && g_adapters.empty()) return;
    if (prefs::GetBool(kSkipConfirm, false)) { SwitchGamePad(ui); return; }

    QString name;
    if (toReal) {
        const auto selected = std::find_if(g_adapters.begin(), g_adapters.end(), [&](const auto& a) {
            return a.locationId == ui.settings.usbWifiLocation;
        });
        name = QString::fromStdString((selected == g_adapters.end() ? g_adapters.front() : *selected).displayName);
    }
    QMessageBox box(parent);
    box.setIconPixmap(GlyphIcon(Glyph::Antenna, box.palette().color(QPalette::WindowText), 48).pixmap(48, 48));
    box.setWindowTitle(toReal ? "Connect Real GamePad" : "Use Built-in GamePad");
    box.setText(toReal ? "Connect Real GamePad?" : "Use Built-in GamePad?");
    box.setInformativeText(toReal
        ? QString("The console will restart and use “%1”. Unsaved progress will be lost.").arg(name)
        : QString("The console will restart. Unsaved progress will be lost."));
    QPushButton* restart = box.addButton("Restart", QMessageBox::AcceptRole);
    box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(restart);
    auto* dontAsk = new QCheckBox("Don’t ask again");
    box.setCheckBox(dontAsk);
    box.exec();
    if (box.clickedButton() != restart) return;
    if (dontAsk->isChecked()) prefs::Set(kSkipConfirm, "1");
    SwitchGamePad(ui);
}

void SwitchBluetoothMode(Ui& ui, QWidget* parent, bool passthrough, uint32_t vidPid) {
    if (ui.restart || ui.frontend->quit.load() || ui.frontend->turnOff.load()) return;
#ifdef _WIN32
    if (passthrough) {
        if (!PrepareWindowsBluetoothAdapter(parent, vidPid, false)) return;
    }
#endif
    QString name;
    if (passthrough) {
        const auto adapters = console::BtPassthrough::ListAdapters();
        const uint16_t vid = uint16_t(vidPid >> 16), pid = uint16_t(vidPid & 0xFFFFu);
        auto it = std::find_if(adapters.begin(), adapters.end(), [&](const auto& a) {
            return !vidPid || (a.vid == vid && a.pid == pid);
        });
        if (it == adapters.end()) {
            QMessageBox::warning(parent, "USB Bluetooth Adapter",
                "Could not open the selected USB Bluetooth adapter. Make sure its Windows driver is set up in Settings → Network.");
            return;
        }
        name = QString::fromStdString(it->displayName);
        vidPid = (uint32_t(it->vid) << 16) | it->pid;
    }

    QMessageBox box(parent);
    box.setWindowTitle(passthrough ? "Use USB Bluetooth Adapter" : "Use Built-in Bluetooth");
    box.setText(passthrough ? "Use USB Bluetooth Adapter?" : "Use Built-in Bluetooth?");
    box.setInformativeText(passthrough
        ? QString("The console will restart and pass “%1” directly to the Wii U for real Wii Remotes and Pro Controllers. Unsaved progress will be lost.").arg(name)
        : QString("The console will restart and use the built-in emulated Bluetooth module. Unsaved progress will be lost."));
    QPushButton* restart = box.addButton("Restart", QMessageBox::AcceptRole);
    box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(restart);
    box.exec();
    if (box.clickedButton() != restart) return;

    ui.settings.bluetooth = passthrough ? BluetoothMode::UsbPassthrough : BluetoothMode::BuiltIn;
    if (passthrough) ui.settings.usbBtVidPid = vidPid;
    ui.settings.Save();
    ui.restart = true;
    ui.frontend->turnOff.store(true);
}

}
