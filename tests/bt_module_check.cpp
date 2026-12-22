// c++ -std=c++20 -Isrc tests/bt_module_check.cpp src/console/bluetooth.cpp -o build/bt_module_check
#include "console/bluetooth.h"
#include <array>
#include <cstdio>

int main() {
    console::BtModule bt;
    auto check = [&](uint8_t lo, uint8_t hi, const std::vector<uint8_t>& expected) {
        const uint8_t setup[] = {0x20, 0, 0, 0, 0, 0, 3, 0};
        const uint8_t command[] = {lo, hi, 0};
        std::array<uint8_t, 16> event{};
        if (bt.Setup(setup) != 8 || bt.ControlOut(command, 3) != 3 ||
            bt.ControlIn(event.data(), 0) != 0) return false;
        const int n = bt.In(0x81, event.data(), event.size());
        if (n != int(expected.size()) || std::memcmp(event.data(), expected.data(), expected.size())) {
            std::fprintf(stderr, "HCI %02x%02x returned an unexpected event (%d bytes)\n", hi, lo, n);
            return false;
        }
        return bt.In(0x81, event.data(), event.size()) == console::UsbDevice::kNak;
    };
    for (int i = 0; i < 2; ++i) {
        bt.BusReset();
        if (!check(0x03, 0x0c, {0x0e, 4, 1, 3, 0x0c, 0}) ||
            !check(0x79, 0xfc, {0x0e, 10, 1, 0x79, 0xfc, 0, 0x3f, 0, 0, 0, 0, 0})) return 1;
    }
}
