#pragma once
// A chip on the SPI controller's bus (soc/spi.h), as the controller drives it: its select line, bytes out and
// bytes in.
#include <cstdint>

namespace soc {

struct SpiDevice {
    virtual ~SpiDevice() = default;
    virtual void Select(bool active) = 0;        // the chip's select line: taken, let go
    virtual void Send(uint8_t byte) = 0;         // a byte clocked out to the chip
    virtual uint8_t Receive() = 0;               // a byte clocked in from it
};

} // namespace soc
