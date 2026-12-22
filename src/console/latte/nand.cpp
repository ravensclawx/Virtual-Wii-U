#include "console/latte/nand.h"
#include "console/memory.h"
#include <algorithm>
#include <cstdio>

namespace console {

NandController::NandController(Bus& bus) : bus_(bus) {}

NandController::~NandController() {
    SaveOverlays();
}

void NandController::SaveOverlays() {
    slc_.Contents().Save();
    slccmpt_.Contents().Save();
}

bool NandController::LoadSLC(const std::string& slcPath) {
    return slc_.Contents().Open(slcPath, "SLC");
}

bool NandController::LoadSLCCMPT(const std::string& slccmptPath) {
    return slccmpt_.Contents().Open(slccmptPath, "SLCCMPT");
}

NandFlash& NandController::Selected() {
    // Bank 0 (bit 1 == 0, e.g. 0x4/0x5) = SLCCMPT (vWii); Bank 1 (bit 1 == 1, e.g. 0x6/0x7) = SLC (Wii U)
    bool isCmpt = ((bank_ & 2u) == 0) && slccmpt_.Contents().IsOpen();
    return isCmpt ? slccmpt_ : slc_;
}

void NandController::ReadPage(uint32_t pageIdx, uint8_t out[2112]) {
    Selected().ReadPage(pageIdx, out);
}

void NandController::WritePage(uint32_t pageIdx, const uint8_t in[2112]) {
    Selected().ProgramPage(pageIdx, in);
}

uint32_t NandController::Read32(uint32_t offset) {
    if (offset == 0x30) return multiCtrl_;
    if (offset >= 0x40 && offset < 0x100) return multiRegs_[offset >> 2];
    switch (offset) {
    case 0x00: return ctrl_;
    case 0x04: return conf_;
    case 0x08: return addr1_;
    case 0x0C: return addr2_;
    case 0x10: return dataBuf_;
    case 0x14: return eccBuf_;
    case 0x18: return bank_;
    default:   return 0;
    }
}

bool NandController::Write32(uint32_t offset, uint32_t val) {
    if (offset >= 0x40 && offset < 0x100) {
        multiRegs_[offset >> 2] = val;
        return false;
    }
    if (offset == 0x30) {
        multiCtrl_ = val;
        if (!(val & 0x80000000u)) return false;
        bool raiseIrq = false;
        for (uint32_t slot = 0; slot < 8; slot++) {
            if (!(val & (1u << slot))) continue;
            uint32_t base = (0x40u + slot * 0x18u) >> 2;
            uint32_t cmd1    = multiRegs_[base + 0];
            uint32_t cmd2    = multiRegs_[base + 1];
            uint32_t a1      = multiRegs_[base + 2];
            uint32_t a2      = multiRegs_[base + 3];
            uint32_t dBuf    = multiRegs_[base + 4];
            uint32_t eBuf    = multiRegs_[base + 5];
            uint8_t op1      = uint8_t((cmd1 >> 16) & 0xFFu);
            uint8_t op2      = uint8_t((cmd2 >> 16) & 0xFFu);
            uint32_t sz      = cmd2 & 0xFFFu;
            if ((cmd2 & 0x40000000u) || (cmd1 & 0x40000000u)) raiseIrq = true;

            if (slot == 0 && op1 != 0x00 && cmdLogCount_ < 80) {
                std::printf("[NAND-MULTI-WR] op1=0x%02x op2=0x%02x page=0x%x cmd1=0x%08x cmd2=0x%08x a1=0x%08x data=0x%08x ecc=0x%08x\n",
                            op1, op2, a2, cmd1, cmd2, a1, dBuf, eBuf);
                cmdLogCount_++;
            }

            if (op1 == NandFlash::kRead1 && op2 == NandFlash::kRead2) { // Multi-page Read
                uint8_t page[2112];
                ReadPage(a2, page);
                uint32_t col = a1 & 0xFFFFu;
                if (sz == 0x840 && col == 0) {
                    bus_.DmaWrite(dBuf, page, 2048);
                    if (eBuf != 0) {
                        bus_.DmaWrite(eBuf, page + 2048, 64);
                        bus_.DmaWrite(eBuf + 0x40, page + 2048 + 0x30, 16);
                    }
                } else if (col < 2112) {
                    uint32_t n = std::min<uint32_t>(sz, 2112 - col);
                    uint32_t dst = (col >= 2048 && eBuf != 0) ? eBuf : dBuf;
                    bus_.DmaWrite(dst, page + col, n);
                }
            } else if (op1 == NandFlash::kProgram1 && op2 == NandFlash::kProgram2) { // Multi-page Program (in-memory overlay)
                uint8_t page[2112];
                ReadPage(a2, page);
                uint32_t sz1 = cmd1 & 0xFFFu;
                uint32_t col = a1 & 0xFFFFu;
                if ((sz1 == 0x840 || sz1 == 0x800) && col == 0) {
                    bus_.DmaRead(dBuf, page, 2048);
                    if (eBuf != 0) bus_.DmaRead(eBuf, page + 2048, 64);
                } else if (col < 2112) {
                    uint32_t n = std::min<uint32_t>(sz1, 2112 - col);
                    uint32_t src = (col >= 2048 && eBuf != 0) ? eBuf : dBuf;
                    bus_.DmaRead(src, page + col, n);
                }
                WritePage(a2, page);
            } else if (op1 == NandFlash::kErase1 && op2 == NandFlash::kErase2) { // Multi-page Block Erase (64 pages)
                Selected().EraseBlock(a2);
            }
            multiRegs_[base + 0] &= ~0x80000000u;
            multiRegs_[base + 1] &= ~0x80000000u;
        }
        multiCtrl_ &= ~0x800000FFu; // Clear EXEC + slot completion bits
        return raiseIrq;
    }
    switch (offset) {
    case 0x04: conf_ = val; return false;
    case 0x08: addr1_ = val; return false;
    case 0x0C: addr2_ = val; return false;
    case 0x10: dataBuf_ = val; return false;
    case 0x14: eccBuf_ = val; return false;
    case 0x18: bank_ = val; return false;
    case 0x00: {
        // Bit 29 reports controller failure. IOS acknowledges an interrupt
        // with 0x7fffffff, then tests this bit in the waiting thread.
        // A write without EXEC must never manufacture an error.
        ctrl_ = val & ~0x20000000u;
        if (!(val & 0x80000000u)) return false;

        uint8_t cmd = uint8_t((val >> 16) & 0xFFu);
        uint32_t size = val & 0xFFFu;
        bool raiseIrq = (val & 0x40000000u) != 0;

        if (cmdLogCount_ < 20) {
            std::printf("[NAND] CMD=0x%02x ctrl=0x%08x size=0x%x addr1=0x%08x addr2=0x%08x data=0x%08x ecc=0x%08x bank=0x%x\n",
                        cmd, val, size, addr1_, addr2_, dataBuf_, eccBuf_, bank_);
            cmdLogCount_++;
        }

        switch (cmd) {
        case NandFlash::kReset: // Reset
            break;
        case NandFlash::kReadId: { // Read ID
            uint32_t n = std::min<uint32_t>(size, sizeof(NandFlash::kId));
            for (uint32_t i = 0; i < n; i++) bus_.Write8(dataBuf_ + i, NandFlash::kId[i]);
            break;
        }
        case NandFlash::kReadStatus: { // Read Status
            if (size >= 1) bus_.Write8(dataBuf_, Selected().Status());
            break;
        }
        case NandFlash::kRead1: { // Read Page Phase 1 (latch page address)
            pendingPage_ = addr2_;
            break;
        }
        case NandFlash::kRead2: { // Read Page Phase 2 (DMA transfer)
            uint8_t page[2112];
            ReadPage(pendingPage_, page);
            uint32_t col = addr1_ & 0xFFFFu;
            if (size == 0x840 && col == 0) {
                bus_.DmaWrite(dataBuf_, page, 2048);
                if (eccBuf_ != 0) {
                    bus_.DmaWrite(eccBuf_, page + 2048, 64);
                    // Hardware ECC summary at eccBuf + 0x40 mirrors stored ECC bytes (0x30..0x3F of spare)
                    bus_.DmaWrite(eccBuf_ + 0x40, page + 2048 + 0x30, 16);
                }
            } else if (col < 2112) {
                uint32_t n = std::min<uint32_t>(size, 2112 - col);
                uint32_t dst = (col >= 2048 && eccBuf_ != 0) ? eccBuf_ : dataBuf_;
                bus_.DmaWrite(dst, page + col, n);
            }
            break;
        }
        case NandFlash::kProgram1: { // Program Page Phase 1 (DMA from RAM to NAND)
            pendingPage_ = addr2_;
            uint8_t page[2112];
            ReadPage(pendingPage_, page);
            uint32_t col = addr1_ & 0xFFFFu;
            if (size == 0x840 && col == 0) {
                bus_.DmaRead(dataBuf_, page, 2048);
                if (eccBuf_ != 0) {
                    bus_.DmaRead(eccBuf_, page + 2048, 64);
                }
            } else if (col < 2112) {
                uint32_t n = std::min<uint32_t>(size, 2112 - col);
                uint32_t src = (col >= 2048 && eccBuf_ != 0) ? eccBuf_ : dataBuf_;
                bus_.DmaRead(src, page + col, n);
            }
            WritePage(pendingPage_, page);
            break;
        }
        case NandFlash::kRandomInput: { // Random Data Input (writes spare/HMAC bytes to col offset of pendingPage_)
            uint8_t page[2112];
            ReadPage(pendingPage_, page);
            uint32_t col = addr1_ & 0xFFFFu;
            if (col < 2112) {
                uint32_t n = std::min<uint32_t>(size, 2112 - col);
                uint32_t src = (dataBuf_ != 0) ? dataBuf_ : eccBuf_;
                bus_.DmaRead(src, page + col, n);
            }
            WritePage(pendingPage_, page);
            break;
        }
        case NandFlash::kProgram2: // Program Page Phase 2 (commit)
            break;
        case NandFlash::kErase1: { // Erase Block Phase 1
            pendingPage_ = addr2_;
            break;
        }
        case NandFlash::kErase2: { // Erase Block Phase 2 (64 pages per 128KB block)
            Selected().EraseBlock(pendingPage_);
            break;
        }
        default:
            break;
        }

        ctrl_ &= ~0x80000000u; // Clear EXEC (done)
        return raiseIrq;
    }
    default:
        return false;
    }
}

} // namespace console
