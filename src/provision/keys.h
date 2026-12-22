// User-supplied Wii U system keys required to decrypt NUS packages and boot binaries.
// No keys are shipped with the emulator; the user supplies them directly or via a keys.txt file.
#pragma once
#include <array>
#include <cstdint>
#include <string>

namespace provision {

enum class Region : int {
    USA = 0,
    EUR = 1,
    JPN = 2,
};

struct SystemKeys {
    std::array<uint8_t, 16> commonKey{};
    std::array<uint8_t, 16> vwiiCommonKey{};
    std::array<uint8_t, 16> starbuckAncastKey{};
    std::array<uint8_t, 16> espressoAncastKey{};
    std::array<uint8_t, 16> sslRsaKey{};
    std::array<uint8_t, 16> vwiiAncastKey{};
    bool hasVwiiAncast = false; // optional, independent of the vWii common key
    bool hasCommon = false;
    bool hasVwiiCommon = false;
    bool hasStarbuck = false;
    bool hasEspresso = false;
    bool hasSslRsa = false;

    bool Complete() const { return hasCommon && hasVwiiCommon && hasStarbuck && hasEspresso && hasSslRsa; }
};

bool ParseHex16(const std::string& text, std::array<uint8_t, 16>& out);
std::string ToHex16(const std::array<uint8_t, 16>& key);

// Retail Espresso OTP is a separate 64-byte bank. An unrelated binary must never replace saved keys.
bool ParseEspressoBank(const std::string& bank, SystemKeys& keys);

// Parses a standard keys.txt file (32-hex-digit keys with comments like "# Wii U Common Key",
// "# Starbuck Ancast Key", "# Espresso Ancast Key"). Sets whichever keys are recognized.
void ParseKeysText(const std::string& text, SystemKeys& keys);

} // namespace provision
