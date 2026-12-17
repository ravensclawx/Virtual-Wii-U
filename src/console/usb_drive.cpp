#include "console/usb_drive.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace console {

namespace {

constexpr uint32_t kCbwSignature = 0x43425355u;   // "USBC"
constexpr uint32_t kCswSignature = 0x53425355u;   // "USBS"
// The largest transfer one command may ask for (READ/WRITE (10) reach 65535 sectors: just under this).
constexpr uint64_t kMostSectors = 0x10000u;

// Made-up identity (see usb_drive.h).
const char* const kStrings[] = { "", "Virtual Wii U", "USB Drive", "VWUU00000001" };

uint32_t Be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
uint64_t Be64(const uint8_t* p) { return (uint64_t(Be32(p)) << 32) | Be32(p + 4); }
uint32_t Le32(const uint8_t* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24); }
void PutBe32(uint8_t* p, uint32_t v) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }
void PutLe32(uint8_t* p, uint32_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24); }
void PutText(uint8_t* p, const char* text, size_t width) {
    const size_t n = std::min(std::strlen(text), width);
    std::memset(p, ' ', width);
    std::memcpy(p, text, n);
}

} // namespace

UsbDrive::UsbDrive() {
    device_ = {
        18, 1, 0x00, 0x02,          // USB 2.0
        0, 0, 0, 64,                // class in the interface; 64-byte control packets
        0x09, 0x12, 0x01, 0x00,     // vendor 0x1209, product 0x0001: made up
        0x00, 0x01,                 // device release 1.00
        1, 2, 3,                    // manufacturer, product, serial number strings
        1,                          // one configuration
    };
    config_ = {
        9, 2, 32, 0, 1, 1, 0, 0x80, 250,    // one interface, bus powered, 500 mA
        9, 4, 0, 0, 2, 0x08, 0x06, 0x50, 0, // mass storage, SCSI transparent command set, bulk-only transport
        7, 5, 0x81, 0x02, 0x00, 0x02, 0,    // bulk IN, 512-byte packets
        7, 5, 0x02, 0x02, 0x00, 0x02, 0,    // bulk OUT, 512-byte packets
    };
}

bool UsbDrive::Open(const std::string& imageFile) {
    if (!disk_.Open(imageFile)) return false;
    ResetTransport();
    sense_[0] = sense_[1] = sense_[2] = 0;
    return true;
}

void UsbDrive::Close() {
    disk_.Close();
    ResetTransport();
}

std::vector<uint8_t> UsbDrive::StringDescriptor(uint8_t index) const {
    if (index == 0 || index >= sizeof kStrings / sizeof kStrings[0]) return {};
    const char* s = kStrings[index];
    std::vector<uint8_t> d = { uint8_t(2 + 2 * std::strlen(s)), 3 };
    for (; *s; s++) { d.push_back(uint8_t(*s)); d.push_back(0); }
    return d;
}

int UsbDrive::ClassRequest(const uint8_t setup[8], std::vector<uint8_t>& data) {
    if ((setup[0] & 0x7F) == 0x21) {                       // class request to the interface
        if (setup[1] == 0xFE) { data.assign({ 0 }); return 1; }       // Get Max LUN: one unit
        if (setup[1] == 0xFF) { ResetTransport(); return 0; }         // Bulk-Only Mass Storage Reset
    }
    return kStall;
}

void UsbDrive::ResetTransport() {
    phase_ = Phase::Command;
    dataIn_.clear(); dataOut_.clear();
    sent_ = 0; residue_ = 0; lastShort_ = false;
}

int UsbDrive::Out(int ep, const uint8_t* buf, int len) {
    if (ep != 2) return kStall;
    switch (phase_) {
    case Phase::Command:
        TakeCommand(buf, len);
        return phase_ == Phase::Broken ? int(kStall) : len;
    case Phase::DataOut: {
        dataOut_.insert(dataOut_.end(), buf, buf + len);
        if (dataOut_.size() >= hostLength_) {
            dataOut_.resize(hostLength_);
            std::vector<uint8_t> none;
            const int status = Scsi(cdb_, cdbLen_, dataOut_, none);
            Finish(status, status == 0 ? hostLength_ : 0);
        }
        return len;
    }
    case Phase::Broken: return kStall;
    default: return len;        // the host sends while the drive has something to say: taken and dropped
    }
}

