#include "host/radio/radio_device.h"
#include "host/radio/usb_transport.h"
#include <mutex>

namespace host::radio {

namespace {

std::mutex& RegistryMutex() {
    static std::mutex m;
    return m;
}

std::vector<RadioDriverFactory>& Registry() {
    static std::vector<RadioDriverFactory> reg;
    return reg;
}

void EnsureBuiltinsRegistered() {
    static std::once_flag once;
    std::call_once(once, [] {
        RegisterRtw8822buDriver();
    });
}

} // namespace

void RegisterRadioDriver(RadioDriverFactory factory) {
    std::lock_guard<std::mutex> lk(RegistryMutex());
    Registry().push_back(std::move(factory));
}

std::vector<RadioAdapterInfo> ProbeConnectedRadios() {
    EnsureBuiltinsRegistered();
    const auto usbDevs = EnumerateUsbDevices();
    std::vector<RadioAdapterInfo> found;
    std::lock_guard<std::mutex> lk(RegistryMutex());
    for (const auto& u : usbDevs) {
        for (const auto& drv : Registry()) {
            std::string friendly;
            if (drv.match && drv.match(u.vid, u.pid, friendly)) {
                RadioAdapterInfo info;
                info.driverName = drv.name;
                info.displayName = !friendly.empty() ? friendly
                    : (!u.product.empty() ? u.product : drv.name);
                info.vid = u.vid;
                info.pid = u.pid;
                info.locationId = u.locationId;
                info.supports5GHz = true;
                found.push_back(std::move(info));
                break;
            }
        }
    }
    return found;
}

std::unique_ptr<RadioDevice> OpenRadio(const RadioAdapterInfo& info, const std::string& firmwareDir, std::string& error) {
    EnsureBuiltinsRegistered();
    std::function<std::unique_ptr<RadioDevice>(const RadioAdapterInfo&)> creator;
    {
        std::lock_guard<std::mutex> lk(RegistryMutex());
        for (const auto& drv : Registry()) {
            if (drv.name == info.driverName) {
                creator = drv.create;
                break;
            }
        }
    }
    if (!creator) {
        error = "Unknown USB Wi-Fi driver: " + info.driverName;
        return nullptr;
    }
    auto dev = creator(info);
    if (!dev || !dev->Open(firmwareDir, error)) return nullptr;
    return dev;
}

std::unique_ptr<RadioDevice> OpenFirstRadio(const std::string& firmwareDir, std::string& error) {
    const auto radios = ProbeConnectedRadios();
    if (radios.empty()) {
        error = "No supported 5 GHz USB Wi-Fi adapter detected";
        return nullptr;
    }
    return OpenRadio(radios[0], firmwareDir, error);
}

} // namespace host::radio
