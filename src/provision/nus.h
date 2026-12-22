// Downloads and decrypts Wii U system titles from Nintendo's public NUS server.
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include "provision/keys.h"

namespace provision {

struct DecryptedFile {
    std::string path;               // relative path inside title, e.g. "code/fw.img", "content/...", "meta/meta.xml"
    std::vector<uint8_t> data;
    uint16_t flags = 0;
};

struct DownloadedTitle {
    uint64_t titleId = 0;
    uint16_t version = 0;
    std::vector<uint8_t> tmd;       // raw TMD (with cert chain trimmed to exact TMD size, or full)
    std::vector<uint8_t> ticket;    // raw 848-byte (or 696-byte) ticket without cert chain
    std::vector<uint8_t> certChain; // CA/CP/XS cert chain (from cetk/tmd tail)
    std::vector<uint8_t> fst;       // decrypted FST (content 0)
    std::vector<DecryptedFile> files;
};

struct VwiiContent {
    uint32_t cid = 0;
    uint16_t index = 0;
    uint16_t type = 0;
    uint64_t size = 0;
    std::array<uint8_t, 20> sha1{};
    bool shared = false;
    bool skipped = false;           // true when shared content was already cached by caller
    std::vector<uint8_t> data;
};

struct DownloadedVwiiTitle {
    uint64_t nusTitleId = 0;        // NUS TID (00000007-*, 00070002-*, 00070008-*)
    uint64_t installedTitleId = 0;  // SLCCMPT TID from TMD (00000001-*, 00010002-*, 00010008-*)
    uint16_t groupId = 0;  // ISFS group that IOS assigns when launching the title.
    uint16_t version = 0;
    std::vector<uint8_t> tmd;       // exact v0 TMD without cert chain
    std::vector<uint8_t> ticket;    // exact 676-byte (0x2A4) v0 ticket without cert chain
    std::vector<uint8_t> certChain; // CA00000001 / CP00000004 / XS00000003 certs
    std::vector<VwiiContent> contents;
};

using StatusCallback = std::function<void(const std::string& detail)>;
using HasSharedCallback = std::function<bool(const std::array<uint8_t, 20>& sha1)>;

// Downloads a title's TMD, CETK, and all contents from Nintendo's NUS server, verifies/decrypts them
// using keys.commonKey, and extracts every file listed in its FST.
// `titleVersion` < 0 downloads the latest version (/tmd); >= 0 downloads a specific version (/tmd.<ver>, including 0).
bool DownloadAndDecryptTitle(uint64_t titleId, const SystemKeys& keys, DownloadedTitle& out,
                             std::string& error, const std::atomic<bool>* cancel = nullptr,
                             const StatusCallback& status = {}, int32_t titleVersion = -1);

// Downloads a non-FST single-content Wii U system title (such as boot1 00050010-10000100), verifies
// its content SHA-1 against the TMD, and stores the decrypted blob in out.files[0].
bool DownloadRawSystemTitle(uint64_t titleId, const SystemKeys& keys, DownloadedTitle& out,
                            std::string& error, const std::atomic<bool>* cancel = nullptr,
                            const StatusCallback& status = {}, int32_t titleVersion = -1);

// Downloads a vWii system title (v0 TMD + v0 ticket encrypted with keys.vwiiCommonKey).
// Shared contents whose SHA-1 is already known to `hasShared` are skipped without downloading.
bool DownloadVwiiTitle(uint64_t nusTitleId, const SystemKeys& keys, DownloadedVwiiTitle& out,
                       std::string& error, const std::atomic<bool>* cancel = nullptr,
                       const HasSharedCallback& hasShared = {}, int32_t titleVersion = -1);

// Decrypts a Starbuck Ancast fw.img using keys.starbuckAncastKey and extracts the embedded fw_iosu.elf.
bool ExtractIosuElf(const std::vector<uint8_t>& fwImg, const SystemKeys& keys,
                    std::vector<uint8_t>& outElf, std::string& error);

} // namespace provision