int UsbDrive::In(int ep, uint8_t* buf, int maxLen) {
    if (ep != 0x81) return kStall;
    if (phase_ == Phase::Broken) return kStall;
    if (phase_ == Phase::DataIn) {
        const uint32_t left = uint32_t(dataIn_.size()) - sent_;
        if (left) {
            const int n = int(std::min<uint32_t>(left, uint32_t(maxLen)));
            std::memcpy(buf, dataIn_.data() + sent_, size_t(n));
            sent_ += uint32_t(n);
            lastShort_ = n < maxLen || (n % 512) != 0;
            if (sent_ == dataIn_.size() && (sent_ == hostLength_ || lastShort_)) phase_ = Phase::Status;
            return n;
        }
        // Less to send than the host made room for, and it has not seen a short packet yet: an empty one.
        phase_ = Phase::Status;
        return 0;
    }
    if (phase_ == Phase::Status) {
        if (maxLen < 13) return kStall;
        PutLe32(buf, kCswSignature);
        PutLe32(buf + 4, tag_);
        PutLe32(buf + 8, residue_);
        buf[12] = status_;
        phase_ = Phase::Command;
        return 13;
    }
    return kNak;                // no command yet (or the host's data is still coming)
}

void UsbDrive::TakeCommand(const uint8_t* cbw, int len) {
    // A wrapper that is not valid: the drive stalls both pipes until the host resets the transport (6.6.1).
    if (len != 31 || Le32(cbw) != kCbwSignature || cbw[13] != 0 || cbw[14] < 1 || cbw[14] > 16) {
        std::printf("[USBDRIVE] not a command wrapper (%d bytes)\n", len);
        phase_ = Phase::Broken;
        return;
    }
    tag_ = Le32(cbw + 4);
    hostLength_ = Le32(cbw + 8);
    const bool toHost = (cbw[12] & 0x80) != 0;
    cdbLen_ = cbw[14];
    std::memset(cdb_, 0, sizeof cdb_);
    std::memcpy(cdb_, cbw + 15, size_t(cdbLen_));
    dataIn_.clear(); dataOut_.clear();
    sent_ = 0; lastShort_ = false;
    if (!toHost && hostLength_) {
        if (hostLength_ > kMostSectors * 512u) { phase_ = Phase::Broken; return; }
        dataOut_.reserve(hostLength_);
        phase_ = Phase::DataOut;
        return;
    }
    const int status = Scsi(cdb_, cdbLen_, dataOut_, dataIn_);
    if (status != 0) dataIn_.clear();
    if (dataIn_.size() > hostLength_) dataIn_.resize(hostLength_);
    Finish(status, uint32_t(dataIn_.size()));
    if (hostLength_) phase_ = Phase::DataIn;
}

void UsbDrive::Finish(int status, uint32_t done) {
    status_ = uint8_t(status);
    residue_ = hostLength_ - done;
    phase_ = Phase::Status;
}

