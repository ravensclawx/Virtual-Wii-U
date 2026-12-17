#pragma once
// The chip family's SPI controller, the same in the DRH and in the GamePad's system chip (at 0xF0004400 in
// both; the DRH firmware's routines for it are at 0x2349c and 0x234de). Offsets are from the block's base:
//   0x04 control: bit 9 set lets go of the chip, clear takes it (0x307 is the firmware's last write of every
//        exchange); bit 6 forgets the bytes still to be received; bit 1 must be set for 0x20 to clock bytes in
//   0x08 status, write 1 to clear: bit 7 a byte was sent, bit 6 bytes were asked for
//   0x0C the state of the two queues: bits 0-4 the free places for bytes to send (the firmware waits for
//        16 = all sent), bits 8-12 the received bytes waiting
//   0x10 the data: a write sends a byte, a read takes a received one
//   0x18 interrupt enable for the status bits 6 and 7 (the block's line is 6)
//   0x20 writing a count clocks that many bytes in
// With DMA (soc/dma.h) the data goes between memory and the chip directly, past the queues.
//
// ASSUMPTION: bytes take no time; a byte is clocked in from the chip when it is read from 0x10.
// Every other register of the block is only kept.
#include "soc/dma.h"
#include "soc/interrupt_controller.h"
#include "soc/spi_device.h"
#include <cstdint>

namespace soc {

class Spi : public DmaDevice {
public:
    static constexpr uint32_t kSize = 0x28u;

    // `bus`: the chip on the bus, or whatever stands for several (the device says which one is meant).
    Spi(SpiDevice& bus, InterruptController& irq, int line) : dev_(bus), irq_(irq), line_(line) { Reset(); }
    void Reset();

    // `offset` is word-aligned, `value` the whole word.
    uint32_t Read(uint32_t offset);
    void Write(uint32_t offset, uint32_t value);
    bool Kept(uint32_t offset, uint32_t& word) const;             // see InterruptController::Kept
    static bool Plain(uint32_t offset, bool write, uint32_t value);

    void FromMemory(const uint8_t* data, uint32_t length) override;
    uint32_t ToMemory(uint8_t* data, uint32_t length) override;

private:
    void UpdateInterrupt() { if (status_ & kept_[0x18 / 4] & 0xC0u) irq_.Raise(line_); }

    SpiDevice& dev_;
    InterruptController& irq_;
    const int line_;
    bool selected_ = false;
    uint32_t status_ = 0, toReceive_ = 0;
    uint32_t kept_[kSize / 4];
};

} // namespace soc
