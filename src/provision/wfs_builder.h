// Creates a fresh encrypted Wii U MLC (WFS v1.1) sparse disk image and populates it with
// decrypted NUS system titles using MIT-licensed wfslib.
#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "provision/nus.h"

namespace provision {

class WfsMlcBuilder {
public:
    WfsMlcBuilder();
    ~WfsMlcBuilder();

    // Creates and formats a new sparse 32 GiB MLC image encrypted with `mlcKey`.
    bool Create(const std::string& path, const std::array<uint8_t, 16>& mlcKey, std::string& error);

    bool MkdirP(const std::string& path, uint32_t owner = 0, uint32_t group = 0, uint32_t mode = 0x660);
    bool WriteFile(const std::string& path, const uint8_t* data, size_t len,
                   uint32_t owner = 0, uint32_t group = 0, uint32_t mode = 0x660);

    // Installs a decrypted NUS title to /sys/title/<hi>/<lo>/ (code, content, meta + title.tmd + title.fst).
    bool InstallSystemTitle(const DownloadedTitle& title, std::string& error);

    bool FlushAndClose();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace provision
