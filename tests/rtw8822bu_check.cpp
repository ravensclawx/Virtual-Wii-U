// Live hardware smoke test for Realtek RTL8822BU userspace USB Wi-Fi driver (e.g. Netgear A6150).
// Run manually when a supported USB Wi-Fi adapter is plugged in.
#include "host/radio/radio_device.h"
#include "host/radio/softap.h"
#include "host/radio/usb_air_bridge.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

using namespace host::radio;

int main() {
    auto list = UsbAirBridge::ListAdapters();
    std::printf("Detected %zu supported USB Wi-Fi adapter(s):\n", list.size());
    for (const auto& a : list) {
        std::printf("  - %s (driver=%s, %04x:%04x, loc=0x%08x)\n",
                    a.displayName.c_str(), a.driverName.c_str(), a.vid, a.pid, a.locationId);
    }
    if (list.empty()) {
        std::fprintf(stderr, "No supported USB Wi-Fi adapter connected.\n");
        return 1;
    }

    std::string err;
    auto dev = OpenFirstRadio(UsbAirBridge::DefaultFirmwareDir(), err);
    if (!dev) {
        std::fprintf(stderr, "OpenFirstRadio failed: %s\n", err.c_str());
        return 2;
    }

    uint8_t mac[6];
    dev->GetMacAddress(mac);
    dev->SetBssid(mac, mac, true);

    std::atomic<int> rxFrames{0};
    dev->SetRxCallback([&](const uint8_t* frame, size_t len, const RadioRxMeta& meta) {
        int n = rxFrames.fetch_add(1) + 1;
        if (n <= 8) {
            std::printf("  [RX #%d] len=%zu fc=0x%02x rssi=%d rate=0x%02x\n", n, len, frame[0], meta.rssi, meta.rate);
        }
    });

    const uint64_t t1 = dev->ReadTsfUs();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const uint64_t t2 = dev->ReadTsfUs();
    const uint64_t dt = t2 - t1;
    std::printf("Hardware TSF: t1=%llu us, t2=%llu us, delta=%llu us\n",
                (unsigned long long)t1, (unsigned long long)t2, (unsigned long long)dt);
    if (dt < 80000 || dt > 150000) {
        std::fprintf(stderr, "FAIL: TSF delta out of expected 100ms range\n");
        return 3;
    }

    // Listen on 5 GHz non-DFS channels 36 & 48
    for (uint8_t ch : {36, 48}) {
        dev->SetChannel(ch, 20);
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
    }

    // Verify 5 GHz SoftAP beacon TX
    SoftAp ap;
    SoftApConfig cfg;
    cfg.up = true;
    std::memcpy(cfg.bssid, mac, 6);
    cfg.ssid = "VirtualWiiU_Test";
    cfg.channel = 36;
    cfg.bwMhz = 20;
    cfg.wsec = 4;
    cfg.key = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    ap.Configure(cfg);
    auto bcn = ap.BuildBeaconOrProbeResp(false, (const uint8_t*)"\xFF\xFF\xFF\xFF\xFF\xFF", dev->ReadTsfUs());
    const bool txOk = dev->TxFrame(bcn.data(), bcn.size(), RadioTxQueue::Beacon, true, false);
    std::printf("5 GHz Beacon TX: %s | 5 GHz RX frames: %d\n", txOk ? "OK" : "FAIL", rxFrames.load());

    dev->Close();
    return txOk ? 0 : 4;
}
