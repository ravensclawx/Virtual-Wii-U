#pragma once
// Pluggable userspace 802.11 SoftMAC USB Wi-Fi radio abstraction & driver registry.
// New USB Wi-Fi chipsets (RTL8822BU, RTL8821CU, MT7610U, etc.) plug in by implementing
// RadioDevice and registering a RadioDriverFactory in RegisterBuiltinRadioDrivers().
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace host::radio {

struct RadioAdapterInfo {
    std::string driverName;   // e.g. "rtw8822bu"
    std::string displayName;  // e.g. "Netgear A6150 (RTL8822BU)"
    uint16_t vid = 0;
    uint16_t pid = 0;
    uint32_t locationId = 0;
    bool supports5GHz = true;
};

enum class RadioTxQueue : uint8_t {
    Mgmt   = 0,  // Management frames (Beacon, Probe Resp, Auth, Assoc, Deauth)
    Vo     = 1,  // Voice (highest priority, e.g. GamePad audio/control)
    Vi     = 2,  // Video (GamePad H.264 stream)
    Be     = 3,  // Best Effort (EAPOL, DHCP, ARP, general data)
    Bk     = 4,  // Background
    Beacon = 5,  // Hardware beacon queue
};

struct RadioRxMeta {
    int8_t rssi = -50;
    uint32_t tsfl = 0;   // Low 32 bits of hardware 802.11 TSF (microseconds) at RX
    uint8_t rate = 0;
    bool crcErr = false;
};

class RadioDevice {
public:
    using RxCallback = std::function<void(const uint8_t* dot11, size_t len, const RadioRxMeta& meta)>;

    virtual ~RadioDevice() = default;

    virtual RadioAdapterInfo Info() const = 0;
    virtual bool Open(const std::string& firmwareDir, std::string& error) = 0;
    virtual void Close() = 0;
    virtual bool IsOpen() const = 0;

    virtual void GetMacAddress(uint8_t out[6]) const = 0;
    virtual bool SetBssid(const uint8_t bssid[6], const uint8_t ownMac[6], bool apMode) = 0;
    virtual bool SetChannel(uint8_t channel, uint8_t bwMhz) = 0; // 5 GHz (e.g. ch=36, bw=20 or 40)
    virtual uint64_t ReadTsfUs() = 0;                            // Live hardware 64-bit TSF (us)

    // Transmit a complete 802.11 MAC frame (excluding FCS; hardware appends FCS).
    virtual bool TxFrame(const uint8_t* dot11, size_t len, RadioTxQueue queue,
                         bool noAck = false, bool highRate = false) = 0;

    // Optional hardware beacon offload (if supported, hardware updates beacon TSF automatically).
    virtual bool UploadBeaconTemplate(const uint8_t* dot11Beacon, size_t len) {
        (void)dot11Beacon; (void)len; return false;
    }

    virtual void SetRxCallback(RxCallback cb) = 0;
};

struct RadioDriverFactory {
    std::string name;
    // Returns true if this driver supports (vid, pid) and populates a user-friendly name.
    std::function<bool(uint16_t vid, uint16_t pid, std::string& friendlyName)> match;
    std::function<std::unique_ptr<RadioDevice>(const RadioAdapterInfo& info)> create;
};

// Driver registry API
void RegisterRadioDriver(RadioDriverFactory factory);
std::vector<RadioAdapterInfo> ProbeConnectedRadios();
std::unique_ptr<RadioDevice> OpenRadio(const RadioAdapterInfo& info, const std::string& firmwareDir, std::string& error);
std::unique_ptr<RadioDevice> OpenFirstRadio(const std::string& firmwareDir, std::string& error);

// Built-in driver registration (implemented per driver file)
void RegisterRtw8822buDriver();

} // namespace host::radio
