#include "console/sd_card.h"
#include "host/storage/fat32_folder.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>

namespace console {

namespace {
enum : uint32_t {
    kOutOfRange = 1u << 31, kAddressError = 1u << 30, kBlockLengthError = 1u << 29, kEraseParam = 1u << 27, kWpViolation = 1u << 26, kIllegalCommand = 1u << 22,
    kReadyForData = 1u << 8, kAppCmd = 1u << 5,
    kVoltages = 0x00FF8000u,                 // 2.7 to 3.6 V
};

std::atomic<bool> g_folderSyncInProgress{false};
std::atomic<int64_t> g_folderSyncDoneMs{0};

int64_t SteadyMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
}

bool SdCard::IsFolderSyncActive() {
    if (g_folderSyncInProgress.load(std::memory_order_acquire)) return true;
    const int64_t done = g_folderSyncDoneMs.load(std::memory_order_acquire);
    return done != 0 && (SteadyMs() - done) < 600;
}

bool SdCard::Open(const std::string& imageFile) {
    Close();
    std::error_code ec;
    auto toPath = [](const std::string& s) {
        return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
    };
    const auto p = toPath(imageFile);
    std::string targetImage = imageFile;
    if (std::filesystem::is_directory(p, ec)) {
        const auto tmp = std::filesystem::temp_directory_path(ec) / "virtual-wii-u-sd-sync.img";
        const auto u8tmp = tmp.u8string();
        syncImage_.assign(u8tmp.begin(), u8tmp.end());
        syncFolder_ = imageFile;
        std::string err;
        if (!host::storage::PackFolderToFat32(syncFolder_, syncImage_, err)) {
            std::fprintf(stderr, "[SD] Folder sync pack failed: %s\n", err.c_str());
            syncFolder_.clear();
            syncImage_.clear();
            return false;
        }
        targetImage = syncImage_;
        std::printf("[SD] Mounted folder as virtual 4+ GiB FAT32 SDHC: %s\n", syncFolder_.c_str());
    }
    if (!disk_.Open(targetImage)) {
        if (!syncImage_.empty()) std::filesystem::remove(toPath(syncImage_), ec);
        syncFolder_.clear();
        syncImage_.clear();
        return false;
    }
    // The CSD counts the capacity in units of 512 KiB.
    const uint64_t units = std::min<uint64_t>(disk_.Sectors() / 1024u, 0x400000u);
    if (!units) { Close(); return false; }
    sectors_ = units * 1024u > 0xFFFFFFFFull ? 0xFFFFFC00u : uint32_t(units * 1024u);
    PowerCycle();
    return true;
}

void SdCard::Close() {
    const bool hadWrites = written_ > 0;
    disk_.Close();
    sectors_ = 0;
    if (!syncFolder_.empty() && !syncImage_.empty()) {
        std::error_code ec;
        if (hadWrites) {
            g_folderSyncInProgress.store(true, std::memory_order_release);
            std::string err;
            if (!host::storage::SyncFat32ToFolder(syncImage_, syncFolder_, err)) {
                std::fprintf(stderr, "[SD] Folder sync write-back failed: %s\n", err.c_str());
            } else {
                std::printf("[SD] Synced console writes back to %s\n", syncFolder_.c_str());
            }
            g_folderSyncDoneMs.store(SteadyMs(), std::memory_order_release);
            g_folderSyncInProgress.store(false, std::memory_order_release);
        }
        std::filesystem::remove(std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(syncImage_.data()), syncImage_.size())), ec);
        syncFolder_.clear();
        syncImage_.clear();
    }
}

void SdCard::PowerCycle() {
    state_ = Idle; rca_ = 0;
    appCmd_ = highSpeed_ = fourBit_ = ifCond_ = false;
    errors_ = 0; eraseFrom_ = eraseTo_ = 0; written_ = 0;
}

uint32_t SdCard::Status() {
    const uint32_t s = errors_ | (uint32_t(state_) << 9) | kReadyForData | (appCmd_ ? uint32_t(kAppCmd) : 0u);
    errors_ = 0;
    return s;
}

// A 128-bit register as an SD host's response registers hold it: shifted right 8 bits (the check byte is
// not kept).
void SdCard::Register(Emmc::Answer& a, const uint8_t b[16]) const {
    a.reply = Emmc::Reply::R2;
    a.r[3] = (uint32_t(b[0]) << 16) | (uint32_t(b[1]) << 8) | b[2];
    a.r[2] = (uint32_t(b[3]) << 24) | (uint32_t(b[4]) << 16) | (uint32_t(b[5]) << 8) | b[6];
    a.r[1] = (uint32_t(b[7]) << 24) | (uint32_t(b[8]) << 16) | (uint32_t(b[9]) << 8) | b[10];
    a.r[0] = (uint32_t(b[11]) << 24) | (uint32_t(b[12]) << 16) | (uint32_t(b[13]) << 8) | b[14];
}