int UsbDrive::Scsi(const uint8_t* cdb, int cdbLen, const std::vector<uint8_t>& out, std::vector<uint8_t>& in) {
    (void)cdbLen;
    const uint8_t op = cdb[0];
    if (traceCommands || !seen_[op]) {
        std::printf("[USBDRIVE] command %02x:", op);
        for (int i = 1; i < cdbLen; i++) std::printf(" %02x", cdb[i]);
        std::printf("%s\n", seen_[op] ? "" : "  (first of its kind)");
        seen_[op] = true;
    }
    // What went wrong with the command before is kept only until the next command (REQUEST SENSE reads it).
    if (op != 0x03) sense_[0] = sense_[1] = sense_[2] = 0;

    uint64_t lba = 0; uint32_t count = 0;
    auto range = [&]() -> bool { return lba <= disk_.Sectors() && count <= disk_.Sectors() - lba && count <= kMostSectors; };
    auto read = [&]() -> int {
        if (!range()) return Fail(5, 0x21);                         // logical block address out of range
        in.resize(size_t(count) * 512u);
        if (count && !disk_.Read(lba, count, in.data())) { in.clear(); return Fail(3, 0x11); }   // unrecovered read error
        return 0;
    };
    auto write = [&]() -> int {
        if (disk_.ReadOnly()) return Fail(7, 0x27);                 // write protected
        if (!range()) return Fail(5, 0x21);
        if (out.size() < size_t(count) * 512u) return Fail(5, 0x24);
        if (count && !disk_.Write(lba, count, out.data())) return Fail(3, 0x0C);                 // write error
        return 0;
    };

    switch (op) {
    case 0x00: return 0;                                            // TEST UNIT READY
    case 0x03: {                                                    // REQUEST SENSE: fixed format
        in.assign(18, 0);
        in[0] = 0x70; in[2] = sense_[0]; in[7] = 10; in[12] = sense_[1]; in[13] = sense_[2];
        if (cdb[4] < in.size()) in.resize(cdb[4]);
        sense_[0] = sense_[1] = sense_[2] = 0;
        return 0;
    }
    case 0x12: {                                                    // INQUIRY
        const uint32_t room = (uint32_t(cdb[3]) << 8) | cdb[4];
        if (cdb[1] & 1) {                                           // vital product data
            if (cdb[2] == 0x00) in = { 0, 0x00, 0, 2, 0x00, 0x80 };
            else if (cdb[2] == 0x80) { in = { 0, 0x80, 0, 12 }; in.resize(16); PutText(&in[4], kStrings[3], 12); }
            else return Fail(5, 0x24);                              // invalid field in the command
        } else {
            if (cdb[2]) return Fail(5, 0x24);
            in.assign(36, 0);
            in[0] = 0x00;       // a disk
            in[1] = 0x00;       // not removable
            in[2] = 0x06;       // SPC-4
            in[3] = 0x02;       // response format 2
            in[4] = 31;         // bytes that follow
            PutText(&in[8], "VWiiU   ", 8);
            PutText(&in[16], kStrings[2], 16);
            PutText(&in[32], "1.00", 4);
        }
        if (room < in.size()) in.resize(room);
        return 0;
    }
    case 0x1A: case 0x5A: {                                         // MODE SENSE (6) / (10)
        const uint8_t page = cdb[2] & 0x3F;
        if (page != 0x3F && page != 0x08) return Fail(5, 0x24);
        const uint8_t wp = disk_.ReadOnly() ? 0x80 : 0x00;
        if (op == 0x1A) in = { 0, 0, wp, 0 };
        else in = { 0, 0, 0, wp, 0, 0, 0, 0 };
        // The caching page: the write cache is on, read-ahead is not switched off.
        static const uint8_t kCaching[20] = { 0x08, 0x12, 0x04 };
        in.insert(in.end(), kCaching, kCaching + sizeof kCaching);
        if (op == 0x1A) in[0] = uint8_t(in.size() - 1);
        else { in[0] = uint8_t((in.size() - 2) >> 8); in[1] = uint8_t(in.size() - 2); }
        const uint32_t room = op == 0x1A ? cdb[4] : (uint32_t(cdb[7]) << 8) | cdb[8];
        if (room < in.size()) in.resize(room);
        return 0;
    }
    case 0x1B: return 0;                                            // START STOP UNIT: always spun up
    case 0x1E: return 0;                                            // PREVENT ALLOW MEDIUM REMOVAL
    case 0x23: {                                                    // READ FORMAT CAPACITIES
        in.assign(12, 0);
        in[3] = 8;
        PutBe32(&in[4], uint32_t(std::min<uint64_t>(disk_.Sectors(), 0xFFFFFFFFu)));
        in[8] = 0x02;           // formatted medium
        in[10] = 0x02;          // 512-byte sectors
        const uint32_t room = (uint32_t(cdb[7]) << 8) | cdb[8];
        if (room < in.size()) in.resize(room);
        return 0;
    }
    case 0x25: {                                                    // READ CAPACITY (10)
        in.assign(8, 0);
        PutBe32(&in[0], disk_.Sectors() > 0xFFFFFFFFull ? 0xFFFFFFFFu : uint32_t(disk_.Sectors() - 1));
        PutBe32(&in[4], 512);
        return 0;
    }
    case 0x9E: {                                                    // SERVICE ACTION IN (16)
        if ((cdb[1] & 0x1F) != 0x10) return Fail(5, 0x24);
        in.assign(32, 0);                                           // READ CAPACITY (16)
        PutBe32(&in[0], uint32_t((disk_.Sectors() - 1) >> 32));
        PutBe32(&in[4], uint32_t(disk_.Sectors() - 1));
        PutBe32(&in[8], 512);
        const uint32_t room = Be32(cdb + 10);
        if (room < in.size()) in.resize(room);
        return 0;
    }
    case 0x28: lba = Be32(cdb + 2); count = (uint32_t(cdb[7]) << 8) | cdb[8]; return read();     // READ (10)
    case 0xA8: lba = Be32(cdb + 2); count = Be32(cdb + 6); return read();                        // READ (12)
    case 0x88: lba = Be64(cdb + 2); count = Be32(cdb + 10); return read();                       // READ (16)
    case 0x2A: lba = Be32(cdb + 2); count = (uint32_t(cdb[7]) << 8) | cdb[8]; return write();    // WRITE (10)
    case 0xAA: lba = Be32(cdb + 2); count = Be32(cdb + 6); return write();                       // WRITE (12)
    case 0x8A: lba = Be64(cdb + 2); count = Be32(cdb + 10); return write();                      // WRITE (16)
    case 0x2F:                                                      // VERIFY (10): the medium never fails
        lba = Be32(cdb + 2); count = (uint32_t(cdb[7]) << 8) | cdb[8];
        return range() ? 0 : Fail(5, 0x21);
    case 0x35: case 0x91: disk_.Flush(); return 0;                  // SYNCHRONIZE CACHE (10) / (16)
    case 0xA0: {                                                    // REPORT LUNS: unit 0 alone
        in.assign(16, 0);
        in[3] = 8;
        const uint32_t room = Be32(cdb + 6);
        if (room < in.size()) in.resize(room);
        return 0;
    }
    default:
        return Fail(5, 0x20);                                       // invalid command operation code
    }
}

} // namespace console
