#include "host/storage/sector_overlay.h"
#include <algorithm>
#include <cerrno>
#include <copyfile.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace host {
static constexpr size_t kRecord = sizeof(uint32_t) + 512;

SectorOverlay::~SectorOverlay() {
    if (records_) munmap(const_cast<uint8_t*>(records_), bytes_);
}

bool SectorOverlay::Open(const std::string& path) {
    if (!path_.empty()) return false;
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        if (errno != ENOENT) return false;
        path_ = path;
        return true;
    }
    struct stat st{};
    bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
              st.st_size % kRecord == 0 && st.st_size / kRecord <= UINT32_MAX;
    if (ok && st.st_size) {
        bytes_ = st.st_size;
        // Scan in bounded sequential reads, leaving the mapping cold
        // until the guest actually reads a sector.
        constexpr size_t window = 16384 * kRecord;
        auto data = std::make_unique_for_overwrite<uint8_t[]>(std::min(window, bytes_));
        for (size_t base = 0; base < bytes_; base += window) {
            const size_t size = std::min(window, bytes_ - base);
            size_t done = 0;
            while (done < size) {
                ssize_t n = pread(fd, data.get() + done, size - done, base + done);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) { ok = false; break; }
                done += size_t(n);
            }
            if (!ok) break;
            for (size_t offset = 0; offset < size; offset += kRecord) {
                uint32_t sector;
                std::memcpy(&sector, data.get() + offset, sizeof(sector));
                auto& page = index_[sector >> 10];
                if (!page) page = std::make_unique<Page>();
                // Zero means absent. The last duplicate wins.
                (*page)[sector & 1023] = uint32_t((base + offset) / kRecord + 1);
            }
        }
        if (ok) {
            void* data = mmap(nullptr, bytes_, PROT_READ, MAP_PRIVATE, fd, 0);
            ok = data != MAP_FAILED;
            if (ok) records_ = static_cast<const uint8_t*>(data);
        }
    }
    close(fd);
    if (!ok) {
        index_.clear();
        bytes_ = 0;
        return false;
    }
    path_ = path;
    return true;
}

uint32_t SectorOverlay::Record(uint32_t sector) const {
    auto it = index_.find(sector >> 10);
    return it == index_.end() ? 0 : (*it->second)[sector & 1023];
}

bool SectorOverlay::Read(uint32_t sector, uint8_t* out) const {
    auto it = changes_.find(sector);
    if (it != changes_.end()) {
        std::memcpy(out, it->second.data(), 512);
        return true;
    }
    uint32_t record = Record(sector);
    if (!record) return false;
    std::memcpy(out, records_ + (record - 1) * kRecord + sizeof(sector), 512);
    return true;
}

void SectorOverlay::Write(uint32_t sector, const uint8_t* in) {
    std::memcpy(changes_[sector].data(), in, 512);
}

// Clone into a private sibling directory on APFS. copyfile falls back to
// copying data on other filesystems. Only replace the live file after sync.
bool SectorOverlay::Save() const {
    if (changes_.empty()) return true;
    if (path_.empty()) return false;
    std::string dir = path_ + ".XXXXXX";
    if (!mkdtemp(dir.data())) return false;
    std::string temp = dir + "/delta";
    bool ok = !bytes_ || copyfile(path_.c_str(), temp.c_str(), nullptr,
                                 COPYFILE_DATA | COPYFILE_CLONE | COPYFILE_EXCL) == 0;
    int fd = ok ? open(temp.c_str(), O_WRONLY | O_CREAT, 0600) : -1;
    ok = fd >= 0;
    size_t end = bytes_;
    for (const auto& [sector, buf] : changes_) {
        if (!ok) break;
        uint32_t record = Record(sector);
        size_t offset = record ? (record - 1) * kRecord : end;
        if (!record) {
            end += kRecord;
            ok = pwrite(fd, &sector, sizeof(sector), offset) == sizeof(sector);
        }
        if (ok) ok = pwrite(fd, buf.data(), 512, offset + sizeof(sector)) == 512;
    }
    if (ok) ok = fsync(fd) == 0;
    if (fd >= 0 && close(fd) != 0) ok = false;
    if (ok) ok = rename(temp.c_str(), path_.c_str()) == 0;
    if (!ok) unlink(temp.c_str());
    rmdir(dir.c_str());
    return ok;
}

} // namespace host
