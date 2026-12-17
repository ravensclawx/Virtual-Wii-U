#pragma once
#include "provision/keys.h"
#include <cstdint>
#include <string>
#include <vector>

namespace provision {

struct FirmwareOption {
    std::string id;      // e.g. "5.5.6", "5.5.5", ..., "2.0.0", "1.0.x"
    std::string label;   // human-readable label for the UI dropdown
};

struct ManifestEntry {
    uint64_t tid;
    int32_t version;     // exact TMD version on NUS (0+); -1 for latest
    bool slc;
    bool optional;
    const char* name;
};

// All authentic Wii U firmware versions available for the given region, newest first.
std::vector<FirmwareOption> AvailableFirmwareVersions(Region r);

// Exact authentic title manifest for the given region and firmware version id ("latest" or e.g. "3.1.0", "1.0.x").
// Falls back to latest for that region if versionId is empty or "latest".
std::vector<ManifestEntry> BuildFirmwareManifest(Region r, const std::string& versionId);

// Authentic vWii (SLCCMPT) system title manifest for the given region and firmware version id.
// Returns empty for factory 1.0.x (vWii launched with 2.0.0 / 2.1.0) and all 38 era-accurate titles for 2.0.0+.
std::vector<ManifestEntry> BuildVwiiManifest(Region r, const std::string& versionId);

} // namespace provision
