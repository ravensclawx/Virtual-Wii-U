#pragma once
#include <array>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace console {

// The optical disc drive: an ATAPI device on the one port of Latte's AHCI controller (latte/ahci.h), with one
// more wire to Latte: the "cover" signal that says whether a disc is in (latte.cpp, register 0x0D006004).
//
// STAND-IN: the drive runs its own firmware, which is not in any dump; this is its behaviour as IOSU's drive
// code (the ODM, in the FS process) expects it, read from that code:
//   03          request sense, 32 bytes. Bytes 2, 12, 13 are the usual key and codes of the last failure;
//               bytes 18..21 are the drive's own report on the disc: [20] 0 ready ([18] 1 = Wii U disc,
//               2 = Wii disc), 1 no disc, 2 not ready yet, 3 cleaning disc, 4 motor stopped.
//   F5          inquiry, 32 bytes: vendor 0, device 4 (a retail drive), release date in BCD.
//   F1 00..03   the drive and the console prove to each other that they hold the same key, and make a key
//               for the session (below).
//   F2 nn       start, stop, load, eject; F4 test unit ready; F6, FB set-up commands.
//   F3 ...      reads; they need a disc.
//   E8, DA, ED  a Wii disc: E8 is the Wii drive's read (A8) as a packet (byte 3 0x40: the disc's ID; bytes 4..7
//               where, in units of four bytes; bytes 8..11 how many bytes), its data not under the session key;
//               DA the burst cutting area (64 bytes); ED 32 bytes after each read (IOSU 0x1073b4c8, 0x107bea80).
// The key: every console is paired with its drive. The console keeps the drive key in its SEEPROM (0x80,
// encrypted with a key in its OTP at 0xA0); the drive has its own copy, which this model takes from there.
// The exchange (IOSU 0x10739bf0): the drive gives 32 bytes A; the console answers with the last block of
// AES-CBC(key, A) so the drive knows it; the drive gives 16 random bytes D, the console 16 random bytes H;
// the session key is AES(key, H) xor AES(key, D), and the drive encrypts what it reads from the disc with it.
// ASSUMPTIONS: what the drive answers to a wrong proof (here: check condition, 05/26/00) and its sense key
// with no disc (02/3A/00) are not known from a real drive.
//
//
// A disc is an image file of a Wii U disc as the drive reads it, sector by sector (2048 bytes), still in the
// disc's own encryption: the whole disc as one file (.wud), or the same with repeated sectors left out (.wux).
// The disc's key, which the real drive reads from a part of the disc no image holds, comes from a file beside
// it (the image's name with .key, or game.key: 16 bytes, or 32 hexadecimal digits).
// Seen working: a retail .wux image accepted by the Wii U Menu and launched into the title. ASSUMPTIONS in it:
// the drive is ready at once; the disc's serial number is zeros; the EJECT button works the drive directly
// (IOSU sends no eject command for it).
// A Wii disc is a plain image of the whole disc (.iso), told by the word 0x5D1C9EA3 at 0x18; it needs no key file.
// Seen with a made-up, unsigned image: IOSU reads its ID and header and the Wii U Menu shows the Wii disc icon; in Wii
// mode (latte.cpp, WriteWiiDi) IOS reads the ID, the partition table, the region block and the ticket, and the Disc
// Channel then says "Unable to read the disc", as it must for a ticket Nintendo did not sign. NOT SEEN: a real Wii
// disc. ASSUMPTIONS: the burst cutting area is zeros; what ED's 32 bytes hold (sense data here).
struct DiscSlot;
DiscSlot& TheDiscSlot();
// What the person does at the slot, from the host's side at any time: a disc pushed in, or EJECT.
struct DiscSlot {
    void Insert(const std::string& imageFile);
    void Eject();
    std::string Current(uint32_t& change);
private:
    std::mutex m_;
    std::string file_;
    uint32_t change_ = 0;
};

class DiscDrive {
public:
    struct Request {
        uint8_t ata = 0;               // the ATA command (0xA0: a packet command, 0xA1: identify)
        uint8_t cdb[16] = {};          // the packet
        std::vector<uint8_t> out;      // data the host sends with it
        uint32_t room = 0;             // room the host has for data from the drive
    };
    struct Answer {
        uint8_t status = 0x50;         // DRDY | DSC
        uint8_t error = 0x00;
        std::vector<uint8_t> data;     // sent to the host
    };
    Answer Command(const Request& request);

    // The drive's copy of the key it shares with its console, from the console's key stores.
    void PairWith(const uint8_t* otp, const uint8_t* seeprom);
    // The cover signal: true while a disc is in the drive.
    bool DiscIn() const { return image_ != nullptr; }
    // Key, code and qualifier of the last failure (what request sense would give).
    uint32_t LastSense() const { return sense_; }
    // Looks at the slot. True once when a disc has just gone in (the drive then signals the console).
    bool SlotChanged();
    ~DiscDrive();

private:
    using Block = std::array<uint8_t, 16>;
    Block key_{}, session_{};
    std::array<uint8_t, 32> challenge_{};
    Block driveRandom_{};
    bool hostProven_ = false;
    uint32_t sense_ = 0;               // key << 16 | code << 8 | qualifier of the last failure
    uint64_t random_ = 0x9E3779B97F4A7C15ull;
    // The disc
    FILE* image_ = nullptr;
    bool wii_ = false;                  // the disc is a Wii disc
    uint32_t slotChange_ = 0;
    uint64_t sectors_ = 0;
    std::vector<uint32_t> index_;       // .wux: which stored sector each sector of the disc is
    uint32_t imageSector_ = 0x800;      // the image file's own sector size
    uint64_t dataAt_ = 0;               // .wux: where the stored sectors start
    Block discKey_{};
    bool Open(const std::string& file);
    void Close();
    bool ReadSectors(uint64_t first, uint32_t count, std::vector<uint8_t>& to);
    bool ReadBytes(uint64_t at, uint32_t size, std::vector<uint8_t>& to);   // a Wii disc (a plain image)
    void Random(uint8_t* to, int n);
    Answer Fail(uint32_t sense);
};

} // namespace console
