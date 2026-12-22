#include "console/usb_keyboard.h"
#include <cstring>

int main() {
    using namespace console;

    UsbKeyboardHost host;
    UsbKeyboard kbd(host);

    if (kbd.HighSpeed()) return 1;

    // 1. Standard descriptors
    auto& dev = kbd.DeviceDescriptor();
    auto& cfg = kbd.ConfigDescriptor();
    if (dev.size() != 18 || dev[1] != 1) return 2;
    if (cfg.size() != 34 || cfg[1] != 2 || cfg[14] != 0x03 || cfg[15] != 0x01 || cfg[16] != 0x01) return 3;
    if (kbd.StringDescriptor(1).empty() || kbd.StringDescriptor(2).empty() || kbd.StringDescriptor(3).empty()) return 4;

    // 2. Interface GET_DESCRIPTOR for HID (0x21) and Report (0x22)
    std::vector<uint8_t> data;
    uint8_t getHid[8] = { 0x81, 0x06, 0x00, 0x21, 0x00, 0x00, 9, 0 };
    if (kbd.ClassRequest(getHid, data) != 9 || data[1] != 0x21) return 5;
    uint8_t getRep[8] = { 0x81, 0x06, 0x00, 0x22, 0x00, 0x00, 63, 0 };
    if (kbd.ClassRequest(getRep, data) != 63 || data[0] != 0x05 || data[62] != 0xC0) return 6;

    // 3. Class requests: SET_PROTOCOL, GET_PROTOCOL, SET_IDLE, GET_IDLE, SET_REPORT (LEDs)
    uint8_t setProto[8] = { 0x21, 0x0B, 0x00, 0x00, 0, 0, 0, 0 }; // Boot protocol = 0
    if (kbd.ClassRequest(setProto, data) != 0 || kbd.Protocol() != 0) return 7;
    uint8_t getProto[8] = { 0xA1, 0x03, 0, 0, 0, 0, 1, 0 };
    if (kbd.ClassRequest(getProto, data) != 1 || data[0] != 0) return 8;

    uint8_t setIdle[8] = { 0x21, 0x0A, 0x00, 0x02, 0, 0, 0, 0 }; // 8 ms idle rate
    if (kbd.ClassRequest(setIdle, data) != 0 || kbd.IdleRate() != 2) return 9;
    uint8_t getIdle[8] = { 0xA1, 0x02, 0, 0, 0, 0, 1, 0 };
    if (kbd.ClassRequest(getIdle, data) != 1 || data[0] != 2) return 10;

    uint8_t setLeds[8] = { 0x21, 0x09, 0x00, 0x02, 0, 0, 1, 0 };
    data = { 0x02 }; // Caps Lock LED
    if (kbd.ClassRequest(setLeds, data) != 0 || kbd.Leds() != 0x02) return 11;

    // 4. Key transitions, modifiers, 6-key rollover, ReleaseAll, and NAK when idle
    host.SetConnected(true);
    uint8_t rep[8]{};
    if (kbd.In(0x81, rep, 8) != UsbDevice::kNak) return 12;

    host.SetKey(0xE1, true); // Left Shift
    host.SetKey(0x04, true); // 'a'
    host.SetKey(0x04, false);
    host.SetKey(0xE1, false);

    if (kbd.In(0x81, rep, 8) != 8 || rep[0] != 0x02 || rep[2] != 0x00) return 13;
    if (kbd.In(0x81, rep, 8) != 8 || rep[0] != 0x02 || rep[2] != 0x04) return 14;
    if (kbd.In(0x81, rep, 8) != 8 || rep[0] != 0x02 || rep[2] != 0x00) return 15;
    if (kbd.In(0x81, rep, 8) != 8 || rep[0] != 0x00 || rep[2] != 0x00) return 16;
    if (kbd.In(0x81, rep, 8) != UsbDevice::kNak) return 17;

    // 5. ReleaseAll clears held keys and queues an all-zero release report
    host.SetKey(0x05, true);
    host.ReleaseAll();
    if (kbd.In(0x81, rep, 8) != 8 || rep[2] != 0x05) return 18;
    if (kbd.In(0x81, rep, 8) != 8 || rep[2] != 0x00) return 19;

    // 6. Idle timer (2 * 4 = 8 frames) emits current report once
    for (int i = 0; i < 7; i++) kbd.Frame();
    if (kbd.In(0x81, rep, 8) != UsbDevice::kNak) return 20;
    kbd.Frame();
    if (kbd.In(0x81, rep, 8) != 8 || rep[0] != 0 || rep[2] != 0) return 21;

    return 0;
}
