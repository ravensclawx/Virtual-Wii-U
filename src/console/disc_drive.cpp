#include "console/disc_drive.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <openssl/evp.h>

namespace console {

namespace {
// AES-128 on whole blocks, CBC with the IV given (one block with a zero IV is plain AES).
void Aes(bool encrypt, const uint8_t* key, const uint8_t* iv, const uint8_t* in, uint8_t* out, int len) {
    EVP_CIPHER_CTX* c = EVP_CIPHER_CTX_new();
    int n = 0, f = 0;
    EVP_CipherInit_ex(c, EVP_aes_128_cbc(), nullptr, key, iv, encrypt ? 1 : 0);
    EVP_CIPHER_CTX_set_padding(c, 0);
    EVP_CipherUpdate(c, out, &n, in, len);
    EVP_CipherFinal_ex(c, out + n, &f);
    EVP_CIPHER_CTX_free(c);
}
const uint8_t kZero[16] = {};
} // namespace

DiscSlot& TheDiscSlot() { static DiscSlot s; return s; }
void DiscSlot::Insert(const std::string& f) { std::lock_guard<std::mutex> g(m_); file_ = f; change_++; }
void DiscSlot::Eject() { std::lock_guard<std::mutex> g(m_); if (!file_.empty()) { file_.clear(); change_++; } }
std::string DiscSlot::Current(uint32_t& change) { std::lock_guard<std::mutex> g(m_); change = change_; return file_; }

DiscDrive::~DiscDrive() { Close(); }

void DiscDrive::Close() {
    if (image_) std::fclose(image_);
    image_ = nullptr; index_.clear(); sectors_ = 0; wii_ = false;
}

bool DiscDrive::Open(const std::string& file) {
    Close();
    FILE* f = std::fopen(file.c_str(), "rb");
    if (!f) { std::printf("[ODD] cannot open the disc image %s\n", file.c_str()); return false; }
    auto le32 = [](const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; };
    uint8_t head[0x20] = {};
    std::fread(head, 1, sizeof head, f);
    uint64_t dataAt = 0, sectors = 0;
    std::vector<uint32_t> index;
    if (le32(head) == 0x30585557u && le32(head + 4) == 0x1099D02Eu) { // "WUX0": sector size, size of the disc, then the index
        const uint32_t size = le32(head + 8);
        const uint64_t whole = uint64_t(le32(head + 16)) | uint64_t(le32(head + 20)) << 32;
        if (size != 0x8000u && size != 0x800u) { std::printf("[ODD] the image has sectors of %u bytes: not taken\n", size); std::fclose(f); return false; }
        // The index is in the image's own sectors (32 KiB in every image seen described); the drive's are 2048.
        const uint64_t n = (whole + size - 1) / size;
        std::vector<uint8_t> raw(size_t(n) * 4);
        if (std::fread(raw.data(), 1, raw.size(), f) != raw.size()) { std::fclose(f); return false; }
        index.resize(size_t(n));
        for (size_t i = 0; i < index.size(); i++) index[i] = le32(&raw[i * 4]);
        dataAt = (0x20 + n * 4 + size - 1) / size * size;
        sectors = whole / 0x800u;
        imageSector_ = size;
    } else {
        fseeko(f, 0, SEEK_END);
        sectors = uint64_t(ftello(f)) / 0x800u;
        imageSector_ = 0x800;
    }
    image_ = f; index_ = std::move(index); dataAt_ = dataAt; sectors_ = sectors;
    // A Wii U disc starts with its product code, "WUP-".
    std::vector<uint8_t> first;
    const bool read = ReadSectors(0, 1, first);
    // A Wii disc has this word at 0x18 of its first sector. It carries its own keys: nothing beside it is needed.
    if (read && index_.empty() && first[0x18] == 0x5D && first[0x19] == 0x1C && first[0x1A] == 0x9E && first[0x1B] == 0xA3) {
        wii_ = true;
        std::printf("[ODD] a Wii disc is in the drive: %.6s, %llu sectors\n", reinterpret_cast<const char*>(first.data()), static_cast<unsigned long long>(sectors_));
        return true;
    }
    if (!read || std::memcmp(first.data(), "WUP-", 4) != 0) {
        std::printf("[ODD] %s is not the image of a Wii U or Wii disc\n", file.c_str());
        Close();
        return false;
    }
    // The disc's key.
    bool key = false;
    const size_t dot = file.find_last_of('.'), slash = file.find_last_of('/');
    for (const std::string& k : { file.substr(0, dot) + ".key", file.substr(0, slash + 1) + "game.key" }) {
        if (FILE* kf = std::fopen(k.c_str(), "rb")) {
            // Sixteen bytes, or the same written as 32 hexadecimal digits (spaces and line ends between are ignored).
            uint8_t raw[128];
            const size_t n = std::fread(raw, 1, sizeof raw, kf);
            std::fclose(kf);
            int digits = 0;
            bool text = n > 16;
            for (size_t i = 0; i < n && text; i++) {
                const int c = raw[i];
                const int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
                if (v < 0) { text = c == ' ' || c == '\r' || c == '\n' || c == '\t'; continue; }
                if (digits >= 32) { text = false; break; }
                discKey_[size_t(digits / 2)] = uint8_t(digits % 2 ? (discKey_[size_t(digits / 2)] | v) : v << 4);
                digits++;
            }
            if (text && digits == 32) key = true;
            else if (n == 16) { std::memcpy(discKey_.data(), raw, 16); key = true; }
            if (key) break;
        }
    }
    if (!key) { std::printf("[ODD] no key file for the disc (its name with .key, or game.key: 16 bytes, or 32 hexadecimal digits)\n"); Close(); return false; }
    std::printf("[ODD] a disc is in the drive: %.10s, %llu sectors\n", reinterpret_cast<const char*>(first.data()), static_cast<unsigned long long>(sectors_));
    return true;
}

bool DiscDrive::ReadSectors(uint64_t first, uint32_t count, std::vector<uint8_t>& to) {
    to.assign(size_t(count) * 0x800u, 0);
    if (!image_ || first + count > sectors_) return false;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t at = (first + i) * 0x800u;
        if (!index_.empty()) {
            const uint64_t big = at / imageSector_;
            if (big >= index_.size()) return false;
            at = dataAt_ + uint64_t(index_[size_t(big)]) * imageSector_ + at % imageSector_;
        }
        if (fseeko(image_, off_t(at), SEEK_SET) != 0 || std::fread(&to[size_t(i) * 0x800u], 1, 0x800, image_) != 0x800) return false;
    }
    return true;
}

