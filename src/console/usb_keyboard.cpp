#include "console/usb_keyboard.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace console {

namespace {

// Made-up identity (see usb_keyboard.h).
const char* const kStrings[] = { "", "Virtual Wii U", "USB Keyboard", "VWUK00000001" };

// Standard 63-byte USB HID 1.11 Boot Keyboard Report Descriptor (Appendix B.1).
constexpr uint8_t kBootKeyboardReportDesc[63] = {
    0x05, 0x01,       // Usage Page (Generic Desktop)
    0x09, 0x06,       // Usage (Keyboard)
    0xA1, 0x01,       // Collection (Application)
    0x05, 0x07,       //   Usage Page (Keyboard/Keypad)
    0x19, 0xE0,       //   Usage Minimum (Left Control)
    0x29, 0xE7,       //   Usage Maximum (Right GUI)
    0x15, 0x00,       //   Logical Minimum (0)
    0x25, 0x01,       //   Logical Maximum (1)
    0x75, 0x01,       //   Report Size (1)
    0x95, 0x08,       //   Report Count (8)
    0x81, 0x02,       //   Input (Data, Variable, Absolute) - Modifier byte
    0x95, 0x01,       //   Report Count (1)
    0x75, 0x08,       //   Report Size (8)
    0x81, 0x01,       //   Input (Constant) - Reserved byte
    0x95, 0x05,       //   Report Count (5)
    0x75, 0x01,       //   Report Size (1)
    0x05, 0x08,       //   Usage Page (LEDs)
    0x19, 0x01,       //   Usage Minimum (Num Lock)
    0x29, 0x05,       //   Usage Maximum (Kana)
    0x91, 0x02,       //   Output (Data, Variable, Absolute) - LED report
    0x95, 0x01,       //   Report Count (1)
    0x75, 0x03,       //   Report Size (3)
    0x91, 0x01,       //   Output (Constant) - LED padding
    0x95, 0x06,       //   Report Count (6)
    0x75, 0x08,       //   Report Size (8)
    0x15, 0x00,       //   Logical Minimum (0)
    0x25, 0x65,       //   Logical Maximum (101)
    0x05, 0x07,       //   Usage Page (Keyboard/Keypad)
    0x19, 0x00,       //   Usage Minimum (0)
    0x29, 0x65,       //   Usage Maximum (101)
    0x81, 0x00,       //   Input (Data, Array) - Key arrays (6 bytes)
    0xC0              // End Collection
};

} // namespace

// ---- UsbKeyboardHost ----

UsbKeyboardHost& TheUsbKeyboard() {
    static UsbKeyboardHost host;
    return host;
}

void UsbKeyboardHost::SetConnected(bool connected) {
    std::lock_guard<std::mutex> g(m_);
    if (connected_ == connected) return;
    connected_ = connected;
    modifiers_ = 0;
    keys_.fill(0);
    queue_.clear();
    change_++;
}

bool UsbKeyboardHost::Connected(uint32_t& change) {
    std::lock_guard<std::mutex> g(m_);
    change = change_;
    return connected_;
}

bool UsbKeyboardHost::IsConnected() {
    std::lock_guard<std::mutex> g(m_);
    return connected_;
}

void UsbKeyboardHost::PushCurrentLocked() {
    std::array<uint8_t, 8> rep{};
    rep[0] = modifiers_;
    rep[1] = 0;
    std::memcpy(&rep[2], keys_.data(), 6);
    if (queue_.size() >= 64) queue_.pop_front();
    queue_.push_back(rep);
}

void UsbKeyboardHost::SetKey(uint8_t hidUsage, bool down) {
    std::lock_guard<std::mutex> g(m_);
    if (!connected_) return;

    bool changed = false;
    if (hidUsage >= 0xE0u && hidUsage <= 0xE7u) {
        const uint8_t bit = uint8_t(1u << (hidUsage - 0xE0u));
        const uint8_t next = down ? uint8_t(modifiers_ | bit) : uint8_t(modifiers_ & ~bit);
        if (next != modifiers_) {
            modifiers_ = next;
            changed = true;
        }
    } else if (hidUsage >= 0x04u && hidUsage <= 0xE7u) {
        if (down) {
            if (std::find(keys_.begin(), keys_.end(), hidUsage) == keys_.end()) {
                for (uint8_t& slot : keys_) {
                    if (slot == 0) {
                        slot = hidUsage;
                        changed = true;
                        break;
                    }
                }
            }
        } else {
            for (size_t i = 0; i < keys_.size(); i++) {
                if (keys_[i] == hidUsage) {
                    // Compact active keys to front of the 6-key array.
                    for (size_t j = i; j + 1 < keys_.size(); j++) keys_[j] = keys_[j + 1];
                    keys_.back() = 0;
                    changed = true;
                    break;
                }
            }
        }
    }
    if (changed) PushCurrentLocked();
}

void UsbKeyboardHost::ReleaseAll() {
    std::lock_guard<std::mutex> g(m_);
    const bool anyHeld = modifiers_ != 0 || std::any_of(keys_.begin(), keys_.end(), [](uint8_t k) { return k != 0; });
    modifiers_ = 0;
    keys_.fill(0);
    if (connected_ && anyHeld) PushCurrentLocked();
}

bool UsbKeyboardHost::PopReport(uint8_t out[8]) {
    std::lock_guard<std::mutex> g(m_);
    if (queue_.empty()) return false;
    std::memcpy(out, queue_.front().data(), 8);
    queue_.pop_front();
    return true;
}