// Made-up identity (see sd_card.h): no real maker's number.
void SdCard::Cid(uint8_t b[16]) const {
    static const uint8_t kCid[16] = {
        0x00,                           // manufacturer: none
        'C', 'E',                       // application
        'C', 'A', 'F', 'E', '1',        // product name
        0x10,                           // revision 1.0
        0x00, 0x00, 0x00, 0x01,         // serial number
        0x01, 0x6C,                     // made December 2022
        0x01,                           // check byte (not kept by the host controller)
    };
    std::memcpy(b, kCid, 16);
}

// CSD versions 1 and 2 (Physical Layer Specification, 5.3.2 and 5.3.3).
void SdCard::Csd(uint8_t b[16]) const {
    const uint32_t cSize = sectors_ / 1024u - 1u;
    b[0] = 0x40;                        // version 2.0
    b[1] = 0x0E;                        // read access time (fixed)
    b[2] = 0x00;
    b[3] = highSpeed_ ? 0x5A : 0x32;    // 50 or 25 MHz
    b[4] = 0x5B;                        // command classes 0, 2, 4, 5, 7, 8, 10
    b[5] = 0x59;                        // ... and 512-byte read blocks
    b[6] = 0x00;
    b[7] = uint8_t((cSize >> 16) & 0x3Fu);
    b[8] = uint8_t(cSize >> 8);
    b[9] = uint8_t(cSize);
    b[10] = 0x7F;                       // erase by single blocks, sector size
    b[11] = 0x80;
    b[12] = 0x0A;                       // write speed factor, 512-byte write blocks
    b[13] = 0x40;
    if (!HighCapacity()) {
        // C_SIZE_MULT=7 gives 512 native blocks per unit. For 1-2 GiB
        // cards advertise 1024-byte native blocks and partial reads.
        const bool large = sectors_ > 0x200000u;
        const uint32_t size = sectors_ / (large ? 1024 : 512) - 1;
        b[0] = 0;
        b[5] = large ? 0x5A : 0x59;
        b[6] = uint8_t((large ? 0x80 : 0) | (size >> 10));
        b[7] = uint8_t(size >> 2);
        b[8] = uint8_t((size << 6) | 0x36);
        b[9] = 0xDB;
        b[10] = 0xFF;
    }
    b[14] = WriteProtected() ? 0x20 : 0x00;   // permanent write protection
    b[15] = 0x01;
}