bool DiscDrive::ReadBytes(uint64_t at, uint32_t size, std::vector<uint8_t>& to) {
    if (!image_ || at + size > sectors_ * 0x800u || size > (64u << 20)) return false;
    to.assign(size, 0);
    return fseeko(image_, off_t(at), SEEK_SET) == 0 && std::fread(to.data(), 1, size, image_) == size;
}

bool DiscDrive::SlotChanged() {
    uint32_t change = 0;
    const std::string file = TheDiscSlot().Current(change);
    if (change == slotChange_) return false;
    slotChange_ = change;
    const bool was = image_ != nullptr;
    if (file.empty()) { Close(); if (was) std::printf("[ODD] the disc is out\n"); return false; }
    return Open(file);
}

void DiscDrive::PairWith(const uint8_t* otp, const uint8_t* seeprom) {
    Aes(false, otp + 0xA0, kZero, seeprom + 0x80, key_.data(), 16);
    for (int i = 0; i < 16; i++) random_ = random_ * 6364136223846793005ull + key_[size_t(i)] + 1442695040888963407ull;
}

void DiscDrive::Random(uint8_t* to, int n) {
    for (int i = 0; i < n; i++) {
        random_ = random_ * 6364136223846793005ull + 1442695040888963407ull;
        to[i] = uint8_t(random_ >> 56);
    }
}

DiscDrive::Answer DiscDrive::Fail(uint32_t sense) {
    sense_ = sense;
    Answer a;
    a.status = 0x51;                         // DRDY | DSC | ERR
    a.error = uint8_t((sense >> 16) << 4);   // the sense key
    return a;
}

