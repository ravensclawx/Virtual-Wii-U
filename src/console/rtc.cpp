#include "console/rtc.h"
#include "debug/switches.h"
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace console {

static const uint32_t kCounter = 0x20000000u;

void Rtc::LoadMemory(const std::string& file) {
    memoryFile_ = file;
    FILE* f = std::fopen(file.c_str(), "r");
    if (!f) return;
    Kept k; char name[16]; long long v;
    while (std::fscanf(f, "%15s %lli", name, &v) == 2) {
        if (!std::strcmp(name, "counter")) { k.counterBase = v; k.counting = true; }
        else k.regs[uint32_t(std::strtoul(name, nullptr, 16))] = uint32_t(v);
    }
    std::fclose(f);
    k.valid = true;
    kept = k;
}

void Rtc::SaveMemory() const {
    if (memoryFile_.empty()) return;
    if (FILE* f = std::fopen(memoryFile_.c_str(), "w")) {
        if (kept.counting) std::fprintf(f, "counter %" PRId64 "\n", kept.counterBase);
        for (const auto& r : kept.regs) std::fprintf(f, "%08x %u\n", r.first, r.second);
        std::fclose(f);
    }
}

uint32_t Rtc::Counter() {
    const int64_t now = int64_t(std::time(nullptr));
    if (!kept.counting) { kept.counting = true; kept.counterBase = -now; kept.valid = true; SaveMemory(); }
    return uint32_t(now + kept.counterBase);
}

void Rtc::Transfer(bool write, bool read, uint32_t& data) {
    if (!cmdActive_ && write) {
        cmdAddr_ = data;
        cmdActive_ = true;
    } else if (cmdActive_) {
        bool isWrite = (cmdAddr_ & 0x80000000u) != 0;
        uint32_t regKey = cmdAddr_ & 0x7FFFFFFFu;
        static const bool trace = debug::Value("rtc.trace") != nullptr;
        if (isWrite && write) {
            if (regKey == kCounter) { kept.counterBase = int64_t(data) - int64_t(std::time(nullptr)); kept.counting = true; }
            else kept.regs[regKey] = data;
            kept.valid = true;
            SaveMemory();
            if (trace) std::printf("[RTC] %08x <- %08x\n", regKey, data);
            if (regKey == 0x21000D00u && (data & 0x00010000u) && !off_.exchange(true))
                std::printf("[RTC] POFF_EXE (CONTROL1 %08x): the console's power goes off\n", data);
        } else if (!isWrite && read) {
            auto it = kept.regs.find(regKey);
            data = regKey == kCounter ? Counter() : (it != kept.regs.end()) ? it->second : 0x00000000u;
            if (trace) std::printf("[RTC] %08x -> %08x\n", regKey, data);
        }
    }
}

} // namespace console
