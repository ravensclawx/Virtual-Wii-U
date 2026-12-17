#pragma once
#include <cstdint>
#include <string>

// The contents of a removable medium the person owns (an SD card, a USB drive): a file of 512-byte sectors
// on the Mac. Unlike a dump, it is the person's working copy and is written in place, so the Mac can open
// the same file afterwards (a FAT32 card image mounts in the Finder). A file that cannot be opened for
// writing is opened read-only, and the device that holds it reports itself write-protected.

namespace host {

class DiskImage {
public:
    DiskImage() = default;
    DiskImage(const DiskImage&) = delete;
    DiskImage& operator=(const DiskImage&) = delete;
    ~DiskImage() { Close(); }

    bool Open(const std::string& path);
    void Close();
    bool IsOpen() const { return fd_ >= 0; }
    bool ReadOnly() const { return readOnly_; }
    uint64_t Sectors() const { return sectors_; }
    const std::string& Path() const { return path_; }

    // Whole sectors. False if any lies outside the image or the file cannot be read or written.
    bool Read(uint64_t sector, uint32_t count, uint8_t* out);
    bool Write(uint64_t sector, uint32_t count, const uint8_t* in);
    // Hands what was written to the Mac's disk.
    void Flush();

private:
    int fd_ = -1;
    bool readOnly_ = false, dirty_ = false;
    uint64_t sectors_ = 0;
    std::string path_;
};

} // namespace host
