#pragma once
// USB host transport for userspace USB Wi-Fi radio drivers (libusb): talks directly to a vendor-specific
// USB adapter, with the operating system's own driver detached while it is open.
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace host::radio {

enum class UsbSpeed : uint8_t {
    Unknown = 0,
    Low     = 1,
    Full    = 2,
    High    = 3,   // 480 Mbps (USB 2.0)
    Super   = 4,   // 5+ Gbps  (USB 3.0+)
};

struct UsbDeviceInfo {
    uint16_t vid = 0;
    uint16_t pid = 0;
    uint32_t locationId = 0;
    UsbSpeed speed = UsbSpeed::Unknown;
    std::string product;
    std::string vendor;
};

struct UsbPipeInfo {
    uint8_t pipeRef = 0;     // 1-based pipe index (endpoints in descriptor order)
    uint8_t epAddr = 0;      // USB endpoint address (bit 7 = IN)
    bool isIn = false;
    uint8_t xferType = 0;    // 0=Ctrl, 1=Isoc, 2=Bulk, 3=Intr
    uint16_t maxPacket = 0;
    uint8_t interval = 0;
};

// Enumerates all currently attached USB devices.
std::vector<UsbDeviceInfo> EnumerateUsbDevices();

class UsbTransport {
public:
    UsbTransport();
    ~UsbTransport();
    UsbTransport(const UsbTransport&) = delete;
    UsbTransport& operator=(const UsbTransport&) = delete;

    bool Open(uint16_t vid, uint16_t pid, uint32_t locationId, std::string& error);
    void Close();
    bool IsOpen() const;

    UsbSpeed Speed() const;
    const std::vector<UsbPipeInfo>& Pipes() const;
    // Returns pipeRef (1..N) matching endpoint direction and optional endpoint number (0 = any matching).
    uint8_t FindBulkPipe(bool isIn, uint8_t epNum = 0) const;

    // Synchronous vendor/standard control transfers on EP0 (thread-safe).
    bool ControlRead(uint8_t reqType, uint8_t req, uint16_t value, uint16_t index,
                     void* out, uint16_t len, uint32_t timeoutMs = 250);
    bool ControlWrite(uint8_t reqType, uint8_t req, uint16_t value, uint16_t index,
                      const void* in, uint16_t len, uint32_t timeoutMs = 250);

    // Synchronous timed bulk transfers. Returns bytes transferred (>= 0), 0 on timeout, < 0 on hard error/disconnect.
    int BulkRead(uint8_t pipeRef, void* buf, uint32_t len, uint32_t timeoutMs = 100);
    int BulkWrite(uint8_t pipeRef, const void* buf, uint32_t len, uint32_t timeoutMs = 100);
    bool ClearPipeStall(uint8_t pipeRef);
    void AbortPipe(uint8_t pipeRef);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace host::radio