Emmc::Answer SdCard::Command(uint8_t cmd, uint32_t arg) {
    using Reply = Emmc::Reply;
    using Payload = Emmc::Data;
    Emmc::Answer a;
    const bool app = appCmd_;
    if (trace) std::printf("[SDCARD] %sCMD%u arg %08x in state %u\n", app ? "A" : "", cmd, arg, unsigned(state_));
    const auto silent = [&](bool illegal) {
        if (illegal) {
            errors_ |= kIllegalCommand;
            std::printf("[SDCARD] %sCMD%u arg %08x is not taken in state %u\n", app ? "A" : "", cmd, arg, unsigned(state_));
        }
        appCmd_ = false;
        a.reply = Reply::Silent;
        return a;
    };
    if (state_ == Inactive) return silent(false);
    const bool addressed = uint16_t(arg >> 16) == rca_;

    if (app) {
        static const uint8_t kApp[] = { 6, 13, 22, 23, 41, 42, 51 };
        if (std::find(std::begin(kApp), std::end(kApp), cmd) != std::end(kApp)) {
            a = Application(cmd, arg);
            if (a.reply == Reply::Silent) return silent(true);
            appCmd_ = false;
            return a;
        }
        // Any other command after CMD55 is taken as the ordinary command.
    }

    if (!HighCapacity() && state_ == Tran &&
        (cmd == 17 || cmd == 18 || cmd == 24 || cmd == 25 || cmd == 32 || cmd == 33)) {
        if (arg % 512) {
            errors_ |= kAddressError;
            a.r[0] = Status();
            return a;
        }
        arg = SectorAddress(arg);
    }
    switch (cmd) {
    case 0:                                                 // GO_IDLE_STATE
        PowerCycle();
        a.reply = Reply::None;
        return a;
    case 8:                                                 // SEND_IF_COND
        if (state_ != Idle) return silent(true);
        if (((arg >> 8) & 0xFu) != 1u) return silent(false);       // a voltage the card does not run on
        ifCond_ = true;
        a.reply = Reply::R1;                                // R7: the voltage and the check pattern come back
        a.r[0] = arg & 0xFFFu;
        break;
    case 55:                                                // APP_CMD
        if (state_ == Idle ? (arg >> 16) != 0 : !addressed) return silent(false);
        if (state_ == Ready || state_ == Ident) return silent(true);
        appCmd_ = true;
        a.r[0] = Status();
        return a;
    case 2:                                                 // ALL_SEND_CID
        if (state_ != Ready) return silent(true);
        { uint8_t reg[16]; Cid(reg); Register(a, reg); }
        state_ = Ident;
        break;
    case 3:                                                 // SEND_RELATIVE_ADDR
        if (state_ != Ident && state_ != Stby) return silent(true);
        {
            const uint32_t s = Status();
            rca_ = rca_ ? uint16_t(rca_ + 1) : uint16_t(0x1234);
            if (!rca_) rca_ = 1;
            a.r[0] = (uint32_t(rca_) << 16) | ((s >> 8) & 0xC000u) | ((s >> 6) & 0x2000u) | (s & 0x1FFFu);   // R6
        }
        state_ = Stby;
        break;
    case 4:                                                 // SET_DSR: the card has no such register
        if (state_ != Stby) return silent(true);
        a.reply = Reply::None;
        break;
    case 7:                                                 // SELECT / DESELECT_CARD
        if (addressed && rca_) {
            if (state_ != Stby && state_ != Dis) return silent(true);
            a.reply = Reply::R1b;
            a.r[0] = Status();
            state_ = Tran;                                  // nothing is still being written
        } else {
            if (state_ != Stby && state_ != Tran && state_ != Data && state_ != Prg) return silent(true);
            state_ = Stby;                                  // another address: deselected, without an answer
            return silent(false);
        }
        break;
    case 9: case 10:                                        // SEND_CSD / SEND_CID
        if (!addressed) return silent(false);
        if (state_ != Stby) return silent(true);
        { uint8_t reg[16]; if (cmd == 9) Csd(reg); else Cid(reg); Register(a, reg); }
        break;
    case 12:                                                // STOP_TRANSMISSION
        if (state_ != Data && state_ != Rcv) return silent(true);
        a.reply = Reply::R1b;
        a.r[0] = Status();
        if (state_ == Rcv) disk_.Flush();
        state_ = Tran;
        break;
    case 13:                                                // SEND_STATUS
        if (!addressed) return silent(false);
        if (state_ < Stby) return silent(true);
        a.r[0] = Status();
        break;
    case 15:                                                // GO_INACTIVE_STATE
        if (!addressed) return silent(false);
        state_ = Inactive;
        a.reply = Reply::None;
        break;
    case 16:                                                // SET_BLOCKLEN
        if (state_ != Tran) return silent(true);
        if (!HighCapacity() && arg != 512) errors_ |= kBlockLengthError;
        a.r[0] = Status();
        break;
    case 6: {                                               // SWITCH_FUNC
        if (state_ != Tran) return silent(true);
        a.r[0] = Status();
        // Six groups of functions; the card has function 0 in each, and function 1 (high speed) in group 1.
        bytes_.assign(64, 0);
        bytes_[0] = 0x00; bytes_[1] = 0xC8;                 // most current: 200 mA
        bool ok = true;
        uint8_t chosen[6];
        for (int g = 0; g < 6; g++) {
            const uint32_t want = (arg >> (4 * g)) & 0xFu;
            const uint32_t has = g == 0 ? 0x0003u : 0x0001u;
            const uint32_t now = g == 0 && highSpeed_ ? 1u : 0u;
            bytes_[size_t(12 - 2 * g)] = uint8_t(0x80u | (has >> 8));
            bytes_[size_t(13 - 2 * g)] = uint8_t(has);
            if (want == 0xFu) chosen[g] = uint8_t(now);
            else if (want < 16u && ((has >> want) & 1u)) chosen[g] = uint8_t(want);
            else { chosen[g] = 0xF; ok = false; }
        }
        bytes_[14] = uint8_t((chosen[5] << 4) | chosen[4]);
        bytes_[15] = uint8_t((chosen[3] << 4) | chosen[2]);
        bytes_[16] = uint8_t((chosen[1] << 4) | chosen[0]);
        if ((arg & 0x80000000u) && ok) highSpeed_ = chosen[0] == 1;
        a.data = Payload::Bytes;
        break;
    }
    case 17: case 18:                                       // READ_SINGLE_BLOCK / READ_MULTIPLE_BLOCK
        if (state_ != Tran) return silent(true);
        if (arg >= sectors_) { errors_ |= kOutOfRange; a.r[0] = Status(); break; }
        a.r[0] = Status();
        a.data = cmd == 17 ? Payload::ReadOne : Payload::ReadMany;
        if (cmd == 18) state_ = Data;                       // until STOP_TRANSMISSION
        break;
    case 24: case 25:                                       // WRITE_BLOCK / WRITE_MULTIPLE_BLOCK
        if (state_ != Tran) return silent(true);
        if (arg >= sectors_) { errors_ |= kOutOfRange; a.r[0] = Status(); break; }
        if (WriteProtected()) { errors_ |= kWpViolation; a.r[0] = Status(); break; }
        a.r[0] = Status();
        a.data = cmd == 24 ? Payload::WriteOne : Payload::WriteMany;
        written_ = 0;
        if (cmd == 25) state_ = Rcv;
        break;
    case 32: case 33:                                       // ERASE_WR_BLK_START / _END
        if (state_ != Tran) return silent(true);
        if (arg >= sectors_) errors_ |= kOutOfRange;
        else if (cmd == 32) eraseFrom_ = arg; else eraseTo_ = arg;
        a.r[0] = Status();
        break;
    case 38: {                                              // ERASE: the blocks read as zeros afterwards
        if (state_ != Tran) return silent(true);
        a.reply = Reply::R1b;
        if (eraseTo_ < eraseFrom_) errors_ |= kEraseParam;
        else if (WriteProtected()) errors_ |= kWpViolation;
        else {
            static const uint8_t kZeros[64 * 512] = {};
            for (uint64_t s = eraseFrom_; s <= eraseTo_; s += 64) disk_.Write(s, uint32_t(std::min<uint64_t>(64, uint64_t(eraseTo_) - s + 1)), kZeros);
        }
        a.r[0] = Status();
        break;
    }
    case 42:                                                // LOCK_UNLOCK: no lock (the data block is taken and ignored)
        if (state_ != Tran) return silent(true);
        a.r[0] = Status();
        break;
    default:                                                // among them CMD1 (MMC), CMD5 and CMD52 (SDIO), CMD23
        return silent(state_ != Idle);
    }
    appCmd_ = false;
    return a;
}

