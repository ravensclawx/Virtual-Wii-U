#include "host/storage/disk_image.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace host {

bool DiskImage::Open(const std::string& path) {
    Close();
    int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    readOnly_ = false;
    if (fd < 0) { fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC); readOnly_ = true; }
    if (fd < 0) return false;
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 512) { ::close(fd); return false; }
    fd_ = fd;
    sectors_ = uint64_t(st.st_size) / 512u;
    path_ = path;
    return true;
}

void DiskImage::Close() {
    if (fd_ < 0) return;
    Flush();
    ::close(fd_);
    fd_ = -1; sectors_ = 0; path_.clear();
}

bool DiskImage::Read(uint64_t sector, uint32_t count, uint8_t* out) {
    if (fd_ < 0 || sector > sectors_ || count > sectors_ - sector) return false;
    size_t left = size_t(count) * 512u;
    off_t at = off_t(sector * 512u);
    while (left) {
        const ssize_t n = ::pread(fd_, out, left, at);
        if (n <= 0) return false;
        out += n; at += n; left -= size_t(n);
    }
    return true;
}

bool DiskImage::Write(uint64_t sector, uint32_t count, const uint8_t* in) {
    if (fd_ < 0 || readOnly_ || sector > sectors_ || count > sectors_ - sector) return false;
    size_t left = size_t(count) * 512u;
    off_t at = off_t(sector * 512u);
    while (left) {
        const ssize_t n = ::pwrite(fd_, in, left, at);
        if (n <= 0) return false;
        in += n; at += n; left -= size_t(n);
    }
    dirty_ = true;
    return true;
}

void DiskImage::Flush() {
    if (fd_ >= 0 && dirty_) { ::fsync(fd_); dirty_ = false; }
}

} // namespace host
