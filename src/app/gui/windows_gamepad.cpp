#include "app/gui/real_gamepad.h"
#include "console/bluetooth_passthrough.h"
#include "host/radio/usb_air_bridge.h"
#include "host/radio/usb_transport.h"
#include "host/radio/windows_adapter.h"
#include <shellapi.h>
#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QMessageBox>
#include <QProgressDialog>
#include <QPushButton>
#include <QTimer>
#include <algorithm>

namespace app::gui {
namespace {
constexpr auto title = "GamePad Adapter";

// Windows asks for elevation for the helper alone. No shell, scripts or driver downloads.
DWORD Install(QWidget* parent, const winadapter::Device& device, bool restore) {
    const auto path = QDir::toNativeSeparators(QCoreApplication::applicationDirPath() + "/GamePadAdapter.exe").toStdWString();
    const QString id = QString::fromWCharArray(device.id);
    if (id.contains('"')) return ERROR_INVALID_PARAMETER;
    const auto args = QString("%1 \"%2\"").arg(restore ? "restore" : "setup", id).toStdWString();
    SHELLEXECUTEINFOW launch{};
    launch.cbSize = sizeof(launch);
    launch.hwnd = reinterpret_cast<HWND>(parent->winId());
    launch.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    launch.lpVerb = L"runas";
    launch.lpFile = path.c_str();
    launch.lpParameters = args.c_str();
    launch.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&launch)) return GetLastError();
    if (!launch.hProcess) return ERROR_INVALID_HANDLE;

    QProgressDialog progress(restore ? "Restoring the previous driver…" : "Setting up the GamePad adapter…",
                             QString(), 0, 0, parent);
    progress.setWindowTitle(title);
    progress.setWindowFlags(Qt::Dialog | Qt::CustomizeWindowHint | Qt::WindowTitleHint);
    progress.setMinimumDuration(0);
    QTimer poll;
    QObject::connect(&poll, &QTimer::timeout, &progress, [&] {
        if (WaitForSingleObject(launch.hProcess, 0) != WAIT_TIMEOUT) progress.accept();
    });
    poll.start(100);
    progress.exec();
    DWORD result;
    if (WaitForSingleObject(launch.hProcess, 0) == WAIT_TIMEOUT) result = ERROR_IO_PENDING;
    else if (!GetExitCodeProcess(launch.hProcess, &result)) result = GetLastError();
    CloseHandle(launch.hProcess);
    return result;
}

QString Failure(DWORD code) {
    switch (code) {
    case ERROR_DEVICE_NOT_CONNECTED: return "Reconnect the adapter and try again.";
    case ERROR_BUSY: return "Windows can’t confirm this adapter is disconnected from Wi-Fi. Disconnect it from any network or use a dedicated adapter.";
    case ERROR_FILE_NOT_FOUND: return "Extract the whole ZIP so GamePadAdapter.exe is beside Virtual Wii U.exe.";
    case ERROR_NO_MORE_ITEMS: return "Windows has no previous driver saved for this adapter. The current driver is unchanged.";
    case ERROR_SUCCESS_REBOOT_REQUIRED: return "Restart Windows to finish the driver change.";
    case ERROR_IO_PENDING: return "Windows is still working. Check the adapter again in a moment.";
    default: return QString("Windows could not change the adapter driver (error %1).").arg(code);
    }
}

bool Probe(const host::radio::RadioAdapterInfo& adapter) {
    host::radio::UsbTransport usb;
    std::string error;
    return usb.Open(adapter.vid, adapter.pid, adapter.locationId, error) &&
        usb.FindBulkPipe(true) && usb.FindBulkPipe(false);
}
}

