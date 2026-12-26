// Builds a 512 MiB Wii U SLC (SFS!) or vWii SLCCMPT (SFFS) raw NAND image with AES-128-CBC
// cluster encryption, SHA-1 HMACs in spare pages, and per-page 16-byte Hamming ECC.
#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace provision {

class IsfsBuilder {
public:
    IsfsBuilder(bool isWiiUSlc, const std::array<uint8_t, 16>& aesKey, const std::array<uint8_t, 20>& hmacKey);

    void Mkdir(const std::string& path, uint8_t attr = 0x02, uint32_t uid = 0, uint16_t gid = 0);
    void AddFile(const std::string& path, std::vector<uint8_t> data,
                 uint8_t attr = 0xC1, uint32_t uid = 0, uint16_t gid = 0);
    // Adds an unencrypted, HMAC-less raw file (ECC-only) such as /scfm.img; zero-padded up to totalSize.
    void AddRawFile(const std::string& path, std::vector<uint8_t> headData, uint32_t totalSize,
                    uint8_t attr = 0xC1, uint32_t uid = 0, uint16_t gid = 0);
    // Sets the 128 KiB boot1 Ancast image written into raw SLC NAND blocks 0 and 1 (ECC-only).
    void SetBoot1Image(std::vector<uint8_t> img);

    bool WriteImage(const std::string& outputPath, std::string& error) const;

private:
    struct Node {
        std::string name;
        bool isDir = false;
        bool raw = false;
        uint8_t attr = 0;
        uint32_t uid = 0;
        uint16_t gid = 0;
        uint32_t totalSize = 0;
        std::vector<uint8_t> data;
        int firstChild = -1;
        int nextSibling = -1;
    };

    int EnsureDir(const std::string& path, uint8_t attr, uint32_t uid, uint16_t gid);
    int FindChild(int dirIdx, const std::string& name) const;

    bool isWiiUSlc_ = true;
    std::array<uint8_t, 16> aesKey_{};
    std::array<uint8_t, 20> hmacKey_{};
    std::vector<uint8_t> boot1Image_;
    std::vector<Node> nodes_;
};

bool RepairWirelessCountry(const std::array<uint8_t, 16>& aesKey, const std::array<uint8_t, 20>& hmacKey,
                           const std::function<void(uint32_t page, uint8_t* out)>& readPage,
                           const std::function<void(uint32_t page, const uint8_t* in)>& writePage);

} // namespace provision
