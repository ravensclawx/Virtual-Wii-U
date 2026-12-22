#pragma once
// A serial NOR flash chip of the Macronix MX25L family on an SPI bus, as the GamePad and the console's GamePad
// host chip (DRH) each carry one: identity, status, read and fast read, write enable, page program, sector and
// block erase, three- and four-byte addresses. A command begins when the chip is selected and ends when it is
// let go.
//
// ASSUMPTIONS (PHILOSOPHY.md rule 6): the chip is never busy (a program or an erase is done at once); which
// part each device carries is given by the device.
#include "soc/spi_device.h"
#include <cstdint>
#include <functional>
#include <vector>

namespace chips {

class SerialFlash final : public soc::SpiDevice {
public:
    // `contents`: what the chip holds, owned by the device (it outlives the chip's power); `dirty` is set when
    // a program or an erase changes it. `id`: the three bytes the chip answers to 0x9F. `tag`: for messages.
    SerialFlash(std::vector<uint8_t>& contents, bool& dirty, uint8_t id0, uint8_t id1, uint8_t id2, const char* tag)
        : data_(contents), dirty_(dirty), id_{ id0, id1, id2 }, tag_(tag) {}

    void Select(bool active) override;
    void Send(uint8_t byte) override;
    uint8_t Receive() override;

    uint64_t reads = 0;                  // read commands carried out
    bool trace = false;                  // debug only: every read, program and erase
    // Debug only: called at the end of each read command with where it began and how many bytes it took.
    std::function<void(uint32_t address, uint32_t count)> onRead;

private:
    int AddressBytes(uint8_t command) const;

    std::vector<uint8_t>& data_;
    bool& dirty_;
    const uint8_t id_[3];
    const char* tag_;
    uint8_t cmd_[8] = {}; int ncmd_ = 0;
    uint32_t addr_ = 0; bool data_phase_ = false; bool fourByte_ = false; uint8_t ear_ = 0;
    bool wel_ = false;                   // write enable latch
    int idPos_ = 0;
    uint32_t start_ = 0, count_ = 0;     // the read or program under way
    unsigned changes_ = 0;
    bool complained_ = false; unsigned complaints_ = 0;
};

} // namespace chips
