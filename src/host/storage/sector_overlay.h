#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>

namespace host {

// Existing records stay file-backed. Only guest writes own a sector buffer.
class SectorOverlay {
public:
    ~SectorOverlay();
    bool Open(const std::string& path);
    bool Read(uint32_t sector, uint8_t* out) const;
    void Write(uint32_t sector, const uint8_t* in);
    bool Save() const;
    size_t Changed() const { return changes_.size(); }

private:
    using Page = std::array<uint32_t, 1024>;
    using Sector = std::array<uint8_t, 512>;
    std::unordered_map<uint32_t, std::unique_ptr<Page>> index_;
    std::unordered_map<uint32_t, Sector> changes_;
    std::string path_;
    const uint8_t* records_ = nullptr;
    size_t bytes_ = 0;

    uint32_t Record(uint32_t sector) const;
};

} // namespace host
