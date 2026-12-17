#pragma once
// USB 2.0 host controller (EHCI) as found three times in the Latte chip.
// Registers, root-hub ports, and the asynchronous (control/bulk) and periodic (interrupt) schedules:
// the guest's own USB stack builds queue heads and transfer descriptors in memory and this walks them.
#include <cstdint>
#include <functional>
#include "console/usb_device.h"

namespace console {

class Ehci {
public:
    static constexpr int kPorts = 4;
    // Guest physical memory.
    std::function<uint8_t*(uint32_t addr, uint32_t len)> mem;
    const char* name = "EHCI";
    bool trace = false;

    uint32_t Read32(uint32_t off);
    void Write32(uint32_t off, uint32_t val);
    // Advances time by `cycles` timer ticks (1.8984375 MHz). Returns the interrupt line level.
    bool Tick(uint32_t cycles);
    void Attach(int port, UsbDevice* dev);   // nullptr detaches

private:
    uint32_t cmd_ = 0x00080000, sts_ = 0x1000, intr_ = 0, frindex_ = 0, periodicBase_ = 0, asyncAddr_ = 0, configFlag_ = 0;
    uint32_t portsc_[kPorts] = {};
    UsbDevice* dev_[kPorts] = {};
    uint32_t misc_[64] = {};        // registers that are only stored (vendor area etc.)
    uint32_t tickAccum_ = 0, frameAccum_ = 0;
    uint32_t idle_[kPorts] = {};    // timer ticks for which the port's device has seen no start-of-frame packets
    bool suspended_[kPorts] = {};
    void BusActivity(uint32_t cycles);
    bool littleEndian_ = true, endianKnown_ = false;

    uint32_t Rd(uint32_t addr);
    void Wr(uint32_t addr, uint32_t v);
    UsbDevice* Find(uint32_t address);
    void ProcessQh(uint32_t qh);
    void RunAsync();
    void RunPeriodic();
    void ProcessItd(uint32_t itd);
    uint32_t isoTraceN_ = 0;
    uint32_t periodicLast_ = 0, periodicTraceN_ = 0;
    bool CopyBuf(const uint32_t bufs[5], uint32_t pos, uint8_t* data, uint32_t n, bool toGuest);
    void DetectEndian();
};

} // namespace console
