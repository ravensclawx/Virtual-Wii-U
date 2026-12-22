#pragma once
// USB Bluetooth Passthrough: exposes a real host USB Bluetooth HCI adapter (Class 0xE0/0x01/0x01)
// directly to Starbuck's OHCI-0:1 controller as the console's internal Bluetooth module (057e:0305).
//
// Sits at the OHCI USB hardware boundary (PHILOSOPHY.md Rule 1). IOSU's unmodified Broadcom/WUD
// Bluetooth stack talks directly to the real USB Bluetooth dongle over libusb:
//   - Standard HCI commands, events, and ACL data pass directly between OHCI and the real dongle.
//   - Console SYNC button presses inject the Broadcom vendor events (FF 01 08 / FF 01 09) that
//     the physical Wii U front-panel button wires into the internal module.
//   - Stored link keys (0x0C0D / 0x0C11 / 0x0C12) are persisted locally in bt_passthrough_memory.bin
//     because modern BT 4.x/5.x USB dongles generally omit on-chip NVRAM link-key storage.
//   - Broadcom Wii-U-specific vendor commands (0xFCxx, notably 0xFC79) are answered locally so
//     non-Broadcom USB dongles pass IOSU's startup probe without patching guest code.
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "console/usb_device.h"

namespace console {

struct BtUsbAdapterInfo {
    uint16_t vid = 0;
    uint16_t pid = 0;
    uint32_t locationId = 0;
    std::string displayName;
};

class BtPassthrough : public UsbDevice {
public:
    BtPassthrough();
    ~BtPassthrough() override;
    BtPassthrough(const BtPassthrough&) = delete;
    BtPassthrough& operator=(const BtPassthrough&) = delete;

    // Enumerates USB Bluetooth HCI devices (Class 0xE0/0x01/0x01) currently openable via libusb.
    static std::vector<BtUsbAdapterInfo> ListAdapters();

    // Opens the specified USB Bluetooth adapter (vid==0 && pid==0 picks the first openable one).
    bool Open(uint16_t vid, uint16_t pid, const std::string& memoryFile, std::string& error);
    void Close();
    bool IsOpen() const;

    // UsbDevice interface
    const char* Name() const override { return "BT-USB"; }
    bool HighSpeed() const override { return false; }
    const std::vector<uint8_t>& DeviceDescriptor() const override { return device_; }
    const std::vector<uint8_t>& ConfigDescriptor() const override { return config_; }
    int ClassRequest(const uint8_t setup[8], std::vector<uint8_t>& data) override;
    int In(int ep, uint8_t* buf, int maxLen) override;
    int Out(int ep, const uint8_t* buf, int len) override;
    void OnBusReset() override;

    void Millisecond();
    void PressSync();
    void HoldSync();

private:
    struct Impl;
    struct StoredKey {
        std::array<uint8_t, 6> address;
        std::array<uint8_t, 16> key;
    };

    std::vector<uint8_t> device_, config_;
    std::unique_ptr<Impl> impl_;
    std::mutex queueMutex_;
    std::deque<std::vector<uint8_t>> events_;
    std::deque<std::vector<uint8_t>> aclIn_;
    std::vector<StoredKey> stored_;
    std::string memoryFile_;
    uint32_t traceN_ = 0;

    void LoadMemory(const std::string& file);
    void SaveMemory() const;
    void PushEvent(std::vector<uint8_t> evt);
    void PushAclIn(std::vector<uint8_t> pkt);
    void Complete(uint16_t opcode, const std::vector<uint8_t>& ret);
    bool HandleLocalCommand(const uint8_t* p, int len);
};

} // namespace console
