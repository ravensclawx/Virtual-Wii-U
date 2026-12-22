#include "provision/wfs_builder.h"
#include <wfslib/device.h>
#include <wfslib/directory.h>
#include <wfslib/file.h>
#include <wfslib/wfs_device.h>
#include <cstdio>
#include <cstring>
#include "host/posix.h"

namespace provision {

namespace {

// Exact Samsung 32 GB eMMC size (matches console/emmc.cpp and retail 32GB MLC).
// Created as a sparse file via ftruncate so unwritten sectors use 0 disk blocks.
constexpr uint64_t kMlcBytes = 31268536320ull; // 0x747C00000 = 61,071,360 sectors
constexpr uint32_t kSectorSize = 512;
constexpr uint32_t kLog2Sector = 9;

class SparseFileDevice final : public Device {
public:
    SparseFileDevice(int fd, uint32_t sectors) : fd_(fd), sectors_(sectors) {}
    ~SparseFileDevice() override { if (fd_ >= 0) { ::fsync(fd_); ::close(fd_); fd_ = -1; } }

    void ReadSectors(const std::span<std::byte>& data, uint32_t sector_address, uint32_t sectors_count) override {
        const size_t total = size_t(sectors_count) * kSectorSize;
        uint8_t* dst = reinterpret_cast<uint8_t*>(data.data());
        off_t off = off_t(sector_address) * kSectorSize;
        size_t left = total;
        while (left > 0) {
            const ssize_t n = ::pread(fd_, dst, left, off);
            if (n <= 0) { std::memset(dst, 0, left); break; }
            dst += n; off += n; left -= size_t(n);
        }
    }

    void WriteSectors(const std::span<std::byte>& data, uint32_t sector_address, uint32_t sectors_count) override {
        const size_t total = size_t(sectors_count) * kSectorSize;
        const uint8_t* src = reinterpret_cast<const uint8_t*>(data.data());
        off_t off = off_t(sector_address) * kSectorSize;
        size_t left = total;
        while (left > 0) {
            const ssize_t n = ::pwrite(fd_, src, left, off);
            if (n <= 0) break;
            src += n; off += n; left -= size_t(n);
        }
    }