DiscDrive::Answer DiscDrive::Command(const Request& rq) {
    Answer a;
    auto give = [&](std::vector<uint8_t> d, size_t size) { d.resize(std::min<size_t>(size, rq.room)); a.data = std::move(d); };
    if (rq.ata == 0xA1) { // IDENTIFY PACKET DEVICE: a removable ATAPI device with 12-byte packets
        give({ 0xC0, 0x85 }, 512);
        return a;
    }
    if (rq.ata != 0xA0) { a.status = 0x51; a.error = 0x04; return a; } // aborted
    const uint8_t op = rq.cdb[0], sub = rq.cdb[1];
    const uint32_t kNoDisc = 0x023A00;
    switch (op) {
    case 0x03: { // request sense
        std::vector<uint8_t> s(32, 0);
        s[0] = 0x70; s[2] = uint8_t(sense_ >> 16); s[7] = 24; s[12] = uint8_t(sense_ >> 8); s[13] = uint8_t(sense_);
        if (image_) s[18] = wii_ ? 2 : 1; // ready: a Wii U disc, or a Wii disc
        else s[20] = 1;        // no disc
        sense_ = 0;
        give(std::move(s), 32);
        return a;
    }
    case 0xF5: // inquiry: vendor 0, device 4 (retail drive with disc key), released 2012-07-07
        give({ 0x00, 0x02, 0x00, 0x04, 0x20, 0x12, 0x07, 0x07 }, 32);
        return a;
    case 0xF1: // the proof of the shared key
        switch (sub) {
        case 0:
            Random(challenge_.data(), 32);
            hostProven_ = false;
            give(std::vector<uint8_t>(challenge_.begin(), challenge_.end()), 32);
            return a;
        case 1: {
            uint8_t enc[32];
            Aes(true, key_.data(), kZero, challenge_.data(), enc, 32);
            hostProven_ = rq.out.size() >= 16 && std::memcmp(rq.out.data(), enc + 16, 16) == 0;
            if (!hostProven_) return Fail(0x052600);
            std::printf("[ODD] the console proved it holds the drive's key\n");
            return a;
        }
        case 2: {
            if (!hostProven_) return Fail(0x052600);
            Random(driveRandom_.data(), 16);
            std::vector<uint8_t> d(driveRandom_.begin(), driveRandom_.end());
            give(std::move(d), 32);
            return a;
        }
        case 3: {
            if (!hostProven_ || rq.out.size() < 16) return Fail(0x052600);
            Block h, d;
            Aes(true, key_.data(), kZero, rq.out.data(), h.data(), 16);
            Aes(true, key_.data(), kZero, driveRandom_.data(), d.data(), 16);
            for (size_t i = 0; i < 16; i++) session_[i] = h[i] ^ d[i];
            return a;
        }
        default: return Fail(0x052400);
        }
    case 0xF2: // start, stop, load, eject, clean: nothing to turn
    case 0xF6: // mode
    case 0xFB: // cache and error-correction set-up
        return a;
    case 0xF4: // test unit ready
        if (!image_) return Fail(kNoDisc);
        return a;
    case 0xF3: { // read: what (0 the disc's sectors, 1 its key, 2 its serial ID), where, how many sectors
        if (!image_) return Fail(kNoDisc);
        const uint32_t lba = uint32_t(rq.cdb[4]) << 24 | uint32_t(rq.cdb[5]) << 16 | uint32_t(rq.cdb[6]) << 8 | rq.cdb[7];
        const uint32_t blocks = uint32_t(rq.cdb[8]) << 24 | uint32_t(rq.cdb[9]) << 16 | uint32_t(rq.cdb[10]) << 8 | rq.cdb[11];
        std::vector<uint8_t> d;
        if (sub == 0) {
            if (!ReadSectors(lba, blocks, d)) return Fail(0x052100); // address out of range
        } else {
            d.assign(32, 0);
            // 1: the media title key (odm_methods_mtk.c, IOSU imports the first 16 bytes); 2: the disc's serial ID (zeros here).
            if (sub == 1) std::memcpy(d.data(), discKey_.data(), 16);
        }
        d.resize(std::min<size_t>(d.size(), rq.room) & ~size_t(15));
        // Everything read goes to the console under the session key, each answer a chain of its own.
        if (!d.empty()) { std::vector<uint8_t> e(d.size()); Aes(true, session_.data(), kZero, d.data(), e.data(), int(d.size())); d.swap(e); }
        a.data = std::move(d);
        return a;
    }
    case 0xE8: { // a Wii disc's read, as the Wii's drive takes it (A8): where in units of four bytes, how many bytes.
        // Byte 3 is 0x40 for the read of the disc's ID. ASSUMPTION: the data goes as it is on the disc, not under
        // the session key (IOSU finds the disc's ID in it).
        if (!image_) return Fail(kNoDisc);
        if (!wii_) return Fail(0x052000);
        const uint64_t at = uint64_t(uint32_t(rq.cdb[4]) << 24 | uint32_t(rq.cdb[5]) << 16 | uint32_t(rq.cdb[6]) << 8 | rq.cdb[7]) << 2;
        const uint32_t size = uint32_t(rq.cdb[8]) << 24 | uint32_t(rq.cdb[9]) << 16 | uint32_t(rq.cdb[10]) << 8 | rq.cdb[11];
        std::vector<uint8_t> d;
        if (!ReadBytes(at, size, d)) return Fail(0x052100);
        give(std::move(d), size);
        return a;
    }
    case 0xDA: // a Wii disc's burst cutting area, 64 bytes. ASSUMPTION: zeros (no image holds it).
        if (!image_) return Fail(kNoDisc);
        if (!wii_) return Fail(0x052000);
        give(std::vector<uint8_t>(64, 0), 64);
        return a;
    case 0xED: { // sent by IOSU after each read of a Wii disc: it takes 32 bytes and anything else is the "problem with
        // the disc drive" screen (IOSU 0x107bea80). ASSUMPTION: the bytes are the sense data of that read, laid out as
        // request sense gives them; IOSU's read (0x1073b4c8) keeps them without looking inside.
        if (!image_) return Fail(kNoDisc);
        std::vector<uint8_t> s(32, 0);
        s[0] = 0x70; s[2] = uint8_t(sense_ >> 16); s[7] = 24; s[12] = uint8_t(sense_ >> 8); s[13] = uint8_t(sense_);
        give(std::move(s), 32);
        return a;
    }
    case 0xE0: // the Wii-style error number of the last failure: 02/3A/00 again
        give({ 0x00, 0x02, 0x3A, 0x00 }, 4);
        return a;
    default:
        return Fail(0x052000); // invalid command
    }
}

} // namespace console
