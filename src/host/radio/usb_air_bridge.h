#pragma once
// Clean bridge between Virtual Wii U's DRH Wi-Fi chip model (DrhWifi) and a real
// macOS userspace USB Wi-Fi 5 GHz SoftAP (RadioDevice + SoftAp).
#include "host/radio/radio_device.h"
#include "host/radio/softap.h"
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace host::radio {

struct UsbAirEvent {
    enum class Type { StationJoined, StationLeft, EthernetRx };
    Type type = Type::EthernetRx;
    uint8_t mac[6] = {};
    bool wpa2Ready = false;
    std::vector<uint8_t> ethFrame;
};

class UsbAirBridge {
public:
    static UsbAirBridge& Instance();

    // Register all supported USB Wi-Fi chipset drivers (idempotent).
    static void RegisterAllDrivers();

    // Locate bundled Realtek/vendor firmware directory (inside .app bundle or dev tree).
    static std::string DefaultFirmwareDir();

    // Enumerate currently plugged-in supported USB Wi-Fi adapters.
    static std::vector<RadioAdapterInfo> ListAdapters();

    // Open USB adapter (locationId == 0 picks the first detected adapter) and start 5 GHz SoftAP.
    bool Start(uint32_t locationId, std::string& error, const std::string& firmwareDir = {});
    void Stop();

    bool Active() const { return active_.load(std::memory_order_acquire); }
    std::string ActiveAdapterName() const;

    // Called by DrhWifi whenever its AP configuration changes (up/down, ssid, wsec, key, chanspec, vndr_ie).
    void SyncApState(bool up, bool apMode, const uint8_t bssid[6],
                     const std::string& ssid, uint32_t wsec, uint32_t wpaAuth,
                     const std::string& key, uint32_t chanspec, uint32_t maxAssoc,
                     const std::vector<std::vector<uint8_t>>& vndrIes);

    // Called by DrhWifi::ToAir() to send an Ethernet frame over 5 GHz Wi-Fi to the real GamePad.
    bool SendEthernet(const uint8_t* ethFrame, size_t len);

    // Called by DrhWifi::AirPoll() to drain station join/leave and RX Ethernet frames.
    bool PollEvent(UsbAirEvent& out);

    // Called by DrhWifi::TimeTick() to lock DRH's Event(82) TSF to live hardware TSF microseconds.
    uint64_t ReadTsfUs();

    // Smooth, zero-USB-overhead estimate of live hardware REG_TSFTR microseconds (calibrated from ReadTsfUs()).
    uint64_t EstimatedTsfUs();

    // Jitter-free guest-clock-domain TSF anchored by scheduler.cpp to hardware REG_TSFTR.
    void SetGuestTsfOffsetUs(int64_t offsetUs);
    void ClearGuestTsfOffset();
    uint64_t GuestTsfUs(uint64_t drhNowUs);

    // Wake-on-wireless over the real radio (SoftAp::SendWakePacket, ListenForWake).
    bool SendWakePacket(const uint8_t* ethFrame, size_t len, const uint8_t key[16]);
    void ListenForWake(const uint8_t own[6], const uint8_t from[6], const uint8_t key[16]);
    void StopWakeListen();
    bool TakeWakeHeard();

    // Called by DrhWifi cmd 127 to report real GamePad RSSI.
    int8_t GetStationRssi(const uint8_t staMac[6]);

    // Parse Broadcom chanspec into (primary 5 GHz channel, bandwidth MHz).
    static void DecodeChanspec(uint32_t chanspec, uint8_t& outChannel, uint8_t& outBwMhz);

private:
    UsbAirBridge() = default;
    ~UsbAirBridge() { Stop(); }

    std::atomic<bool> active_{false};
    mutable std::mutex stateMutex_;
    std::unique_ptr<RadioDevice> radio_;
    std::unique_ptr<SoftAp> softAp_;
    std::string adapterName_;

    // Last synced DRH state for change detection
    bool hasLastCfg_ = false;
    bool lastUp_ = false;
    uint8_t lastBssid_[6] = {};
    std::string lastSsid_;
    uint32_t lastWsec_ = 0;
    uint32_t lastWpaAuth_ = 0;
    std::string lastKey_;
    uint32_t lastChanspec_ = 0;
    uint32_t lastMaxAssoc_ = 1;
    std::vector<std::vector<uint8_t>> lastVndrIes_;

    std::mutex rxMutex_;
    std::deque<UsbAirEvent> rxQueue_;

    // Dedicated high-priority TX thread so DRH's CPU thread never stalls on USB BulkWrite or CCMP encrypt
    std::mutex txMutex_;
    std::condition_variable txCv_;
    std::deque<std::vector<uint8_t>> txHiQueue_; // Strict-FIFO audio / control / DHCP (always sent before video)
    std::deque<std::vector<uint8_t>> txQueue_;   // Strict-FIFO video stream (UDP 50120)
    bool txStop_ = false;
    std::thread txThread_;
    uint64_t txQueueDrops_ = 0;

    // Crystal-locked hardware TSF estimator (calibrated from REG_TSFTR, interpolated via steady_clock)
    std::atomic<bool> tsfCalibrated_{false};
    std::atomic<int64_t> tsfOffsetUs_{0};
    std::atomic<uint64_t> lastEstTsfUs_{0};
    std::atomic<bool> guestTsfAnchored_{false};
    std::atomic<int64_t> guestTsfOffsetUs_{0};
};

} // namespace host::radio
