#include "provision/otp_seeprom.h"
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <algorithm>
#include <cstring>
#include <fstream>

namespace provision {

namespace {

uint16_t GetBe16(const uint8_t* p) { return uint16_t((uint16_t(p[0]) << 8) | uint16_t(p[1])); }
uint32_t GetBe32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
void PutBe16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
void PutBe32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}

std::string ReadAsciiField(const uint8_t* p, size_t maxLen) {
    size_t n = 0;
    while (n < maxLen && p[n] != 0 && p[n] >= 0x20 && p[n] <= 0x7E) n++;
    return std::string(reinterpret_cast<const char*>(p), n);
}

Region RegionFromProductArea(uint32_t area) {
    if (area == 1) return Region::JPN;
    if (area == 4) return Region::EUR;
    return Region::USA;
}

uint32_t Crc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1u));
    }
    return ~crc;
}

void Aes128CbcEncrypt(const uint8_t key[16], const uint8_t* in, uint8_t* out, size_t len) {
    static const uint8_t kZeroIv[16] = {};
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    int outl = 0, finl = 0;
    EVP_EncryptInit_ex(ctx, EVP_aes_128_cbc(), nullptr, key, kZeroIv);
    EVP_CIPHER_CTX_set_padding(ctx, 0);
    EVP_EncryptUpdate(ctx, out, &outl, in, static_cast<int>(len));
    EVP_EncryptFinal_ex(ctx, out + outl, &finl);
    EVP_CIPHER_CTX_free(ctx);
}

void FillRandom(uint8_t* dst, size_t n) {
    RAND_bytes(dst, static_cast<int>(n));
}

} // namespace