bool PrepareWindowsAdapter(QWidget* parent, uint32_t location, bool manage) {
    using host::radio::UsbAirBridge;
    const auto adapters = UsbAirBridge::ListAdapters();
    auto chosen = std::find_if(adapters.begin(), adapters.end(), [location](const auto& a) {
        return !location || a.locationId == location;
    });
    if (chosen == adapters.end() && adapters.empty()) location = 0;
    if (chosen != adapters.end() && !manage && Probe(*chosen)) return true;

    std::vector<winadapter::Device> devices;
    winadapter::Visit([&](auto& device, auto, auto&) {
        if (!location || (chosen != adapters.end() && device.model->vid == chosen->vid && device.model->pid == chosen->pid))
            devices.push_back(device);
        return true;
    });
    if (devices.size() != 1) {
        QMessageBox::information(parent, title, devices.empty()
            ? "Connect a supported 5 GHz USB Wi-Fi adapter, such as the NETGEAR A6150. If you moved it, choose Automatic in GamePad Connection."
            : "Leave just the adapter you want to set up plugged in. You can reconnect the others after setup.");
        return false;
    }
    const auto& device = devices.front();
    const bool restore = device.winusb && manage;
    if (!device.winusb || restore) {
        QMessageBox confirm(parent);
        confirm.setWindowTitle(title);
        confirm.setText(QString(restore ? "Restore the previous driver for %1?" : "Set up %1 for your GamePad?")
                            .arg(device.model->name));
        confirm.setInformativeText(restore
            ? "Windows will try to restore the driver it saved. To use this adapter with a GamePad again, run setup again."
            : "Windows will dedicate this adapter to the GamePad. It won’t provide internet access. Disconnect it from Wi-Fi first, then approve the Windows administrator prompt.");
        auto* action = confirm.addButton(restore ? "Restore Driver" : "Set Up Adapter", QMessageBox::AcceptRole);
        action->setObjectName("confirmAdapterChange");
        confirm.setDefaultButton(confirm.addButton(QMessageBox::Cancel));
        confirm.exec();
        if (confirm.clickedButton() != action) return false;
        DWORD code = Install(parent, device, restore);
        if (code == ERROR_CANCELLED) return false;
        if (code) {
            QMessageBox::warning(parent, title, Failure(code));
            return false;
        }
        if (restore) {
            QMessageBox::information(parent, title, "Windows restored the previous driver.");
            return false;
        }
    }
    // PnP can return before libusb sees the new endpoints. Never request a console restart on failure.
    QElapsedTimer elapsed;
    elapsed.start();
    do {
        for (const auto& a : UsbAirBridge::ListAdapters()) {
            if (a.vid == device.model->vid && a.pid == device.model->pid &&
                (!location || location == a.locationId) && Probe(a)) {
                if (manage) QMessageBox::information(parent, title, "Adapter ready. Choose GamePad → Use Real GamePad to connect.");
                return true;
            }
        }
        QEventLoop wait;
        QTimer::singleShot(200, &wait, &QEventLoop::quit);
        wait.exec(QEventLoop::ExcludeUserInputEvents);
    } while (elapsed.elapsed() < 5000);
    QMessageBox::warning(parent, title, "The adapter isn’t responding. Close any other app using it, unplug it and plug it back in, then try again.");
    return false;
}

