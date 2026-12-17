#pragma once
// The card in the SD host controller's slot (soc/sd_host.h): an SDIO card, at the level of its I/O commands.
#include <cstdint>

namespace soc {

struct SdioCard {
    virtual ~SdioCard() = default;
    // One byte register read or written (CMD52). Returns the byte for the response.
    virtual uint8_t Direct(bool write, uint32_t function, uint32_t address, uint8_t data) = 0;
    // A block of bytes read from / written to the card (CMD53).
    virtual void Read(uint32_t function, uint32_t address, bool increment, uint8_t* out, uint32_t length) = 0;
    virtual void Write(uint32_t function, uint32_t address, bool increment, const uint8_t* in, uint32_t length) = 0;
    // The card's interrupt line to the host.
    virtual bool Interrupt() const = 0;
};

} // namespace soc
