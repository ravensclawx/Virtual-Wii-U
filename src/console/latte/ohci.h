#pragma once
// USB 1.1 host controller (OHCI), four of them in the Latte chip: the full-speed companions of the
// EHCI controllers. Registers, the root hub, and the control, bulk and interrupt lists: the guest's own
// USB stack builds endpoint and transfer descriptors in memory and this walks them once per frame.
#include <cstdint>
#include <functional>
#include "console/usb_device.h"

namespace console {

class Ohci {
public:
    void HardwareReset();
    static constexpr int kPorts = 2;
    // Guest physical memory.
    std::function<uint8_t*(uint32_t addr, uint32_t len)> mem;
    const char* name = "OHCI";
    bool trace = false;

    uint32_t Read32(uint32_t off);
    void Write32(uint32_t off, uint32_t val);
    // Advances time by `cycles` timer ticks (1.8984375 MHz). Returns the interrupt line level.
    bool Tick(uint32_t cycles);
    void Attach(int port, UsbDevice* dev);   // nullptr detaches

private:
    uint32_t control_ = 0, cmdStatus_ = 0, intStatus_ = 0, intEnable_ = 0, hcca_ = 0;
    uint32_t periodCur_ = 0, controlHead_ = 0, controlCur_ = 0, bulkHead_ = 0, bulkCur_ = 0, doneHead_ = 0;
    uint32_t fmInterval_ = 0x2EDF, fmNumber_ = 0, periodicStart_ = 0, lsThreshold_ = 0x628;
    // HcRhDescriptorA.POTPGT is in 2 ms units. Model a 4 ms power rise.
    // A zero delay leaves IOSU waiting on an unarmed port timer.
    static constexpr uint32_t kPowerGoodUnits = 2;
    uint32_t rhA_ = kPowerGoodUnits << 24, rhB_ = 0, rhStatus_ = 0;
    uint32_t port_[kPorts] = {};
    UsbDevice* dev_[kPorts] = {};
    uint32_t tickAccum_ = 0, doneCounter_ = 7, traceN_ = 0;
    bool littleEndian_ = true, endianKnown_ = false;

    uint32_t Rd(uint32_t addr);
    void Wr(uint32_t addr, uint32_t v);
    void Wr16(uint32_t addr, uint16_t v);
    void Reset();
    void DetectEndian();
    UsbDevice* Find(uint32_t address);
    void RunList(uint32_t ed, int limit);
    bool ServiceEd(uint32_t ed);
    bool CopyBuf(uint32_t cbp, uint32_t be, uint32_t pos, uint8_t* data, uint32_t n, bool toGuest);
    void FrameEnd();
};

} // namespace console
