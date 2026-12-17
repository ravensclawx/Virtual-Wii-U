// Synthesizes a fresh virtual console OTP (1024 B) and SEEPROM (512 B) for offline use.
// Random console-unique keys are generated locally; Nintendo's global keys come from SystemKeys.
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include "provision/keys.h"

namespace provision {

struct VirtualConsoleIdentity {
    std::array<uint8_t, 0x400> otp{};
    std::array<uint8_t, 0x200> seeprom{};
    std::array<uint8_t, 16> slcKey{};
    std::array<uint8_t, 20> slcHmac{};
    std::array<uint8_t, 16> slccmptKey{};
    std::array<uint8_t, 20> slccmptHmac{};
    std::array<uint8_t, 16> mlcKey{};
    std::string serialId;
    std::string codeId;
    std::string modelNumber;
    uint32_t productArea = 2;   // 1=JPN, 2=USA, 4=EUR
    uint32_t gameRegion = 2;
    std::string ntscPal = "NTSC";
    std::string countryCode = "Q2";
    uint8_t countryCodeRev = 7;
};

VirtualConsoleIdentity GenerateConsoleIdentity(Region region, const SystemKeys& keys);

// Updates the encrypted boot1_params (0x1D0) and boot1_copy_params (0x1E0) blocks in a synthesized SEEPROM
// to match the exact downloaded boot1 title version.
void UpdateSeepromBoot1Version(VirtualConsoleIdentity& id, uint16_t boot1Version);

// Loads a real console's otp.bin (1024 B) and seeprom.bin (512 B) untouched, extracting the NAND/MLC
// encryption keys and sys_prod metadata (region, serial, code_id, model) for online/NNID identity.
bool LoadConsoleIdentity(const std::string& otpPath, const std::string& seepromPath,
                         VirtualConsoleIdentity& out, Region& outRegion, std::string& error);

// Inspects a 512-byte seeprom.bin and returns its console region (JPN/USA/EUR).
bool DetectSeepromRegion(const std::string& seepromPath, Region& outRegion);

} // namespace provision