Emmc::Answer SdCard::Application(uint8_t cmd, uint32_t arg) {
    using Reply = Emmc::Reply;
    using Payload = Emmc::Data;
    Emmc::Answer a;
    if (cmd == 41) {                                        // SD_SEND_OP_COND
        if (state_ != Idle) { a.reply = Reply::Silent; return a; }
        a.reply = Reply::R3;
        a.r[0] = kVoltages;
        if (!(arg & 0x00FFFFFFu)) return a;                 // an inquiry: the voltages, and nothing starts
        if (!(arg & kVoltages)) { state_ = Inactive; return a; }
        // A high-capacity card starts only for a host that has said it knows such cards (and has asked for
        // the interface condition first); for any other it stays busy.
        if (HighCapacity() && (!(arg & 0x40000000u) || !ifCond_)) return a;
        a.r[0] = 0x80000000u | (HighCapacity() ? 0x40000000u : 0u) | kVoltages;
        state_ = Ready;
        return a;
    }
    if (state_ != Tran) { a.reply = Reply::Silent; return a; }
    a.r[0] = Status();
    switch (cmd) {
    case 6:                                                 // SET_BUS_WIDTH
        fourBit_ = (arg & 3u) == 2u;
        break;
    case 13:                                                // SD_STATUS
        bytes_.assign(64, 0);
        bytes_[0] = fourBit_ ? 0x80 : 0x00;
        bytes_[8] = 0x02;                                   // speed class 4
        bytes_[9] = 0x00;
        bytes_[10] = 0x90;                                  // allocation unit: 4 MiB
        bytes_[12] = 0x01;                                  // erase size: one unit
        a.data = Payload::Bytes;
        break;
    case 22:                                                // SEND_NUM_WR_BLOCKS
        bytes_ = { uint8_t(written_ >> 24), uint8_t(written_ >> 16), uint8_t(written_ >> 8), uint8_t(written_) };
        a.data = Payload::Bytes;
        break;
    case 23: case 42:                                       // SET_WR_BLK_ERASE_COUNT, SET_CLR_CARD_DETECT
        break;
    case 51:                                                // SEND_SCR: version 2.00, 1- and 4-bit bus, erased data is zeros
        bytes_ = { 0x02, 0x35, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
        a.data = Payload::Bytes;
        break;
    default: break;
    }
    return a;
}

} // namespace console
