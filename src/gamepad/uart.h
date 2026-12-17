#pragma once
// UARTs (0xF0004C00 + n*0x40, n = 0..2), as used by the boot ROM's UART loader (ROM 0x3c4: UART1,
// polls status bit 0, reads the RX register) and by UART-boot payloads such as wuptool / wupbootdump
// (register names from their regs.h):
//   +0x00 RX   +0x04 TX   +0x08 IRQ enable   +0x0C IRQ status (2 = TX ready)
//   +0x1C status: bit 0 = RX data available, bits 5/6 = TX ready
// TX can also be fed by the SPI DMA engine (peripheral 4..6 = UART0..2, see soc.cpp).
//
// The infrared port is port 2 (0xF0004C80, interrupt line 5): the firmware's infrared driver ("FLG_DRVIR",
// 0xc960-0xd540; its handler at 0xd390 is installed for line 5 at 0xcc9e) is the only user of it, under the
// two things the firmware does with infrared light ("MC_IR"): a data link between two devices ("ircom", the
// driver's IrDA set-up) and the TV remote control. From what the driver reads and writes the port is of the
// 16550 kind:
//   +0x08 interrupt enable: bit 0 received data, bit 1 transmitter empty, bit 2 line status
//   +0x0C interrupt identity: bit 0 set = none pending; bits 3..1 = 1 transmitter empty, 2 received data,
//         3 line status, 6 receive time-out
//   +0x10 FIFO control: bit 1 empties the receive FIFO, bit 2 the transmit FIFO
//   +0x14 line control (word length, stop bit, parity)
//   +0x1C line status: bit 0 data, bits 1-3 errors, bit 4, bits 5/6 transmitter empty
//   +0x24, +0x28, +0x2C the bit rate   +0x30 bits 1 and 2   +0x34 bits 12..8: bytes in the receive FIFO
//   +0x3C what the port does with the light: the driver's three set-ups write 2 (plain serial framing), bits
//         2 and 3 alone (the IrDA one), and 3 with bit 4 and a count from bit 8 (the remote control's)
// Bulk data goes through the DMA block (device 6): to send, the driver starts a channel, waits for its end,
// enables "transmitter empty", waits for that interrupt and then for line-status bit 6; to receive it enables
// bits 0 and 2 and starts a channel with a time limit, stopping it when the time is up (soc/dma.h).
//
// MODELLED: the registers above; every byte the port is given is taken as sent (pad.ir shows them with the
// port's settings); the transmitter-empty interrupt. NOT MODELLED: the light. Nothing is in front of the port:
// no byte ever arrives, so a receive ends by the firmware's own time limit, as with a real GamePad pointed at
// nothing. ASSUMPTIONS: that the port does not see its own light (a real one may receive what it sends: not
// known); what +0x24, +0x30 and the mode bits do to the light.
//
// pad.uart.pty bridges UART1 to a host pseudo-terminal, so host tools that expect a
// USB serial adapter (e.g. wuptool.py) can talk to the emulated GamePad.
#include "gamepad/services.h"
#include <cstdint>
#include <memory>

namespace gamepad {

class Uart {
public:
    explicit Uart(Services& soc);
    ~Uart();

    void Tick();
    // For the DMA block: a byte leaves through a port, and how many clock periods the port takes to send
    // `bytes` bytes (0: its bit rate is not set).
    void SendByte(int port, uint8_t byte);
    // What has arrived at a port: up to `length` bytes; returns how many there were.
    uint32_t Receive(int port, uint8_t* data, uint32_t length);
    uint64_t InfraredSent() const;      // bytes the infrared port has sent since power-on
    uint64_t SendCycles(int port, uint32_t bytes) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace gamepad
