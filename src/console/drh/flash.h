#pragma once
// The DRH's serial flash, on its SPI controller (soc/spi.h). The firmware's flash driver sends 0x9F first and
// accepts four parts (its table at 0x563cc of the program: C2 20 17, C2 20 18, C2 20 19, 20 BA 17). Which part a
// real DRH carries is not known; this answers as the first, an 8 MiB one.
#include "chips/serial_flash.h"
#include <cstdint>
#include <string>
#include <vector>

namespace console {

struct DrhFlash {
    std::vector<uint8_t> data = std::vector<uint8_t>(0x800000, 0xFF);
    bool dirty = false;
    // The chip on its bus.
    chips::SerialFlash chip{ data, dirty, 0xC2, 0x20, 0x17, "DRH" };

    // The chip's contents are kept in a file between runs, as a flash chip keeps them. The firmware stores its
    // pairing there. With no file named the chip starts blank (but for the firmware) every time.
    // Blank() erases the whole chip; Open() names the file and takes its contents if it holds a whole chip's;
    // Save() writes the contents back if they have changed since.
    void Blank();
    void Open(const std::string& file);
    void Save();

private:
    std::string path;
};

} // namespace console
