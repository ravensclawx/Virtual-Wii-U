#pragma once
#include <cstdint>
#include "host/storage/image_file.h"

namespace console {

// The console's eMMC card (the MLC storage: Samsung, 32 GB): what the card is (its identity and
// capacity registers) and how it answers each command. Its contents are kept by host::SectorImage.
// The card has no state of its own here: each command is answered with the status word it has when
// the console's driver sends it in the usual order.
class Emmc {
public:
    enum class Reply {
        Silent,  // the card does not answer: the host sees a command timeout
        None,    // a command without a response
        R1,      // card status
        R1b,     // card status, then busy until done
        R2,      // CID or CSD
        R3,      // OCR
    };
    // Bytes: a short register sent as data (only an SD card, console/sd_card.h, answers so).
    enum class Data { None, ExtCsd, ReadOne, ReadMany, WriteOne, WriteMany, Bytes };
    struct Answer {
        Reply reply = Reply::R1;
        // R1/R1b/R3: r[0]. R2: the 128-bit register shifted right 8 bits, as an SD host's response
        // registers hold it.
        uint32_t r[4] = {};
        Data data = Data::None;
    };

    // How the card takes command `cmd`; hasData says whether the host expects a data phase.
    Answer Command(uint8_t cmd, bool hasData) const;

    // The 512 bytes sent for SEND_EXT_CSD.
    void ExtCsd(uint8_t out[512]) const;

    // A card is in the slot once its image has been opened.
    bool Present() const { return present_; }
    void SetPresent() { present_ = true; }

    void ReadSector(uint32_t sector, uint8_t out[512]) { contents_.ReadSector(sector, out); }
    void WriteSector(uint32_t sector, const uint8_t in[512]) { contents_.WriteSector(sector, in); }

    host::SectorImage& Contents() { return contents_; }
    const host::SectorImage& Contents() const { return contents_; }

private:
    host::SectorImage contents_;
    bool present_ = false;
};

} // namespace console