VirtualConsoleIdentity GenerateConsoleIdentity(Region region, const SystemKeys& keys) {
    VirtualConsoleIdentity id;
    auto& otp = id.otp;
    auto& seep = id.seeprom;

    if (region == Region::JPN) {
        id.productArea = 1; id.gameRegion = 1; id.ntscPal = "NTSC";
        id.countryCode = "EU"; id.countryCodeRev = 24;
        id.codeId = "FJ"; id.serialId = "100000001"; id.modelNumber = "WUP-101(01)";
    } else if (region == Region::EUR) {
        id.productArea = 4; id.gameRegion = 4; id.ntscPal = "PAL";
        id.countryCode = "EU"; id.countryCodeRev = 24;
        id.codeId = "FE"; id.serialId = "100000001"; id.modelNumber = "WUP-101(03)";
    } else {
        id.productArea = 2; id.gameRegion = 2; id.ntscPal = "NTSC";
        id.countryCode = "Q2"; id.countryCodeRev = 7;
        id.codeId = "FW"; id.serialId = "100000001"; id.modelNumber = "WUP-101(02)";
    }

    // ---- OTP (0x400 bytes, big-endian)
    // Bank 0 (vWii / Wii)
    FillRandom(&otp[0x000], 20);                     // wii_boot1_hash
    FillRandom(&otp[0x014], 16);                     // wii_common_key (unused offline)
    FillRandom(&otp[0x024], 4);                      // wii_ng_id
    FillRandom(&otp[0x028], 28);                     // wii_ng_priv
    FillRandom(&otp[0x044], 20);                     // wii_nand_hmac (SLCCMPT HMAC)
    FillRandom(&otp[0x058], 16);                     // wii_nand_key  (SLCCMPT AES)
    FillRandom(&otp[0x068], 16);                     // wii_rng_key
    PutBe32(&otp[0x078], 0x33D30000u);
    PutBe32(&otp[0x07C], 0x00000000u);

    // Bank 1 (Wii U)
    PutBe32(&otp[0x080], 0x90000000u);               // security_level (retail)
    PutBe32(&otp[0x084], 0x00000000u);               // iostrength_flag
    PutBe32(&otp[0x088], 0x00000000u);               // seeprom_pulse
    PutBe32(&otp[0x08C], 0x00010000u);               // unk1
    std::memcpy(&otp[0x090], keys.starbuckAncastKey.data(), 16);
    FillRandom(&otp[0x0A0], 16);                     // seeprom_key
    FillRandom(&otp[0x0B0], 32);
    std::memcpy(&otp[0x0D0], keys.vwiiCommonKey.data(), 16); // vwii_common_key (decrypts vWii NUS tickets)
    std::memcpy(&otp[0x0E0], keys.commonKey.data(), 16);
    FillRandom(&otp[0x0F0], 16);

    // Bank 2 (Wii U)
    FillRandom(&otp[0x100], 0x80);                   // xor/rng/nand_key (0x170)
    if (keys.hasSslRsa) {
        std::memcpy(&otp[0x120], keys.sslRsaKey.data(), 16); // global SSL RSA key (decrypts ccerts/*.aes)
    }

    // Bank 3 (Wii U)
    FillRandom(&otp[0x180], 0x80);                   // emmc_key (0x180), drh_key (0x1A0), nand_hmac (0x1E0)

    // Bank 4 (Wii U)
    FillRandom(&otp[0x200], 0x80);

    // Bank 7 (Misc)
    FillRandom(&otp[0x380], 0x40);
    std::memcpy(&otp[0x3F0], "517UV014", 8);
    PutBe32(&otp[0x3FC], 0x000000E1u);               // jtag_status

    std::memcpy(id.slcKey.data(), &otp[0x170], 16);
    std::memcpy(id.slcHmac.data(), &otp[0x1E0], 20);
    std::memcpy(id.slccmptKey.data(), &otp[0x058], 16);
    std::memcpy(id.slccmptHmac.data(), &otp[0x044], 20);
    std::memcpy(id.mlcKey.data(), &otp[0x180], 16);

    // ---- SEEPROM (0x200 bytes, big-endian)
    FillRandom(&seep[0x012], 8);                     // rng_seed
    PutBe32(&seep[0x020], 0x70010201u);              // ppc_pvr (Espresso)
    std::memcpy(&seep[0x024], "CN2716", 6);          // ascii_tag1

    // BoardConfig (bc_crc32 at 0x38, bc_size at 0x3C, bc at 0x3E)
    PutBe16(&seep[0x03C], 0x0024u);
    static constexpr uint16_t kBcWords[15] = {
        0x0004, 0x404D, 0x4346, 0x000C, 0x4E31, 0x0800, 0x0002, 0x0005,
        0x0002, 0x0001, 0x5521, 0x0000, 0x00F8, 0x0003, 0x0001
    };
    for (int i = 0; i < 15; i++) PutBe16(&seep[0x03E + i * 2], kBcWords[i]);
    PutBe32(&seep[0x05C], 0x00000000u);              // device_presence
    PutBe32(&seep[0x038], Crc32(&seep[0x03C], 0x20));

    // Keys: drive_key at 0x80 (already encrypted with otp.seeprom_key), external_key at 0xB0
    FillRandom(&seep[0x080], 16);                    // encrypted drive key (drive decrypts with otp+0xA0)
    FillRandom(&seep[0x0B0], 16);                    // external USB seed
    PutBe16(&seep[0x0C0], 0xFFFFu);                  // drive_key_status (present)
    PutBe16(&seep[0x0C2], 0x0000u);
    PutBe16(&seep[0x0C4], 0x0000u);

    // sys_prod (offset 0x140: product_area, eeprom_version(u16), pad(u16), game_region, pad, ntsc_pal ASCII, country, ...)
    PutBe32(&seep[0x140], id.productArea);
    PutBe16(&seep[0x144], 1u);                       // eeprom_version
    PutBe16(&seep[0x146], 0u);
    PutBe32(&seep[0x148], id.gameRegion);
    PutBe32(&seep[0x14C], 0u);
    std::memcpy(&seep[0x150], id.ntscPal.c_str(), std::min<size_t>(id.ntscPal.size(), 4));
    seep[0x154] = uint8_t(id.countryCode[0]);
    seep[0x155] = uint8_t(id.countryCode[1]);
    PutBe16(&seep[0x156], id.countryCodeRev);
    std::memcpy(&seep[0x158], id.codeId.c_str(), std::min<size_t>(id.codeId.size(), 8));
    std::memcpy(&seep[0x160], id.serialId.c_str(), std::min<size_t>(id.serialId.size(), 16));
    std::memcpy(&seep[0x170], id.modelNumber.c_str(), std::min<size_t>(id.modelNumber.size(), 16));

    // production_timestamp (0x180..0x18D) + crc32 (0x18E..0x191)
    PutBe16(&seep[0x188], 0x2013u);
    PutBe16(&seep[0x18A], 0x0101u);
    PutBe16(&seep[0x18C], 0x1200u);
    PutBe32(&seep[0x18E], Crc32(&seep[0x180], 14));

    // Markers (0x192 = AA55, 0x1A2 = BB66 in seeprom_t)
    PutBe16(&seep[0x192], 0xAA55u);
    PutBe16(&seep[0x1A2], 0xBB66u);

    // Three encrypted 16-byte blocks at 0x1C0 (hw_params), 0x1D0 (boot1_params), 0x1E0 (boot1_copy_params)
    auto putEncBlock = [&](size_t off, const uint8_t plain[12]) {
        uint8_t blk[16];
        std::memcpy(blk, plain, 12);
        PutBe32(&blk[12], Crc32(plain, 12));
        Aes128CbcEncrypt(&otp[0x0A0], blk, &seep[off], 16);
    };
    uint8_t hw[12] = {};
    PutBe16(&hw[0], 0x0400u); PutBe16(&hw[2], 0x8400u);
    putEncBlock(0x1C0, hw);

    uint8_t b1[12] = {};
    PutBe16(&b1[0], 0x20B9u); PutBe16(&b1[2], 0x1000u);
    putEncBlock(0x1D0, b1);

    uint8_t b2[12] = {};
    PutBe16(&b2[0], 0x20B9u); PutBe16(&b2[2], 0x1001u);
    putEncBlock(0x1E0, b2);

    return id;
}

