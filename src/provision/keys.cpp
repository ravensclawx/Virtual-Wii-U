#include "provision/keys.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <sstream>
#include <openssl/sha.h>

namespace provision {

bool ParseHex16(const std::string& text, std::array<uint8_t, 16>& out) {
    std::string hex;
    hex.reserve(32);
    for (unsigned char c : text) {
        if (std::isxdigit(c)) hex.push_back(static_cast<char>(c));
        else if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '-' || c == ':') continue;
        else return false;
    }
    if (hex.size() != 32) return false;
    for (size_t i = 0; i < 16; i++) {
        auto nyb = [](char c) -> uint8_t {
            if (c >= '0' && c <= '9') return uint8_t(c - '0');
            if (c >= 'a' && c <= 'f') return uint8_t(c - 'a' + 10);
            return uint8_t(c - 'A' + 10);
        };
        out[i] = uint8_t((nyb(hex[i * 2]) << 4) | nyb(hex[i * 2 + 1]));
    }
    return true;
}

std::string ToHex16(const std::array<uint8_t, 16>& key) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string s;
    s.reserve(32);
    for (uint8_t b : key) {
        s.push_back(kHex[b >> 4]);
        s.push_back(kHex[b & 0xF]);
    }
    return s;
}

bool ParseEspressoBank(const std::string& bank, SystemKeys& keys) {
    if (bank.size() != 64) return false;
    // Public retail key fingerprints (WiiUBrew, Encryption keys). The 1024-byte Latte
    // OTP has a different layout. In particular its offset 0x10 is not an Espresso key.
    auto matches = [&](size_t offset, const char* fingerprint) {
        unsigned char digest[SHA_DIGEST_LENGTH];
        SHA1(reinterpret_cast<const unsigned char*>(bank.data() + offset), 16, digest);
        constexpr char digits[] = "0123456789abcdef";
        for (auto b : digest) {
            if (*fingerprint++ != digits[b >> 4] || *fingerprint++ != digits[b & 15]) return false;
        }
        return true;
    };
    if (!matches(0, "2ba6f692ddbf0b3cd267e9374fa7dd849e80f8ab") ||
        !matches(16, "ce3641b2660253f5a7e789db297be2c1585b3054")) return false;
    std::copy_n(bank.begin(), 16, keys.espressoAncastKey.begin());
    std::copy_n(bank.begin() + 16, 16, keys.vwiiAncastKey.begin());
    keys.hasEspresso = keys.hasVwiiAncast = true;
    return true;
}

void ParseKeysText(const std::string& text, SystemKeys& keys) {
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const size_t hash = line.find('#');
        const std::string left = (hash == std::string::npos) ? line : line.substr(0, hash);
        std::string comment = (hash == std::string::npos) ? "" : line.substr(hash + 1);
        std::transform(comment.begin(), comment.end(), comment.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        // Also support "NAME = HEX" or "NAME: HEX" lines without '#'
        std::string keyPart = left;
        std::string labelPart = comment;
        if (const size_t eq = left.find('='); eq != std::string::npos) {
            std::string lhs = left.substr(0, eq);
            std::transform(lhs.begin(), lhs.end(), lhs.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            labelPart = lhs + " " + labelPart;
            keyPart = left.substr(eq + 1);
        }

        std::array<uint8_t, 16> val{};
        if (!ParseHex16(keyPart, val)) continue;

        auto has = [&](const char* needle) { return labelPart.find(needle) != std::string::npos; };
        if (has("vwii") && has("ancast")) {
            keys.vwiiAncastKey = val;
            keys.hasVwiiAncast = true;
        } else if (has("espresso") && has("ancast")) {
            keys.espressoAncastKey = val;
            keys.hasEspresso = true;
        } else if ((has("starbuck") || has("iop") || has("iosu") || has("fw")) && has("ancast")) {
            keys.starbuckAncastKey = val;
            keys.hasStarbuck = true;
        } else if (has("ssl")) {
            keys.sslRsaKey = val;
            keys.hasSslRsa = true;
        } else if (has("vwii") && (has("common") || has("key"))) {
            keys.vwiiCommonKey = val;
            keys.hasVwiiCommon = true;
        } else if (has("common") && !has("vwii") && !has("korean") && !has("dev") && !has("wii common")) {
            keys.commonKey = val;
            keys.hasCommon = true;
        } else if (has("wii u common") || has("wiiu common")) {
            keys.commonKey = val;
            keys.hasCommon = true;
        }
    }
}

} // namespace provision
