#include "console/latte/sdhci.h"
#include "console/memory.h"
#include <algorithm>
#include <cstdio>

namespace console {

SdhciController::SdhciController(Bus& bus, const char* name) : bus_(bus), name_(name) {}

SdhciController::~SdhciController() {
    SaveOverlay();
}

void SdhciController::SaveOverlay() const {
    if (!card_.Contents().Save())
        std::fprintf(stderr, "[SDHCI:%s] Failed to save overlay, original retained\n", name_);
    else if (card_.Contents().Changed())
        std::printf("[SDHCI:%s] Saved %zu changed sectors\n", name_, card_.Contents().Changed());
}

bool SdhciController::MountImage(const std::string& imgPath) {
    switch (card_.Contents().Open(imgPath)) {
    case host::SectorImage::Opened::NoImage:
        std::fprintf(stderr, "[SDHCI:%s] Failed to open image: %s\n", name_, imgPath.c_str());
        return false;
    case host::SectorImage::Opened::NoOverlay:
        std::fprintf(stderr, "[SDHCI:%s] Cannot read overlay, refusing mount\n", name_);
        return false;
    case host::SectorImage::Opened::Ok:
        break;
    }
    card_.SetPresent();
    return true;
}

uint32_t SdhciController::Read32(uint32_t offset) {
    switch (offset) {
    case 0x00: return sdmaAddr_;
    case 0x04: return blkSizeCount_;
    case 0x08: return arg_;
    case 0x0C: return xferCmd_;
    case 0x10: return resp_[0];
    case 0x14: return resp_[1];
    case 0x18: return resp_[2];
    case 0x1C: return resp_[3];
    case 0x20: { // the buffer data port: four bytes of the block being read
        if (pioDir_ != Pio::Read) return 0;
        uint32_t v = 0;
        for (int i = 0; i < 4 && pioPos_ < pio_.size(); i++) v |= uint32_t(pio_[pioPos_++]) << (8 * i);
        if (pioPos_ >= pio_.size()) { pioDir_ = Pio::None; pio_.clear(); blkSizeCount_ &= 0x0000FFFFu; intStatus_ |= 0x00000002u; } // Transfer Complete
        else if (pioPos_ % pioBlock_ == 0) intStatus_ |= 0x00000020u; // Buffer Read Ready: the next block
        return v;
    }
    case 0x24: { // PRESENT_STATE: bit 16=CardInserted, 17=CardStable, 18=CDPin, 19=WPPin (high: writable), 20..24=DAT/CMD lines
        uint32_t v = !CardPresent() ? 0x01F00000u : (sd_ && sd_->WriteProtected()) ? 0x01F70000u : 0x01FF0000u;
        if (pioDir_ == Pio::Read) v |= 0x00000800u;   // Buffer Read Enable
        if (pioDir_ == Pio::Write) v |= 0x00000400u;  // Buffer Write Enable
        return v;
    }
    case 0x28: return hostCtrl_;
    case 0x2C: {
        uint32_t v = clkCtrl_;
        if (v & 1u) v |= 2u; // Internal Clock Stable
        return v;
    }
    case 0x30: return intStatus_;
    case 0x34: return intStatusEn_;
    case 0x38: return intSignalEn_;
    case 0x40: return 0x01E232B2u; // Capabilities (50MHz, 3.3V, High-Speed, SDMA)
    case 0x48: return 0x00000001u; // Max Current Capabilities
    case 0xFC: return 0x00010000u | (HasIRQ() ? 1u : 0u); // Host Version 2.0 + Slot 0 Int
    default:   return 0;
    }
}

bool SdhciController::Write32(uint32_t offset, uint32_t val) {
    switch (offset) {
    case 0x00: sdmaAddr_ = val; return false;
    case 0x04: blkSizeCount_ = val; return false;
    case 0x08: arg_ = val; return false;
    case 0x0C: {
        xferCmd_ = val;
        uint16_t xferMode = uint16_t(val & 0xFFFFu);
        uint16_t cmdReg = uint16_t(val >> 16);
        ExecuteCommand(cmdReg, xferMode);
        return HasIRQ();
    }
    case 0x20: // the buffer data port: four bytes of the block being written
        if (pioDir_ != Pio::Write) return false;
        for (int i = 0; i < 4 && pioPos_ < pio_.size(); i++) pio_[pioPos_++] = uint8_t(val >> (8 * i));
        if (pioPos_ >= pio_.size()) FinishPioWrite();
        else if (pioPos_ % pioBlock_ == 0) intStatus_ |= 0x00000010u; // Buffer Write Ready: the next block
        return HasIRQ();
    case 0x28:
        // Bus power (bit 8) switched off: the card in the slot loses its supply.
        if (sd_ && (hostCtrl_ & 0x100u) && !(val & 0x100u)) { sd_->Flush(); sd_->PowerCycle(); }
        hostCtrl_ = val;
        return false;
    case 0x2C: {
        if (val & 0x01000000u) { // SW_RESET_ALL
            intStatus_ = 0;
            xferCmd_ = 0;
            blkSizeCount_ = 0;
        }
        if (val & 0x05000000u) { pioDir_ = Pio::None; pio_.clear(); pioPos_ = 0; } // ... or of the data line
        val &= ~0x07000000u; // auto-clear SW_RESET bits
        if (val & 1u) val |= 2u;
        clkCtrl_ = val;
        return false;
    }
    case 0x30: // INT_STATUS: Write-1-to-Clear
        intStatus_ &= ~val;
        return false;
    case 0x34: intStatusEn_ = val; return HasIRQ();
    case 0x38: intSignalEn_ = val; return HasIRQ();
    default: return false;
    }
}

void SdhciController::ExecuteCommand(uint16_t cmdReg, uint16_t xferMode) {
    uint8_t cmd = uint8_t((cmdReg >> 8) & 0x3Fu);
    if (cmdLogCount_ < 25 || trace) {
        std::printf("[SDHCI:%s] CMD%u arg=0x%08x blk=0x%08x dma=0x%08x xfer=0x%04x\n",
                    name_, cmd, arg_, blkSizeCount_, sdmaAddr_, xferMode);
        cmdLogCount_++;
    }

    if (sd_) { CommandForSlot(cmdReg, xferMode); return; }
    if (!card_.Present()) {
        // No card in slot -> Command Timeout Error (bit 16 + bit 15 Error Interrupt)
        intStatus_ |= 0x00018000u;
        return;
    }

    bool hasData = (cmdReg & 0x0020u) != 0;
    const Emmc::Answer answer = card_.Command(cmd, hasData);
    if (answer.reply == Emmc::Reply::Silent) {
        intStatus_ |= 0x00018000u; // Command Timeout Error + Error Interrupt
        return;
    }

    uint32_t blkCount = (blkSizeCount_ >> 16) & 0xFFFFu;
    if (blkCount == 0) blkCount = 1;

    switch (answer.reply) {
    case Emmc::Reply::None:
        resp_[0] = resp_[1] = resp_[2] = resp_[3] = 0;
        break;
    case Emmc::Reply::R2:
        for (int i = 0; i < 4; i++) resp_[i] = answer.r[i];
        break;
    default:
        resp_[0] = answer.r[0];
        break;
    }

    switch (answer.data) {
    case Emmc::Data::Bytes: // not from an eMMC card
    case Emmc::Data::None:
        intStatus_ |= 0x00000001u; // Command Complete
        if (answer.reply == Emmc::Reply::R1b) intStatus_ |= 0x00000002u; // R1b transfer complete
        break;
    case Emmc::Data::ExtCsd: { // 512 bytes via SDMA
        uint8_t extCsd[512];
        card_.ExtCsd(extCsd);
        bus_.DmaWrite(sdmaAddr_, extCsd, sizeof(extCsd));
        sdmaAddr_ += 512;
        intStatus_ |= 0x00000003u; // Command Complete + Transfer Complete
        break;
    }
    case Emmc::Data::ReadOne:
    case Emmc::Data::ReadMany: {
        uint32_t count = (answer.data == Emmc::Data::ReadOne) ? 1u : blkCount;
        uint8_t sec[512];
        for (uint32_t i = 0; i < count; i++) {
            if (uint8_t* dst = bus_.GetPhysPtr(sdmaAddr_, sizeof(sec))) card_.ReadSector(arg_ + i, dst); // plain memory
            else { card_.ReadSector(arg_ + i, sec); bus_.DmaWrite(sdmaAddr_, sec, sizeof(sec)); }
            sdmaAddr_ += 512;
        }
        blkSizeCount_ &= 0x0000FFFFu; // block count = 0
        resp_[1] = resp_[2] = 0;
        resp_[3] = (xferMode & 0x0004u) ? 0x00000900u : 0u; // Auto CMD12 response in RESP[3]
        intStatus_ |= 0x00000003u; // Command Complete + Transfer Complete
        break;
    }
    case Emmc::Data::WriteOne:
    case Emmc::Data::WriteMany: {
        uint32_t count = (answer.data == Emmc::Data::WriteOne) ? 1u : blkCount;
        uint8_t sec[512];
        for (uint32_t i = 0; i < count; i++) {
            bus_.DmaRead(sdmaAddr_, sec, sizeof(sec));
            card_.WriteSector(arg_ + i, sec);
            sdmaAddr_ += 512;
        }
        blkSizeCount_ &= 0x0000FFFFu;
        resp_[1] = resp_[2] = 0;
        resp_[3] = (xferMode & 0x0004u) ? 0x00000900u : 0u; // Auto CMD12 response in RESP[3]
        intStatus_ |= 0x00000003u;
        break;
    }
    }
}


void SdhciController::SetCard(SdCard* card) {
    if (sd_ == card) return;
    if (sd_) sd_->Flush();
    sd_ = card;
    pioDir_ = Pio::None; pio_.clear(); pioPos_ = 0;
    if (card) card->PowerCycle();
    // Card Insertion (bit 6) / Card Removal (bit 7): the status is taken only while it is enabled.
    intStatus_ |= (card ? 0x40u : 0x80u) & intStatusEn_;
    std::printf("[SDHCI:%s] card %s\n", name_, card ? "inserted" : "removed");
}

void SdhciController::FinishPioWrite() {
    if (sd_ && pioSectors_ && !sd_->Write(pioSector_, uint32_t(pio_.size() / 512u), pio_.data()))
        std::fprintf(stderr, "[SDHCI:%s] the card's image could not be written\n", name_);
    pioDir_ = Pio::None; pio_.clear(); pioPos_ = 0;
    blkSizeCount_ &= 0x0000FFFFu;
    intStatus_ |= 0x00000002u; // Transfer Complete
}

// A command for the SD card in the slot.
void SdhciController::CommandForSlot(uint16_t cmdReg, uint16_t xferMode) {
    const uint8_t cmd = uint8_t((cmdReg >> 8) & 0x3Fu);
    const bool hasData = (cmdReg & 0x0020u) != 0;
    const bool dma = (xferMode & 0x0001u) != 0, multi = (xferMode & 0x0020u) != 0, counted = (xferMode & 0x0002u) != 0;
    const uint32_t sector = sd_->SectorAddress(arg_);
    const Emmc::Answer answer = sd_->Command(cmd, arg_);
    if (answer.reply == Emmc::Reply::Silent) {
        if (trace) std::printf("[SDHCI:%s]   no answer\n", name_);
        intStatus_ |= 0x00018000u; // Command Timeout Error + Error Interrupt
        return;
    }
    if (answer.reply == Emmc::Reply::None) resp_[0] = resp_[1] = resp_[2] = resp_[3] = 0;
    else if (answer.reply == Emmc::Reply::R2) for (int i = 0; i < 4; i++) resp_[i] = answer.r[i];
    else resp_[0] = answer.r[0];
    if (trace) std::printf("[SDHCI:%s]   answer %08x %08x %08x %08x data %d\n", name_, resp_[3], resp_[2], resp_[1], resp_[0], int(answer.data));
    intStatus_ |= 0x00000001u; // Command Complete

    const uint32_t blockSize = (blkSizeCount_ & 0xFFFu) ? (blkSizeCount_ & 0xFFFu) : 512u;
    uint32_t blocks = multi ? (counted ? (blkSizeCount_ >> 16) & 0xFFFFu : 1u) : 1u;
    if (blocks == 0) blocks = 1;
    // Auto CMD12 (bit 2 of the transfer mode): the controller stops an open-ended transfer itself.
    const auto stop = [&] {
        if (xferMode & 0x0004u) { const Emmc::Answer s = sd_->Command(12, 0); resp_[3] = s.r[0]; }
    };

    switch (answer.data) {
    case Emmc::Data::None:
        if (hasData) intStatus_ |= 0x00108000u;            // the card sends nothing: Data Timeout Error
        else if (answer.reply == Emmc::Reply::R1b) intStatus_ |= 0x00000002u;
        return;
    case Emmc::Data::ExtCsd:
        return;
    case Emmc::Data::Bytes:
    case Emmc::Data::ReadOne:
    case Emmc::Data::ReadMany: {
        std::vector<uint8_t> data;
        if (answer.data == Emmc::Data::Bytes) data = sd_->Bytes();
        else {
            if (answer.data == Emmc::Data::ReadOne) blocks = 1;
            blocks = uint32_t(std::min<uint64_t>(blocks, sd_->Sectors() - sector));
            data.resize(size_t(blocks) * 512u);
            if (!sd_->Read(sector, blocks, data.data())) { intStatus_ |= 0x00208000u; return; } // Data CRC Error: the block did not arrive whole
            stop();
        }
        if (dma) {
            bus_.DmaWrite(sdmaAddr_, data.data(), uint32_t(data.size()));
            sdmaAddr_ += uint32_t(data.size());
            blkSizeCount_ &= 0x0000FFFFu;
            intStatus_ |= 0x00000002u; // Transfer Complete
        } else {
            pio_ = std::move(data); pioPos_ = 0; pioBlock_ = blockSize; pioDir_ = Pio::Read;
            intStatus_ |= 0x00000020u; // Buffer Read Ready
        }
        return;
    }
    case Emmc::Data::WriteOne:
    case Emmc::Data::WriteMany: {
        if (answer.data == Emmc::Data::WriteOne) blocks = 1;
        blocks = uint32_t(std::min<uint64_t>(blocks, sd_->Sectors() - sector));
        if (dma) {
            std::vector<uint8_t> data(size_t(blocks) * 512u);
            bus_.DmaRead(sdmaAddr_, data.data(), uint32_t(data.size()));
            sdmaAddr_ += uint32_t(data.size());
            if (!sd_->Write(sector, blocks, data.data())) std::fprintf(stderr, "[SDHCI:%s] the card's image could not be written\n", name_);
            stop();
            blkSizeCount_ &= 0x0000FFFFu;
            intStatus_ |= 0x00000002u; // Transfer Complete
        } else {
            stop();                    // (the card model takes the blocks when the last has come through the port)
            pio_.assign(size_t(blocks) * 512u, 0); pioPos_ = 0; pioBlock_ = 512; pioDir_ = Pio::Write; pioSectors_ = true; pioSector_ = sector;
            intStatus_ |= 0x00000010u; // Buffer Write Ready
        }
        return;
    }
    }
}

} // namespace console
