#pragma once
// The chip family's DMA block, the same in the DRH and in the GamePad's system chip (at 0xF0004000 in both).
// Offsets are from the block's base.
//
// Four channels between memory and a device, channel n at 0x40+0x20n (DRH firmware: code at 0xe30, 0x16f0,
// 0x1730): +0 start (bit 0, reads 0), +4 control (bit 0: memory to device; bits 1-3: which device), +0x10
// length-1 (reads all ones when finished; the firmwares take its low 20 bits), +0x14 memory address. Channel n
// raises interrupt line 8+n when it has finished. The devices seen: 2 the SPI controller (both chips), 4-6 the
// GamePad's serial ports.
//
// Three memory copy units at 0x100, 0x140 and 0x180 (lines 13, 14 and 12): see dma.cpp.
//
// ASSUMPTION: a transfer and a copy take no time, unless the device says how long it takes to send the bytes
// (the GamePad's serial ports). The block's registers are kept as written.
//
// A device may have fewer bytes than a channel asks of it (a serial port with nothing arriving): the channel
// then waits, its count showing what is still to come, and takes the rest as the device gets it. Writing bit 1
// to a channel's start register stops it: the count stays where it was and the channel's interrupt is raised.
// (From the GamePad's infrared driver, 0xc6a6-0xc750 in its firmware: when a transfer has not ended in time it
// writes 2 there, waits for the channel's interrupt and takes length - (count + 1) as the bytes moved.
// ASSUMPTION: that a stopped channel interrupts like a finished one; nothing else is known of the bit.)
#include "soc/interrupt_controller.h"
#include "soc/memory.h"
#include <cstdint>

namespace soc {

// The device a DMA channel moves data to and from.
struct DmaDevice {
    virtual ~DmaDevice() = default;
    virtual void FromMemory(const uint8_t* data, uint32_t length) = 0;   // memory to device
    // Device to memory: up to `length` bytes; returns how many the device had. For the rest it is asked again.
    virtual uint32_t ToMemory(uint8_t* data, uint32_t length) = 0;
    // The clock periods the device needs to send `length` bytes given to it; 0: taken as none.
    virtual uint64_t Takes(uint32_t length) const { return 0; }
};

class Dma {
public:
    static constexpr uint32_t kSize = 0x1C0u;
    static constexpr int kChannels = 4, kDevices = 8;

    // `clock`: the chip's clock, in periods since reset. `tag`: the chip's name, for messages.
    Dma(const uint64_t& clock, Memory& memory, InterruptController& irq, const char* tag) : now_(clock), mem_(memory), irq_(irq), tag_(tag) { Reset(); }
    void Reset();
    // The device with number `device` in a channel's control register.
    void Attach(int device, DmaDevice& d) { dev_[device] = &d; }

    static bool Owns(uint32_t offset) { return offset < kSize; }
    // `offset` is word-aligned, `value` the whole word.
    uint32_t Read(uint32_t offset) { return kept_[offset / 4]; }
    void Write(uint32_t offset, uint32_t value);
    bool Kept(uint32_t offset, uint32_t& word) const { word = kept_[offset / 4]; return true; }   // see InterruptController::Kept
    // Every access but a write that starts a transfer does no more than keep the value or give it back.
    static bool Plain(uint32_t offset, bool write, uint32_t value) { return !(write && ((IsChannelStart(offset) && (value & 3u)) || (IsCopyStart(offset) && (value & 1u)))); }

    // Ends the transfers whose device has sent its bytes by now, and asks the devices that channels wait for.
    void Advance() { if (now_ >= nextDue_) Finish(); if (waiting_) Receive(); }
    uint64_t NextEvent() const { return nextDue_; }

private:
    static bool IsChannelStart(uint32_t o) { return o - 0x40u < 0x20u * kChannels && !(o & 0x1Fu); }
    static bool IsCopyStart(uint32_t o) { return o == 0x100u || o == 0x140u || o == 0x180u; }
    void Done(int channel);
    void Finish();
    void Receive();
    void Copy(uint32_t unit);

    const uint64_t& now_;
    Memory& mem_;
    InterruptController& irq_;
    const char* tag_;
    DmaDevice* dev_[kDevices] = {};
    uint64_t due_[kChannels] = {}, nextDue_ = ~0ull;     // when a channel's device will have sent its bytes (0: no transfer)
    uint32_t waiting_ = 0;                               // channels (a bit each) that wait for their device's bytes
    uint64_t sendStart_[kChannels] = {};                 // when a channel's device began to send
    uint32_t sendLength_[kChannels] = {};
    uint32_t kept_[kSize / 4];
};

} // namespace soc
