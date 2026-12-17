// The graphics chip's register file, as the command processor and the renderer see it: offset -> last value
// written. Offsets below 0x40000 (context, resource, sampler and constant registers) are a flat array, since
// every draw reads hundreds of them; the few others go into a map. A register counts as present once written.
#pragma once
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace console {

class RegFile {
public:
    struct Slot {   // what find() returns: compares against end(), ->second is the value
        const uint32_t* p = nullptr;
        uint32_t second = 0;
        const Slot* operator->() const { return this; }
        bool operator==(const Slot& o) const { return (p != nullptr) == (o.p != nullptr); }
        bool operator!=(const Slot& o) const { return !(*this == o); }
    };
    RegFile() : flat_(kFlat / 4u, 0u), set_(kFlat / 4u, 0u) {}
    uint32_t& operator[](uint32_t off) {
        if (off < kFlat && !(off & 3u)) { set_[off >> 2] = 1; return flat_[off >> 2]; }
        return other_[off];
    }
    uint32_t get(uint32_t off) const {   // 0 when never written
        if (off < kFlat && !(off & 3u)) return flat_[off >> 2];
        auto it = other_.find(off);
        return it != other_.end() ? it->second : 0u;
    }
    // A run of registers in the flat part, for a reader that wants many at once.
    const uint32_t* flat(uint32_t off) const { return &flat_[off >> 2]; }
    size_t count(uint32_t off) const {
        if (off < kFlat && !(off & 3u)) return set_[off >> 2];
        return other_.count(off);
    }
    Slot find(uint32_t off) const {
        if (off < kFlat && !(off & 3u)) return set_[off >> 2] ? Slot{&flat_[off >> 2], flat_[off >> 2]} : Slot{};
        auto it = other_.find(off);
        return it != other_.end() ? Slot{&it->second, it->second} : Slot{};
    }
    Slot end() const { return Slot{}; }

private:
    static constexpr uint32_t kFlat = 0x40000u;
    std::vector<uint32_t> flat_;
    std::vector<uint8_t> set_;
    std::unordered_map<uint32_t, uint32_t> other_;
};

} // namespace console
