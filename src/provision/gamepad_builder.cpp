#include "provision/gamepad_builder.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace provision {

namespace {

uint16_t UicCrc16(const uint8_t* p, size_t n) {
    uint16_t c = 0xFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int b = 0; b < 8; b++) c = (c & 1u) ? uint16_t((c >> 1) ^ 0x8408u) : uint16_t(c >> 1);
    }
    return c;
}

void WriteUicBlock(uint8_t eeprom[0x800], uint32_t addr, const uint8_t* data, size_t n) {
    uint8_t* p = &eeprom[addr - 0x1000u];
    std::memcpy(p, data, n);
    const uint16_t crc = UicCrc16(p, n);
    p[n] = uint8_t(crc & 0xFF);
    p[n + 1] = uint8_t(crc >> 8);
    std::memcpy(p + 0x80, p, n + 2);
}

bool FindIndxVolume(const std::vector<uint8_t>& blob, size_t& outVolOffset) {
    // DRC update files have a 16-byte header + optional 0x5000 prefix, followed by an INDX volume table
    // whose bytes [8..11] are "INDX" and [0..3] are 0.
    for (size_t off : { size_t(0x5010), size_t(0x10), size_t(0x0) }) {
        if (blob.size() >= off + 0x40 && std::memcmp(&blob[off + 8], "INDX", 4) == 0) {
            outVolOffset = off;
            return true;
        }
    }
    for (size_t off = 0; off + 0x40 <= std::min<size_t>(blob.size(), 0x20000); off += 4) {
        if (std::memcmp(&blob[off + 8], "INDX", 4) == 0 &&
            blob[off] == 0 && blob[off + 1] == 0 && blob[off + 2] == 0 && blob[off + 3] == 0) {
            outVolOffset = off;
            return true;
        }
    }
    return false;
}

bool WriteWholeFile(const std::string& path, const uint8_t* data, size_t size, std::string& error) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) { error = "Cannot open " + path; return false; }
    const bool ok = std::fwrite(data, 1, size, f) == size && std::fclose(f) == 0;
    if (!ok) error = "Write failed for " + path;
    return ok;
}

} // namespace

bool BuildGamepadFiles(const std::string& gamepadDir, Region region,
                       const DownloadedTitle& drcFwTitle, const DownloadedTitle* drcLangTitle,
                       std::string& error) {
    constexpr size_t kFlashSize = 32 * 1024 * 1024; // 32 MiB Macronix SPI flash
    std::vector<uint8_t> flash(kFlashSize, 0xFF);

    // Find the main DRC firmware file containing an INDX volume (with LVC_)
    const std::vector<uint8_t>* fwBlob = nullptr;
    size_t volOff = 0;
    for (const auto& f : drcFwTitle.files) {
        if (f.data.size() < 0x10000) continue;
        size_t off = 0;
        if (FindIndxVolume(f.data, off)) {
            fwBlob = &f.data;
            volOff = off;
            break;
        }
    }
    if (!fwBlob) {
        error = "Could not find DRC firmware INDX volume in GamePad firmware title";
        return false;
    }

    const size_t volLen = fwBlob->size() - volOff;
    if (0x100000 + volLen > kFlashSize) {
        error = "DRC firmware volume exceeds flash size";
        return false;
    }
    // Selector byte at 0x00F000 = 0 (bank 0 at 0x100000), and copy firmware volume to 0x100000
    flash[0x00F000] = 0x00;
    std::memcpy(&flash[0x100000], fwBlob->data() + volOff, volLen);

    // Place GamePad language/texture pack at 0x0900000 (DRC update files start payload after 0x5010 prefix).
    // Primary regional language files: JPN = lang_12.bin (0x0c), USA = lang_00.bin (0x00), EUR = lang_04.bin (0x04).
    const std::vector<uint8_t>* langBlob = nullptr;
    if (drcLangTitle) {
        const char* preferred = (region == Region::JPN) ? "lang_12.bin"
                              : (region == Region::EUR) ? "lang_04.bin"
                                                        : "lang_00.bin";
        for (const auto& f : drcLangTitle->files) {
            if (f.path.find(preferred) != std::string::npos && f.data.size() > 0x5010) {
                langBlob = &f.data;
                break;
            }
        }
        if (!langBlob) {
            for (const auto& f : drcLangTitle->files) {
                if (f.path.find("lang_") != std::string::npos && f.data.size() > 0x5010) {
                    langBlob = &f.data;
                    break;
                }
            }
        }
        if (langBlob) {
            const size_t loff = 0x5010;
            const size_t llen = std::min<size_t>(langBlob->size() - loff, 0x700000);
            std::memcpy(&flash[0x0900000], langBlob->data() + loff, llen);
        }
    }

    if (!WriteWholeFile(gamepadDir + "/flash.bin", flash.data(), flash.size(), error)) return false;

    // Synthesize a clean 2 KiB UIC EEPROM matching the selected console region (0=JPN, 1=USA, 2=EUR)
    uint8_t eeprom[0x800];
    std::memset(eeprom, 0xFF, sizeof eeprom);
    const uint8_t board = 0x21;
    const uint8_t uicRegion = (region == Region::JPN) ? 0x00u : (region == Region::EUR) ? 0x02u : 0x01u;
    WriteUicBlock(eeprom, 0x1200, &board, 1);
    WriteUicBlock(eeprom, 0x1203, &uicRegion, 1);
    // Language bank & version record at 0x1356..0x135B (6 bytes, no +0x80 backup):
    // LVC_ reads LE32(0x1356) where bits [7:0] = language bank ID and bits [31:8] = 24-bit language version,
    // followed by 2-byte CRC-16 LE. DRC language file header bytes [0..3] are [bankId, verHi, verLo, verRev].
    uint8_t langRec[6]{};
    if (langBlob && langBlob->size() >= 4) {
        langRec[0] = (*langBlob)[0];
        langRec[1] = (*langBlob)[3];
        langRec[2] = (*langBlob)[2];
        langRec[3] = (*langBlob)[1];
    } else {
        langRec[0] = (region == Region::JPN) ? 0x0Cu : (region == Region::EUR) ? 0x04u : 0x00u;
        langRec[1] = 0x00u;
        langRec[2] = 0x02u;
        langRec[3] = 0x17u;
    }
    const uint16_t langCrc = UicCrc16(langRec, 4);
    langRec[4] = uint8_t(langCrc & 0xFF);
    langRec[5] = uint8_t(langCrc >> 8);
    std::memcpy(&eeprom[0x1356u - 0x1000u], langRec, sizeof langRec);
    // Factory initial-boot flag at 0x1374..0x1376 (3 bytes: flag + CRC-16 LE, no +0x80 backup):
    // LVC_ reads 0x1374 (UC_CONFIG offset 0x274) on startup; 1 enters initial boot state
    // ("Turn on the TV and the Wii U console..."), and completing pairing clears it to 0.
    uint8_t initBootRec[3]{ 0x01u, 0, 0 };
    const uint16_t initBootCrc = UicCrc16(initBootRec, 1);
    initBootRec[1] = uint8_t(initBootCrc & 0xFF);
    initBootRec[2] = uint8_t(initBootCrc >> 8);
    std::memcpy(&eeprom[0x1374u - 0x1000u], initBootRec, sizeof initBootRec);
    if (!WriteWholeFile(gamepadDir + "/uic_eeprom.bin", eeprom, sizeof eeprom, error)) return false;

    return true;
}

} // namespace provision