void UpdateSeepromBoot1Version(VirtualConsoleIdentity& id, uint16_t boot1Version) {
    auto putEncBlock = [&](size_t off, uint16_t sector) {
        uint8_t plain[12] = {};
        PutBe16(&plain[0], boot1Version);
        PutBe16(&plain[2], sector);
        uint8_t blk[16];
        std::memcpy(blk, plain, 12);
        PutBe32(&blk[12], Crc32(plain, 12));
        Aes128CbcEncrypt(&id.otp[0x0A0], blk, &id.seeprom[off], 16);
    };
    putEncBlock(0x1D0, 0x1000u);
    putEncBlock(0x1E0, 0x1001u);
}

bool DetectSeepromRegion(const std::string& seepromPath, Region& outRegion) {
    std::ifstream sf(seepromPath, std::ios::binary | std::ios::ate);
    if (!sf || sf.tellg() != 0x200) return false;
    sf.seekg(0);
    uint8_t seep[0x200]{};
    sf.read(reinterpret_cast<char*>(seep), 0x200);
    if (!sf) return false;
    uint32_t area = GetBe32(&seep[0x140]);
    if (area != 1 && area != 2 && area != 4) area = GetBe32(&seep[0x148]);
    if (area != 1 && area != 2 && area != 4) return false;
    outRegion = RegionFromProductArea(area);
    return true;
}

bool LoadConsoleIdentity(const std::string& otpPath, const std::string& seepromPath,
                         VirtualConsoleIdentity& out, Region& outRegion, std::string& error) {
    {
        std::ifstream f(otpPath, std::ios::binary | std::ios::ate);
        if (!f) { error = "Cannot open otp.bin: " + otpPath; return false; }
        if (f.tellg() != 0x400) { error = "otp.bin must be exactly 1024 bytes."; return false; }
        f.seekg(0);
        f.read(reinterpret_cast<char*>(out.otp.data()), 0x400);
        if (!f) { error = "Failed reading otp.bin."; return false; }
    }
    {
        std::ifstream f(seepromPath, std::ios::binary | std::ios::ate);
        if (!f) { error = "Cannot open seeprom.bin: " + seepromPath; return false; }
        if (f.tellg() != 0x200) { error = "seeprom.bin must be exactly 512 bytes."; return false; }
        f.seekg(0);
        f.read(reinterpret_cast<char*>(out.seeprom.data()), 0x200);
        if (!f) { error = "Failed reading seeprom.bin."; return false; }
    }

    const auto& otp = out.otp;
    const auto& seep = out.seeprom;

    std::memcpy(out.slcKey.data(), &otp[0x170], 16);
    std::memcpy(out.slcHmac.data(), &otp[0x1E0], 20);
    std::memcpy(out.slccmptKey.data(), &otp[0x058], 16);
    std::memcpy(out.slccmptHmac.data(), &otp[0x044], 20);
    std::memcpy(out.mlcKey.data(), &otp[0x180], 16);

    uint32_t prodArea = GetBe32(&seep[0x140]);
    uint32_t gameReg = GetBe32(&seep[0x148]);
    if (prodArea != 1 && prodArea != 2 && prodArea != 4) prodArea = gameReg;
    if (prodArea != 1 && prodArea != 2 && prodArea != 4) prodArea = 2;
    if (gameReg == 0) gameReg = prodArea;

    out.productArea = prodArea;
    out.gameRegion = gameReg;
    outRegion = RegionFromProductArea(prodArea);

    out.ntscPal = ReadAsciiField(&seep[0x150], 4);
    if (out.ntscPal != "NTSC" && out.ntscPal != "PAL")
        out.ntscPal = (outRegion == Region::EUR) ? "PAL" : "NTSC";

    out.countryCode = ReadAsciiField(&seep[0x154], 2);
    out.countryCodeRev = uint8_t(GetBe16(&seep[0x156]));
    if (out.countryCode.empty()) {
        out.countryCode = (outRegion == Region::USA) ? "Q2" : "EU";
        out.countryCodeRev = (outRegion == Region::USA) ? 7 : 24;
    } else if (out.countryCodeRev == 1 && (out.countryCode == "EU" || out.countryCode == "JP")) {
        out.countryCode = "EU";
        out.countryCodeRev = 24;
    }

    out.codeId = ReadAsciiField(&seep[0x158], 8);
    out.serialId = ReadAsciiField(&seep[0x160], 16);
    out.modelNumber = ReadAsciiField(&seep[0x170], 16);
    if (out.codeId.empty()) out.codeId = (outRegion == Region::JPN) ? "FJ" : (outRegion == Region::EUR) ? "FE" : "FW";
    if (out.serialId.empty()) out.serialId = "100000001";
    if (out.modelNumber.empty()) out.modelNumber = "WUP-101(02)";

    return true;
}

} // namespace provision