bool PrepareWindowsBluetoothAdapter(QWidget* parent, uint32_t vidPid, bool manage) {
    constexpr auto btTitle = "USB Bluetooth Adapter";
    const uint16_t wantVid = uint16_t(vidPid >> 16);
    const uint16_t wantPid = uint16_t(vidPid & 0xFFFFu);

    auto probeReady = [&](uint16_t v, uint16_t p) -> bool {
        for (const auto& a : console::BtPassthrough::ListAdapters()) {
            if ((!v && !p) || (a.vid == v && a.pid == p)) return true;
        }
        return false;
    };
    if (!manage && probeReady(wantVid, wantPid)) return true;

    std::vector<winadapter::BtDevice> devices;
    winadapter::VisitBluetooth([&](const auto& d, auto, auto&) {
        if (!vidPid || (d.vid == wantVid && d.pid == wantPid)) devices.push_back(d);
        return true;
    });
    // If auto-selecting and multiple BT adapters exist, prefer dedicated (non-system) USB dongles.
    if (!vidPid && devices.size() > 1) {
        std::vector<winadapter::BtDevice> dedicated;
        for (const auto& d : devices) if (!d.activeSystemBth) dedicated.push_back(d);
        if (!dedicated.empty()) devices = std::move(dedicated);
    }
    if (devices.empty()) {
        QMessageBox::information(parent, btTitle,
            "Connect a USB Bluetooth adapter to pair real Wii Remotes and Pro Controllers.");
        return false;
    }
    const auto& device = devices.front();
    const bool restore = device.winusb && manage;
    if (!device.winusb || restore) {
        QMessageBox confirm(parent);
        confirm.setWindowTitle(btTitle);
        const QString devName = QString::fromWCharArray(device.name);
        confirm.setText(QString(restore ? "Restore the previous driver for %1?"
                                        : "Set up %1 for Virtual Wii U?").arg(devName));
        QString info = restore
            ? "Windows will restore the previous Bluetooth driver saved for this adapter."
            : "Windows will bind this USB Bluetooth adapter to WinUSB so Virtual Wii U can talk directly to real Wii Remotes. Approve the Windows administrator prompt to continue.";
        if (!restore && device.activeSystemBth) {
            info += "\n\nWarning: This adapter is currently active as your PC’s Windows Bluetooth radio. Use a dedicated external USB Bluetooth dongle if you want to keep Windows Bluetooth working.";
        }
        confirm.setInformativeText(info);
        auto* action = confirm.addButton(restore ? "Restore Driver" : "Set Up Adapter", QMessageBox::AcceptRole);
        confirm.setDefaultButton(confirm.addButton(QMessageBox::Cancel));
        confirm.exec();
        if (confirm.clickedButton() != action) return false;

        const auto path = QDir::toNativeSeparators(QCoreApplication::applicationDirPath() + "/GamePadAdapter.exe").toStdWString();
        const QString id = QString::fromWCharArray(device.id);
        if (id.contains('"')) return false;
        const auto args = QString("%1 \"%2\"").arg(restore ? "bt-restore" : "bt-setup", id).toStdWString();
        SHELLEXECUTEINFOW launch{};
        launch.cbSize = sizeof(launch);
        launch.hwnd = reinterpret_cast<HWND>(parent->winId());
        launch.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
        launch.lpVerb = L"runas";
        launch.lpFile = path.c_str();
        launch.lpParameters = args.c_str();
        launch.nShow = SW_SHOWNORMAL;
        DWORD code = ERROR_SUCCESS;
        if (!ShellExecuteExW(&launch)) {
            code = GetLastError();
        } else if (!launch.hProcess) {
            code = ERROR_INVALID_HANDLE;
        } else {
            QProgressDialog progress(restore ? "Restoring the previous driver…" : "Setting up the USB Bluetooth adapter…",
                                     QString(), 0, 0, parent);
            progress.setWindowTitle(btTitle);
            progress.setWindowFlags(Qt::Dialog | Qt::CustomizeWindowHint | Qt::WindowTitleHint);
            progress.setMinimumDuration(0);
            QTimer poll;
            QObject::connect(&poll, &QTimer::timeout, &progress, [&] {
                if (WaitForSingleObject(launch.hProcess, 0) != WAIT_TIMEOUT) progress.accept();
            });
            poll.start(100);
            progress.exec();
            if (WaitForSingleObject(launch.hProcess, 0) == WAIT_TIMEOUT) code = ERROR_IO_PENDING;
            else if (!GetExitCodeProcess(launch.hProcess, &code)) code = GetLastError();
            CloseHandle(launch.hProcess);
        }
        if (code == ERROR_CANCELLED) return false;
        if (code) {
            QMessageBox::warning(parent, btTitle, Failure(code));
            return false;
        }
        if (restore) {
            QMessageBox::information(parent, btTitle, "Windows restored the previous Bluetooth driver.");
            return false;
        }
    }

    QElapsedTimer elapsed;
    elapsed.start();
    do {
        if (probeReady(device.vid, device.pid)) {
            if (manage) QMessageBox::information(parent, btTitle, "Adapter ready. Select it under Bluetooth → Connection to use it.");
            return true;
        }
        QEventLoop wait;
        QTimer::singleShot(200, &wait, &QEventLoop::quit);
        wait.exec(QEventLoop::ExcludeUserInputEvents);
    } while (elapsed.elapsed() < 5000);
    QMessageBox::warning(parent, btTitle, "The Bluetooth adapter isn’t responding. Unplug it and plug it back in, then try again.");
    return false;
}
}