void UsbKeyboardHost::CurrentReport(uint8_t out[8]) {
    std::lock_guard<std::mutex> g(m_);
    out[0] = modifiers_;
    out[1] = 0;
    std::memcpy(&out[2], keys_.data(), 6);
}

void UsbKeyboardHost::ClearQueue() {
    std::lock_guard<std::mutex> g(m_);
    queue_.clear();
}

// ---- UsbKeyboard ----

UsbKeyboard::UsbKeyboard(UsbKeyboardHost& host) : host_(host) {
    device_ = {
        18, 1, 0x10, 0x01,          // USB 1.10
        0, 0, 0, 64,                // class in the interface; 64-byte control packets
        0x09, 0x12, 0x02, 0x00,     // vendor 0x1209, product 0x0002: made up
        0x00, 0x01,                 // device release 1.00
        1, 2, 3,                    // manufacturer, product, serial number strings
        1,                          // one configuration
    };
    hidDesc_ = {
        9, 0x21,                    // HID descriptor
        0x11, 0x01,                 // HID 1.11
        0x21,                       // bCountryCode: US
        1,                          // bNumDescriptors
        0x22,                       // Report descriptor
        uint8_t(sizeof kBootKeyboardReportDesc), 0x00,
    };
    config_ = {
        9, 2, 34, 0, 1, 1, 0, 0xA0, 50,       // 1 interface, bus powered + remote wakeup, 100 mA
        9, 4, 0, 0, 1, 0x03, 0x01, 0x01, 0,   // HID class, Boot subclass, Keyboard protocol, 1 endpoint
        9, 0x21, 0x11, 0x01, 0x21, 1, 0x22, uint8_t(sizeof kBootKeyboardReportDesc), 0x00,
        7, 5, 0x81, 0x03, 8, 0, 10,           // Interrupt IN EP 1, 8-byte packets, 10 ms interval
    };
    reportDesc_.assign(kBootKeyboardReportDesc, kBootKeyboardReportDesc + sizeof kBootKeyboardReportDesc);
}

std::vector<uint8_t> UsbKeyboard::StringDescriptor(uint8_t index) const {
    if (index == 0 || index >= sizeof kStrings / sizeof kStrings[0]) return {};
    const char* s = kStrings[index];
    std::vector<uint8_t> d = { uint8_t(2 + 2 * std::strlen(s)), 3 };
    for (; *s; s++) { d.push_back(uint8_t(*s)); d.push_back(0); }
    return d;
}

void UsbKeyboard::OnBusReset() {
    protocol_ = 1;
    idleRate_ = 0;
    leds_ = 0;
    idleFrames_ = 0;
    idleDue_ = false;
    host_.ClearQueue();
}

void UsbKeyboard::OnConfigured(uint8_t config) {
    (void)config;
    idleFrames_ = 0;
    idleDue_ = false;
}

void UsbKeyboard::Frame() {
    if (idleRate_ == 0) return;
    if (++idleFrames_ >= uint32_t(idleRate_) * 4u) {
        idleFrames_ = 0;
        idleDue_ = true;
    }
}

int UsbKeyboard::ClassRequest(const uint8_t setup[8], std::vector<uint8_t>& data) {
    const uint8_t type = setup[0], req = setup[1];
    const uint16_t value = uint16_t(setup[2] | (setup[3] << 8));

    // Standard GET_DESCRIPTOR directed to Interface (0x81): HID (0x21) or Report (0x22)
    if (type == 0x81u && req == 0x06u) {
        const uint8_t kind = uint8_t(value >> 8);
        if (kind == 0x21u) { data = hidDesc_; return int(data.size()); }
        if (kind == 0x22u) { data = reportDesc_; return int(data.size()); }
        return kStall;
    }

    // HID class IN requests (0xA1)
    if (type == 0xA1u) {
        if (req == 0x01u) { // GET_REPORT
            data.resize(8);
            host_.CurrentReport(data.data());
            return 8;
        }
        if (req == 0x02u) { data.assign({ idleRate_ }); return 1; } // GET_IDLE
        if (req == 0x03u) { data.assign({ protocol_ }); return 1; } // GET_PROTOCOL
        return kStall;
    }

    // HID class OUT requests (0x21)
    if (type == 0x21u) {
        if (req == 0x09u) { // SET_REPORT (LEDs)
            if (!data.empty()) leds_ = data[0];
            return 0;
        }
        if (req == 0x0Au) { // SET_IDLE
            idleRate_ = setup[3];
            idleFrames_ = 0;
            idleDue_ = false;
            return 0;
        }
        if (req == 0x0Bu) { // SET_PROTOCOL
            protocol_ = setup[2];
            return 0;
        }
        return kStall;
    }

    return kStall;
}

int UsbKeyboard::In(int ep, uint8_t* buf, int maxLen) {
    if (ep != 0x81 || maxLen < 8) return kStall;
    uint8_t rep[8]{};
    if (host_.PopReport(rep)) {
        idleFrames_ = 0;
        idleDue_ = false;
        if (trace) std::printf("[USBKBD] IN 8B: %02x %02x %02x %02x %02x %02x %02x %02x\n",
                               rep[0], rep[1], rep[2], rep[3], rep[4], rep[5], rep[6], rep[7]);
        std::memcpy(buf, rep, 8);
        return 8;
    }
    if (idleDue_) {
        idleDue_ = false;
        host_.CurrentReport(rep);
        std::memcpy(buf, rep, 8);
        return 8;
    }
    return kNak;
}

} // namespace console
