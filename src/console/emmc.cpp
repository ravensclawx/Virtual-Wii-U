#include "console/emmc.h"
#include <cstring>

namespace console {

Emmc::Answer Emmc::Command(uint8_t cmd, bool hasData) const {
    Answer a;
    // SD / SDIO probe commands that a real eMMC card does NOT respond to (Command Timeout Error)
    if (cmd == 5 || cmd == 52 || cmd == 55 || (cmd == 8 && !hasData)) {
        a.reply = Reply::Silent;
        return a;
    }
    switch (cmd) {
    case 0: // GO_IDLE_STATE
        a.reply = Reply::None;
        break;
    case 1: // SEND_OP_COND (eMMC OCR: ready + sector mode >2GB + 2.7-3.6V)
        a.reply = Reply::R3;
        a.r[0] = 0xC0FF8080u;
        break;
    case 2: // ALL_SEND_CID (128-bit CID shifted right 8 bits for SDHCI R2)
        // Samsung 32GB eMMC (MID=0x15, PNM="MAG2GA")
        a.reply = Reply::R2;
        a.r[3] = 0x00150100u;
        a.r[2] = 0x4D414732u;
        a.r[1] = 0x47410012u;
        a.r[0] = 0x3456789Au;
        break;
    case 3: // SET_RELATIVE_ADDR (card is in IDENT state = 2 << 9 = 0x400, READY_FOR_DATA = 0x100)
        a.r[0] = 0x00000500u;
        break;
    case 7: // SELECT_CARD (card is in STBY state = 3 << 9 = 0x600, READY_FOR_DATA = 0x100)
        a.reply = Reply::R1b;
        a.r[0] = 0x00000700u;
        break;
    case 6: // SWITCH
    case 12: // STOP_TRANSMISSION
        a.reply = Reply::R1b;
        a.r[0] = 0x00000900u; // TRAN state + READY_FOR_DATA
        break;
    case 8: // SEND_EXT_CSD (512 bytes)
        a.r[0] = 0x00000900u;
        a.data = Data::ExtCsd;
        break;
    case 9: // SEND_CSD (128-bit eMMC v4.x CSD shifted right 8 bits for SDHCI R2)
        // CSD_STRUCTURE=3, SPEC_VERS=4, TAAC=0x0E, NSAC=0, TRAN_SPEED=0x32, CCC=0x0F5, READ_BL_LEN=9, C_SIZE=0xFFF
        a.reply = Reply::R2;
        a.r[3] = 0x00D02701u;
        a.r[2] = 0x320F5903u;
        a.r[1] = 0xFFF6DBFFu;
        a.r[0] = 0x8A404000u;
        break;
    case 17: // READ_SINGLE_BLOCK
    case 18: // READ_MULTIPLE_BLOCK
        a.r[0] = 0x00000900u;
        a.data = (cmd == 17) ? Data::ReadOne : Data::ReadMany;
        break;
    case 24: // WRITE_BLOCK
    case 25: // WRITE_MULTIPLE_BLOCK
        a.r[0] = 0x00000900u;
        a.data = (cmd == 24) ? Data::WriteOne : Data::WriteMany;
        break;
    default: // among them SEND_STATUS (13), SET_BLOCKLEN (16), SET_BLOCK_COUNT (23)
        a.r[0] = 0x00000900u; // TRAN state + READY_FOR_DATA
        break;
    }
    return a;
}

void Emmc::ExtCsd(uint8_t extCsd[512]) const {
    const uint32_t totalSectors = contents_.Sectors();
    std::memset(extCsd, 0, 512);
    extCsd[192] = 5;    // EXT_CSD_REV = 1.5 (eMMC 4.41)
    extCsd[196] = 0x07; // DEVICE_TYPE = HS 26/52MHz + DDR
    extCsd[212] = uint8_t(totalSectors & 0xFF);
    extCsd[213] = uint8_t((totalSectors >> 8) & 0xFF);
    extCsd[214] = uint8_t((totalSectors >> 16) & 0xFF);
    extCsd[215] = uint8_t((totalSectors >> 24) & 0xFF);
    extCsd[226] = 0x10; // BOOT_SIZE_MULT
    extCsd[231] = 0x15; // SEC_FEATURE_SUPPORT
}

} // namespace console