    uint32_t SectorsCount() const override { return sectors_; }
    uint32_t Log2SectorSize() const override { return log2Sector_; }
    bool IsReadOnly() const override { return false; }
    void SetSectorsCount(uint32_t sectors_count) override { sectors_ = sectors_count; }
    void SetLog2SectorSize(uint32_t log2_sector_size) override { log2Sector_ = log2_sector_size; }

private:
    int fd_ = -1;
    uint32_t sectors_ = 0;
    uint32_t log2Sector_ = kLog2Sector;
};

} // namespace

struct WfsMlcBuilder::Impl {
    std::shared_ptr<SparseFileDevice> dev;
    std::shared_ptr<WfsDevice> wfs;
};

WfsMlcBuilder::WfsMlcBuilder() : impl_(std::make_unique<Impl>()) {}
WfsMlcBuilder::~WfsMlcBuilder() { FlushAndClose(); }

bool WfsMlcBuilder::Create(const std::string& path, const std::array<uint8_t, 16>& mlcKey, std::string& error) {
    int fd = ::open(path.c_str(), O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (fd < 0) {
        error = "Cannot create MLC image: " + path;
        return false;
    }
    host::MakeSparse(fd);   // NTFS: unwritten sectors take no space
    if (::ftruncate(fd, off_t(kMlcBytes)) != 0) {
        ::close(fd);
        error = "Failed sizing sparse MLC image";
        return false;
    }

    // IOSU SCFM/FSA exposes 32 GB MLC as 60,948,480 (0x03A20000) 512-byte sectors (rounded down to
    // 0x20000 sectors = 64 MiB), and WFS folds that exact sector count into every block's AES-CBC IV.
    constexpr uint32_t kWfsMlcSectors = 0x03A20000u; // 60,948,480 sectors
    impl_->dev = std::make_shared<SparseFileDevice>(fd, kWfsMlcSectors);
    std::vector<std::byte> key(16);
    std::memcpy(key.data(), mlcKey.data(), 16);

    auto res = WfsDevice::Create(impl_->dev, key, /*is_mlc=*/true);
    if (!res.has_value()) {
        error = "WFS format failed";
        return false;
    }
    impl_->wfs = *res;

    // Create standard Wii U MLC top-level directory hierarchy with real WFS owner/group/mode values.
    struct DirSpec {
        const char* path;
        uint32_t owner;
        uint32_t group;
        uint32_t mode;
    };
    const DirSpec dirs[] = {
        { "/sys",                  0x00000000u, 0, 0x00000000u },
        { "/sys/config",           0x00000000u, 0, 0x00000000u },
        { "/sys/import",           0x00000000u, 0, 0x00000000u },
        { "/sys/title",            0x00000000u, 0, 0x00000000u },
        { "/sys/title/00050010",   0x00000000u, 0, 0x00000000u },
        { "/sys/title/0005001b",   0x00000000u, 0, 0x00000000u },
        { "/sys/title/00050030",   0x00000000u, 0, 0x00000000u },
        { "/sys/update",           0x100000F3u, 0, 0x30000000u },
        { "/sys/logs",             0x00000000u, 0, 0x00000000u },
        { "/usr",                  0x00000000u, 0, 0x00000000u },
        { "/usr/title",            0x00000000u, 0, 0x00000000u },
        { "/usr/save",             0x100000F6u, 0x0000u, 0x30000000u },
        { "/usr/save/system",      0x100000F6u, 0x0400u, 0x30000000u },
        { "/usr/boss",             0x100000F6u, 0x0000u, 0x30000000u },
        { "/usr/import",           0x00000000u, 0, 0x00000000u },
        { "/usr/packages",         0x100000F3u, 0, 0x30000000u },
        { "/usr/tmp",              0x00000000u, 0, 0x3F000000u },
    };
    for (const auto& d : dirs) {
        if (!MkdirP(d.path, d.owner, d.group, d.mode)) {
            error = std::string("Failed creating WFS directory ") + d.path;
            return false;
        }
    }
    return true;
}

bool WfsMlcBuilder::MkdirP(const std::string& path, uint32_t owner, uint32_t group, uint32_t mode) {
    if (!impl_->wfs) return false;
    auto rootRes = impl_->wfs->GetRootDirectory();
    if (!rootRes.has_value()) return false;
    std::shared_ptr<Directory> cur = *rootRes;

    size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') i++;
        if (i >= path.size()) break;
        size_t j = path.find('/', i);
        if (j == std::string::npos) j = path.size();
        std::string part = path.substr(i, j - i);
        auto next = cur->GetDirectory(part);
        if (!next.has_value()) {
            next = cur->CreateDirectory(part, owner, group, mode);
            if (!next.has_value()) return false;
        }
        cur = *next;
        i = j;
    }
    return true;
}

bool WfsMlcBuilder::WriteFile(const std::string& path, const uint8_t* data, size_t len,
                              uint32_t owner, uint32_t group, uint32_t mode) {
    if (!impl_->wfs) return false;
    const size_t slash = path.find_last_of('/');
    const std::string dirPath = (slash == std::string::npos || slash == 0) ? "/" : path.substr(0, slash);
    const std::string fname = (slash == std::string::npos) ? path : path.substr(slash + 1);
    if (fname.empty()) return false;

    if (!MkdirP(dirPath, owner, group, mode)) return false;
    auto dir = impl_->wfs->GetDirectory(dirPath);
    if (!dir) return false;

    auto fRes = dir->GetFile(fname);
    if (!fRes.has_value()) {
        fRes = dir->CreateFile(fname, owner, group, mode, 0);
        if (!fRes.has_value()) return false;
    }
    auto file = *fRes;
    if (len > 0) {
        const size_t wrote = file->Write(0, data, len);
        if (wrote != len) return false;
    }
    return true;
}

bool WfsMlcBuilder::InstallSystemTitle(const DownloadedTitle& title, std::string& error) {
    const uint32_t tidHi = uint32_t(title.titleId >> 32);
    const uint32_t tidLo = uint32_t(title.titleId & 0xFFFFFFFFu);
    char base[64];
    std::snprintf(base, sizeof base, "/sys/title/%08x/%08x", tidHi, tidLo);
    const std::string root(base);

    const bool isDataTitle = (tidHi == 0x0005001Bu);
    const uint32_t contentGroup = isDataTitle ? 0x100000FFu : 0x0400u;
    const uint32_t contentMode = 0x15000000u; // owner+group+other read
    const uint32_t metaMode = 0x15000000u;

    if (!MkdirP(root, 0, 0, 0x30000000u) ||
        !MkdirP(root + "/code", 0, 0, 0) ||
        !MkdirP(root + "/content", tidLo, contentGroup, contentMode) ||
        !MkdirP(root + "/meta", 0, 0x0400u, metaMode)) {
        error = "Failed creating title folders for " + root;
        return false;
    }

    if (!title.tmd.empty()) {
        if (!WriteFile(root + "/code/title.tmd", title.tmd.data(), title.tmd.size(), 0, 0, 0)) {
            error = "Failed writing title.tmd for " + root;
            return false;
        }
    }
    if (!title.fst.empty()) {
        if (!WriteFile(root + "/code/title.fst", title.fst.data(), title.fst.size(), 0, 0, 0)) {
            error = "Failed writing title.fst for " + root;
            return false;
        }
    }

    for (const auto& f : title.files) {
        const std::string full = root + "/" + f.path;
        uint32_t owner = 0, group = 0, mode = 0;
        if (f.path.rfind("content/", 0) == 0) {
            owner = tidLo;
            group = contentGroup;
            mode = contentMode;
        } else if (f.path.rfind("meta/", 0) == 0) {
            owner = 0;
            group = 0x0400u;
            mode = metaMode;
        }
        if (!WriteFile(full, f.data.data(), f.data.size(), owner, group, mode)) {
            error = "Failed writing " + full;
            return false;
        }
    }
    return true;
}

bool WfsMlcBuilder::FlushAndClose() {
    if (impl_ && impl_->wfs) {
        impl_->wfs->Flush();
        impl_->wfs.reset();
    }
    if (impl_) impl_->dev.reset();
    return true;
}

} // namespace provision
