#pragma once
// A generic USB 1.1 full-speed HID Boot Keyboard on one of the console's external USB ports (OHCI).
//
// STAND-IN (PHILOSOPHY.md rule 6): no particular keyboard's firmware is run; this answers the standard
// USB HID 1.11 boot-keyboard descriptors, class requests (GET/SET_REPORT, GET/SET_IDLE, GET/SET_PROTOCOL),
// and 8-byte interrupt IN reports ([modifiers, 0, key0..key5]) from host key events. Made-up identity
// (VID 0x1209, PID 0x0002).
#include "console/usb_device.h"
#include <array>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

namespace console {

// Thread-safe bridge between the host window (or control pipe) and the emulated USB keyboard on Latte.
struct UsbKeyboardHost {
    void SetConnected(bool connected);
    bool Connected(uint32_t& change);
    bool IsConnected();

    // Update a single USB HID Keyboard/Keypad usage ID (0x04..0x65 or modifier 0xE0..0xE7).
    // SDL2 scancodes match USB HID Usage Page 0x07 directly.
    void SetKey(uint8_t hidUsage, bool down);
    // Clear all held keys and modifiers (e.g. on focus loss or disconnect) and enqueue a release report.
    void ReleaseAll();

    // Consumed by UsbKeyboard on the console thread.
    bool PopReport(uint8_t out[8]);
    void CurrentReport(uint8_t out[8]);
    void ClearQueue();

private:
    void PushCurrentLocked();

    std::mutex m_;
    bool connected_ = false;
    uint32_t change_ = 1;
    uint8_t modifiers_ = 0;
    std::array<uint8_t, 6> keys_{};
    std::deque<std::array<uint8_t, 8>> queue_;
};

UsbKeyboardHost& TheUsbKeyboard();

class UsbKeyboard final : public UsbDevice {
public:
    explicit UsbKeyboard(UsbKeyboardHost& host = TheUsbKeyboard());

    const char* Name() const override { return "USB Keyboard"; }
    bool HighSpeed() const override { return false; }

    const std::vector<uint8_t>& DeviceDescriptor() const override { return device_; }
    const std::vector<uint8_t>& ConfigDescriptor() const override { return config_; }
    std::vector<uint8_t> StringDescriptor(uint8_t index) const override;
    int ClassRequest(const uint8_t setup[8], std::vector<uint8_t>& data) override;
    int In(int ep, uint8_t* buf, int maxLen) override;
    void OnBusReset() override;
    void OnConfigured(uint8_t config) override;
    void Frame() override;

    uint8_t Leds() const { return leds_; }
    uint8_t Protocol() const { return protocol_; }
    uint8_t IdleRate() const { return idleRate_; }

private:
    UsbKeyboardHost& host_;
    std::vector<uint8_t> device_;
    std::vector<uint8_t> config_;
    std::vector<uint8_t> hidDesc_;
    std::vector<uint8_t> reportDesc_;
    uint8_t protocol_ = 1;  // 0 = Boot Protocol, 1 = Report Protocol (same 8-byte layout)
    uint8_t idleRate_ = 0;  // 0 = indefinite (report only on change); else units of 4 ms
    uint8_t leds_ = 0;      // Num/Caps/Scroll Lock bits set by host via SET_REPORT
    uint32_t idleFrames_ = 0;
    bool idleDue_ = false;
};

} // namespace console
