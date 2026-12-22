#include "host/storage/fat32_folder.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <unordered_set>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#endif

namespace host::storage {

namespace fs = std::filesystem;

namespace {

constexpr uint32_t kSectorSize = 512;
constexpr uint32_t kPartStartLba = 2048;       // 1 MiB aligned (standard SDHC)
constexpr uint32_t kReservedSectors = 32;
constexpr uint32_t kSectorsPerCluster = 64;    // 32 KiB clusters (standard Wii U SDHC)
constexpr uint32_t kClusterBytes = kSectorSize * kSectorsPerCluster;
constexpr uint32_t kFatCount = 2;
constexpr uint32_t kFatEoc = 0x0FFFFFFFu;
constexpr uint32_t kFatMask = 0x0FFFFFFFu;

inline fs::path Utf8Path(const std::string& s) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

inline void Wr16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
inline void Wr32(uint8_t* p, uint32_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24); }
inline uint16_t Rd16(const uint8_t* p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }
inline uint32_t Rd32(const uint8_t* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24); }

uint8_t ShortNameChecksum(const uint8_t name11[11]) {
    uint8_t sum = 0;
    for (int i = 0; i < 11; ++i) sum = uint8_t(((sum & 1u) ? 0x80u : 0u) + (sum >> 1) + name11[i]);
    return sum;
}

std::u16string Utf8ToUtf16(const std::string& s) {
    std::u16string out;
    size_t i = 0;
    while (i < s.size()) {
        uint32_t cp = 0;
        const uint8_t c = uint8_t(s[i]);
        if (c < 0x80) { cp = c; i += 1; }
        else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cp = ((c & 0x1Fu) << 6) | (uint8_t(s[i + 1]) & 0x3Fu);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cp = ((c & 0x0Fu) << 12) | ((uint8_t(s[i + 1]) & 0x3Fu) << 6) | (uint8_t(s[i + 2]) & 0x3Fu);
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
            cp = ((c & 0x07u) << 18) | ((uint8_t(s[i + 1]) & 0x3Fu) << 12) |
                 ((uint8_t(s[i + 2]) & 0x3Fu) << 6) | (uint8_t(s[i + 3]) & 0x3Fu);
            i += 4;
        } else { cp = '?'; i += 1; }
        if (cp <= 0xFFFF) out.push_back(char16_t(cp));
        else {
            cp -= 0x10000;
            out.push_back(char16_t(0xD800 + (cp >> 10)));
            out.push_back(char16_t(0xDC00 + (cp & 0x3FF)));
        }
    }
    return out;
}

std::string Utf16ToUtf8(const std::u16string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        uint32_t cp = s[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
            cp = 0x10000 + (((cp - 0xD800) << 10) | (s[++i] - 0xDC00));
        }
        if (cp < 0x80) out.push_back(char(cp));
        else if (cp < 0x800) {
            out.push_back(char(0xC0 | (cp >> 6)));
            out.push_back(char(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(char(0xE0 | (cp >> 12)));
            out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(char(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(char(0xF0 | (cp >> 18)));
            out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(char(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

bool IsValidShortChar(char c) {
    if (std::isalnum(static_cast<unsigned char>(c))) return true;
    switch (c) {
    case '$': case '%': case '\'': case '-': case '_': case '@': case '~':
    case '`': case '!': case '(': case ')': case '{': case '}': case '^': case '#': case '&':
        return true;
    default: return false;
    }
}

void MakeShortName(const std::string& name, std::unordered_set<std::string>& used, uint8_t out11[11], bool& needLfn) {
    std::string base = name, ext;
    const size_t dot = name.rfind('.');
    if (dot != std::string::npos && dot > 0) {
        base = name.substr(0, dot);
        ext = name.substr(dot + 1);
    }

    auto clean = [&](const std::string& in, size_t maxLen, bool& lossy) {
        std::string r;
        for (char c : in) {
            if (c == ' ' || c == '.') { lossy = true; continue; }
            char u = char(std::toupper(static_cast<unsigned char>(c)));
            if (u != c) lossy = true;
            if (!IsValidShortChar(u)) { u = '_'; lossy = true; }
            if (r.size() < maxLen) r.push_back(u);
            else lossy = true;
        }
        return r;
    };

    bool lossy = false;
    std::string sb = clean(base, 8, lossy);
    std::string se = clean(ext, 3, lossy);
    if (sb.empty()) { sb = "FILE"; lossy = true; }

    auto format11 = [](const std::string& b, const std::string& e, uint8_t dst[11]) {
        std::memset(dst, ' ', 11);
        std::memcpy(dst, b.data(), std::min<size_t>(b.size(), 8));
        std::memcpy(dst + 8, e.data(), std::min<size_t>(e.size(), 3));
    };

    std::string key;
    if (!lossy) {
        format11(sb, se, out11);
        key.assign(reinterpret_cast<const char*>(out11), 11);
        if (used.insert(key).second) { needLfn = false; return; }
    }

    needLfn = true;
    for (int n = 1; n < 999999; ++n) {
        std::string suffix = "~" + std::to_string(n);
        std::string cand = sb.substr(0, sb.size() > 8 - suffix.size() ? 8 - suffix.size() : sb.size()) + suffix;
        format11(cand, se, out11);
        key.assign(reinterpret_cast<const char*>(out11), 11);
        if (used.insert(key).second) return;
    }
}

void AppendLfnEntries(std::vector<uint8_t>& dirBytes, const std::string& name, const uint8_t short11[11]) {
    const std::u16string u16 = Utf8ToUtf16(name);
    const uint8_t csum = ShortNameChecksum(short11);
    const size_t count = (u16.size() + 12) / 13;
    for (size_t idx = count; idx >= 1; --idx) {
        uint8_t ent[32]{};
        ent[0] = uint8_t(idx | (idx == count ? 0x40u : 0u));
        ent[11] = 0x0F; // ATTR_LONG_NAME
        ent[12] = 0;
        ent[13] = csum;
        ent[26] = 0; ent[27] = 0;
        const size_t start = (idx - 1) * 13;
        auto putChar = [&](int slot, size_t pos) {
            uint16_t ch = 0xFFFF;
            if (pos < u16.size()) ch = uint16_t(u16[pos]);
            else if (pos == u16.size()) ch = 0x0000;
            Wr16(ent + slot, ch);
        };
        static constexpr int kOffsets[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
        for (int k = 0; k < 13; ++k) putChar(kOffsets[k], start + size_t(k));
        dirBytes.insert(dirBytes.end(), ent, ent + 32);
    }
}

void AppendShortEntry(std::vector<uint8_t>& dirBytes, const uint8_t short11[11], uint8_t attr,
                      uint32_t firstCluster, uint32_t fileSize) {
    uint8_t ent[32]{};
    std::memcpy(ent, short11, 11);
    ent[11] = attr;
    // Fixed valid FAT date/time: 2025-01-01 00:00:00
    Wr16(ent + 16, uint16_t(((2025 - 1980) << 9) | (1 << 5) | 1));
    Wr16(ent + 18, uint16_t(((2025 - 1980) << 9) | (1 << 5) | 1));
    Wr16(ent + 20, uint16_t(firstCluster >> 16));
    Wr16(ent + 24, uint16_t(((2025 - 1980) << 9) | (1 << 5) | 1));
    Wr16(ent + 26, uint16_t(firstCluster & 0xFFFFu));
    Wr32(ent + 28, fileSize);
    dirBytes.insert(dirBytes.end(), ent, ent + 32);
}

bool CreateSparseImage(const std::string& path, uint64_t totalBytes, std::string& error) {
    fs::path p = Utf8Path(path);
    std::error_code ec;
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
#ifdef _WIN32
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { error = "Could not create SD sync image"; return false; }
    DWORD br = 0;
    DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &br, nullptr);
    LARGE_INTEGER li{};
    li.QuadPart = LONGLONG(totalBytes);
    const bool ok = SetFilePointerEx(h, li, nullptr, FILE_BEGIN) && SetEndOfFile(h);
    CloseHandle(h);
    if (!ok) { error = "Could not size SD sync image"; return false; }
    return true;
#else
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) { error = "Could not create SD sync image"; return false; }
    if (totalBytes > 0) {
        if (fseeko(f, off_t(totalBytes - 1), SEEK_SET) != 0 || std::fputc(0, f) == EOF) {
            std::fclose(f);
            error = "Could not size SD sync image";
            return false;
        }
    }
    std::fclose(f);
    return true;
#endif
}

struct ImageWriter {
    FILE* f = nullptr;
    uint32_t dataStartLba = 0;
    std::vector<uint32_t> fat;
    uint32_t nextCluster = 2;
    uint32_t maxClusters = 0;

    bool WriteAt(uint64_t byteOffset, const void* data, size_t len) {
#ifdef _WIN32
        if (_fseeki64(f, static_cast<long long>(byteOffset), SEEK_SET) != 0) return false;
#else
        if (fseeko(f, off_t(byteOffset), SEEK_SET) != 0) return false;
#endif
        return std::fwrite(data, 1, len, f) == len;
    }

    uint32_t AllocChain(uint32_t count) {
        if (count == 0) return 0;
        if (nextCluster + count > maxClusters + 2) return 0;
        const uint32_t first = nextCluster;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t cur = nextCluster++;
            fat[cur] = (i + 1 < count) ? (cur + 1) : kFatEoc;
        }
        return first;
    }

    bool WriteClusterData(uint32_t firstCluster, const uint8_t* data, size_t len) {
        uint32_t cl = firstCluster;
        size_t pos = 0;
        std::vector<uint8_t> pad(kClusterBytes, 0);
        while (cl >= 2 && cl < maxClusters + 2) {
            const uint64_t lba = uint64_t(dataStartLba) + uint64_t(cl - 2) * kSectorsPerCluster;
            const size_t chunk = std::min<size_t>(kClusterBytes, len > pos ? len - pos : 0);
            if (chunk == kClusterBytes) {
                if (!WriteAt(lba * kSectorSize, data + pos, kClusterBytes)) return false;
            } else {
                std::memset(pad.data(), 0, kClusterBytes);
                if (chunk > 0) std::memcpy(pad.data(), data + pos, chunk);
                if (!WriteAt(lba * kSectorSize, pad.data(), kClusterBytes)) return false;
            }
            pos += chunk;
            const uint32_t next = fat[cl] & kFatMask;
            if (next >= 0x0FFFFFF8u) break;
            cl = next;
        }
        return true;
    }

    bool WriteFileToClusters(uint32_t firstCluster, const fs::path& filePath, uint32_t fileSize) {
        std::ifstream in(filePath, std::ios::binary);
        if (!in) return false;
        std::vector<uint8_t> buf(kClusterBytes);
        uint32_t cl = firstCluster;
        uint32_t rem = fileSize;
        while (cl >= 2 && cl < maxClusters + 2 && rem > 0) {
            const uint32_t chunk = std::min<uint32_t>(kClusterBytes, rem);
            std::memset(buf.data(), 0, kClusterBytes);
            in.read(reinterpret_cast<char*>(buf.data()), std::streamsize(chunk));
            const uint64_t lba = uint64_t(dataStartLba) + uint64_t(cl - 2) * kSectorsPerCluster;
            if (!WriteAt(lba * kSectorSize, buf.data(), kClusterBytes)) return false;
            rem -= chunk;
            const uint32_t next = fat[cl] & kFatMask;
            if (next >= 0x0FFFFFF8u) break;
            cl = next;
        }
        return true;
    }
};

struct DirNode {
    std::string name;
    fs::path hostPath;
    bool isDir = false;
    uint32_t fileSize = 0;
    uint32_t firstCluster = 0;
    std::vector<DirNode> children;
};

void ScanHostDir(const fs::path& dir, DirNode& out, uint64_t& totalDataBytes) {
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        const auto fname = entry.path().filename().u8string();
        std::string name(fname.begin(), fname.end());
        if (name.empty() || name == "." || name == "..") continue;
        // Skip our own hidden sync image if it ever sits inside the folder.
        if (name == ".sd_sync.img") continue;
        DirNode child;
        child.name = std::move(name);
        child.hostPath = entry.path();
        if (entry.is_directory(ec)) {
            child.isDir = true;
            ScanHostDir(entry.path(), child, totalDataBytes);
            out.children.push_back(std::move(child));
        } else if (entry.is_regular_file(ec)) {
            const uint64_t sz = entry.file_size(ec);
            if (ec || sz > 0xFFFFFFFFull) continue; // FAT32 max file size is 4 GiB - 1
            child.fileSize = uint32_t(sz);
            totalDataBytes += ((sz + kClusterBytes - 1) / kClusterBytes) * kClusterBytes;
            out.children.push_back(std::move(child));
        }
    }
    std::sort(out.children.begin(), out.children.end(), [](const DirNode& a, const DirNode& b) {
        return a.name < b.name;
    });
}

bool WriteDirectoryTree(ImageWriter& w, DirNode& node, uint32_t parentCluster, bool isRoot) {
    // 1. Allocate clusters for files and recursively build subdirectories first so we know every firstCluster.
    for (auto& c : node.children) {
        if (c.isDir) {
            // Pre-reserve cluster for child dir? We'll allocate its cluster chain after building its bytes,
            // except '.' and '..' need child's own cluster, so allocate child's first cluster when writing.
            continue;
        }
        if (c.fileSize > 0) {
            const uint32_t clusters = (c.fileSize + kClusterBytes - 1) / kClusterBytes;
            c.firstCluster = w.AllocChain(clusters);
            if (!c.firstCluster) return false;
            if (!w.WriteFileToClusters(c.firstCluster, c.hostPath, c.fileSize)) return false;
        }
    }

    // Estimate directory size to allocate its cluster chain up front (so '.' has the real cluster).
    std::vector<uint8_t> dirBytes;
    if (!isRoot) {
        uint8_t dot[11] = { '.', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' };
        uint8_t dotdot[11] = { '.', '.', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' };
        AppendShortEntry(dirBytes, dot, 0x10, node.firstCluster, 0);
        AppendShortEntry(dirBytes, dotdot, 0x10, parentCluster, 0);
    } else {
        uint8_t vol[11] = { 'V', 'I', 'R', 'T', 'U', 'A', 'L', ' ', 'S', 'D', ' ' };
        AppendShortEntry(dirBytes, vol, 0x08, 0, 0);
    }

    // Reserve directory clusters for subdirectories before writing their entries.
    for (auto& c : node.children) {
        if (!c.isDir) continue;
        // Calculate how many bytes the child directory needs (dot + dotdot + entries).
        size_t estEntries = 2;
        for (const auto& gc : c.children) estEntries += 1 + ((Utf8ToUtf16(gc.name).size() + 12) / 13);
        const uint32_t clCount = std::max<uint32_t>(1u, uint32_t((estEntries * 32 + kClusterBytes - 1) / kClusterBytes));
        c.firstCluster = w.AllocChain(clCount);
        if (!c.firstCluster) return false;
    }

    std::unordered_set<std::string> usedShort;
    for (auto& c : node.children) {
        uint8_t short11[11];
        bool needLfn = false;
        MakeShortName(c.name, usedShort, short11, needLfn);
        if (needLfn) AppendLfnEntries(dirBytes, c.name, short11);
        AppendShortEntry(dirBytes, short11, c.isDir ? 0x10 : 0x20, c.firstCluster, c.isDir ? 0 : c.fileSize);
    }

    // If this directory grew larger than its pre-allocated chain (possible for root or huge dirs), extend chain.
    const uint32_t needed = std::max<uint32_t>(1u, uint32_t((dirBytes.size() + kClusterBytes - 1) / kClusterBytes));
    uint32_t have = 1;
    uint32_t tail = node.firstCluster;
    while ((w.fat[tail] & kFatMask) < 0x0FFFFFF8u) { tail = w.fat[tail] & kFatMask; have++; }
    if (needed > have) {
        const uint32_t extra = w.AllocChain(needed - have);
        if (!extra) return false;
        w.fat[tail] = extra;
    }

    if (!w.WriteClusterData(node.firstCluster, dirBytes.data(), dirBytes.size())) return false;

    for (auto& c : node.children) {
        if (c.isDir) {
            if (!WriteDirectoryTree(w, c, isRoot ? 0u : node.firstCluster, false)) return false;
        }
    }
    return true;
}

// ---- FAT32 reader for SyncFat32ToFolder ----
struct Fat32Reader {
    FILE* f = nullptr;
    uint32_t partStartLba = 0;
    uint32_t sectorsPerCluster = 0;
    uint32_t bytesPerSector = 512;
    uint32_t fatStartLba = 0;
    uint32_t dataStartLba = 0;
    uint32_t rootCluster = 2;
    uint32_t totalClusters = 0;
    std::vector<uint32_t> fat;

    bool ReadAt(uint64_t byteOffset, void* dst, size_t len) const {
#ifdef _WIN32
        if (_fseeki64(f, static_cast<long long>(byteOffset), SEEK_SET) != 0) return false;
#else
        if (fseeko(f, off_t(byteOffset), SEEK_SET) != 0) return false;
#endif
        return std::fread(dst, 1, len, f) == len;
    }

    bool Init() {
        uint8_t sec[512]{};
        if (!ReadAt(0, sec, 512)) return false;
        if (sec[510] != 0x55 || sec[511] != 0xAA) return false;
        // Detect MBR vs superfloppy VBR
        if (std::memcmp(sec + 82, "FAT32   ", 8) == 0) {
            partStartLba = 0;
        } else {
            partStartLba = Rd32(sec + 446 + 8);
            if (!ReadAt(uint64_t(partStartLba) * 512, sec, 512)) return false;
            if (sec[510] != 0x55 || sec[511] != 0xAA) return false;
        }
        bytesPerSector = Rd16(sec + 11);
        sectorsPerCluster = sec[13];
        const uint32_t reserved = Rd16(sec + 14);
        const uint32_t numFats = sec[16];
        const uint32_t fatSz = Rd32(sec + 36);
        rootCluster = Rd32(sec + 44);
        const uint32_t totalSec = Rd32(sec + 32);
        if (bytesPerSector != 512 || !sectorsPerCluster || !fatSz || rootCluster < 2) return false;
        fatStartLba = partStartLba + reserved;
        dataStartLba = fatStartLba + numFats * fatSz;
        totalClusters = (totalSec - reserved - numFats * fatSz) / sectorsPerCluster;
        fat.resize(size_t(fatSz) * 128);
        return ReadAt(uint64_t(fatStartLba) * 512, fat.data(), fat.size() * 4);
    }

    std::vector<uint8_t> ReadChain(uint32_t firstCluster, uint32_t maxBytes = 0xFFFFFFFFu) const {
        std::vector<uint8_t> out;
        if (firstCluster < 2 || firstCluster >= totalClusters + 2) return out;
        const uint32_t clBytes = sectorsPerCluster * bytesPerSector;
        uint32_t cl = firstCluster;
        uint32_t safety = 0;
        while (cl >= 2 && cl < totalClusters + 2 && safety++ < totalClusters) {
            const uint32_t need = maxBytes == 0xFFFFFFFFu ? clBytes : std::min<uint32_t>(clBytes, maxBytes - uint32_t(out.size()));
            if (need == 0) break;
            const size_t oldSz = out.size();
            out.resize(oldSz + need);
            const uint64_t lba = uint64_t(dataStartLba) + uint64_t(cl - 2) * sectorsPerCluster;
            if (!ReadAt(lba * bytesPerSector, out.data() + oldSz, need)) break;
            if (maxBytes != 0xFFFFFFFFu && out.size() >= maxBytes) break;
            const uint32_t next = fat[cl] & kFatMask;
            if (next >= 0x0FFFFFF8u || next < 2) break;
            cl = next;
        }
        return out;
    }
};

std::string DecodeShortName(const uint8_t ent[32]) {
    std::string base(reinterpret_cast<const char*>(ent), 8);
    std::string ext(reinterpret_cast<const char*>(ent + 8), 3);
    while (!base.empty() && base.back() == ' ') base.pop_back();
    while (!ext.empty() && ext.back() == ' ') ext.pop_back();
    if (ent[12] & 0x08u) for (char& c : base) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (ent[12] & 0x10u) for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
    return ext.empty() ? base : (base + "." + ext);
}

void SyncDirFromFat(const Fat32Reader& r, uint32_t cluster, const fs::path& hostDir) {
    std::error_code ec;
    fs::create_directories(hostDir, ec);
    const auto raw = r.ReadChain(cluster);
    std::set<std::string> seenLower;

    std::vector<std::u16string> lfnParts;
    uint8_t lfnChecksum = 0;
    bool lfnActive = false;

    for (size_t off = 0; off + 32 <= raw.size(); off += 32) {
        const uint8_t* ent = raw.data() + off;
        if (ent[0] == 0x00) break;
        if (ent[0] == 0xE5) { lfnActive = false; lfnParts.clear(); continue; }
        const uint8_t attr = ent[11];
        if (attr == 0x0F) {
            const uint8_t seq = ent[0];
            if (seq & 0x40u) {
                lfnParts.assign(seq & 0x3Fu, {});
                lfnChecksum = ent[13];
                lfnActive = true;
            }
            const size_t idx = (seq & 0x3Fu);
            if (lfnActive && idx >= 1 && idx <= lfnParts.size() && ent[13] == lfnChecksum) {
                std::u16string part;
                static constexpr int kOffsets[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
                for (int k = 0; k < 13; ++k) {
                    const uint16_t ch = Rd16(ent + kOffsets[k]);
                    if (ch == 0x0000 || ch == 0xFFFF) break;
                    part.push_back(char16_t(ch));
                }
                lfnParts[idx - 1] = std::move(part);
            } else {
                lfnActive = false;
                lfnParts.clear();
            }
            continue;
        }
        if (attr & 0x08u) { lfnActive = false; lfnParts.clear(); continue; } // volume label

        std::string name;
        if (lfnActive && ShortNameChecksum(ent) == lfnChecksum) {
            std::u16string full;
            for (const auto& p : lfnParts) full += p;
            name = Utf16ToUtf8(full);
        }
        lfnActive = false;
        lfnParts.clear();
        if (name.empty()) name = DecodeShortName(ent);
        if (name == "." || name == ".." || name.empty()) continue;
        // Reject path traversal characters.
        if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos) continue;

        std::string low = name;
        for (char& c : low) c = char(std::tolower(static_cast<unsigned char>(c)));
        seenLower.insert(low);

        const uint32_t firstCl = (uint32_t(Rd16(ent + 20)) << 16) | Rd16(ent + 26);
        const uint32_t fileSize = Rd32(ent + 28);
        const fs::path target = hostDir / Utf8Path(name);

        if (attr & 0x10u) {
            if (firstCl >= 2) SyncDirFromFat(r, firstCl, target);
        } else {
            const auto data = fileSize ? r.ReadChain(firstCl, fileSize) : std::vector<uint8_t>{};
            bool same = false;
            if (fs::is_regular_file(target, ec) && fs::file_size(target, ec) == data.size()) {
                std::ifstream cur(target, std::ios::binary);
                std::vector<uint8_t> existing(data.size());
                if (cur && (data.empty() || cur.read(reinterpret_cast<char*>(existing.data()), std::streamsize(data.size())))) {
                    same = (existing == data);
                }
            }
            if (!same) {
                std::ofstream out(target, std::ios::binary | std::ios::trunc);
                if (out && !data.empty()) out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
            }
        }
    }

    // Remove host entries that were deleted by the console.
    for (const auto& entry : fs::directory_iterator(hostDir, ec)) {
        const auto fname = entry.path().filename().u8string();
        std::string name(fname.begin(), fname.end());
        if (name == ".sd_sync.img") continue;
        std::string low = name;
        for (char& c : low) c = char(std::tolower(static_cast<unsigned char>(c)));
        if (seenLower.find(low) == seenLower.end()) {
            fs::remove_all(entry.path(), ec);
        }
    }
}

} // namespace

bool PackFolderToFat32(const std::string& folderPath, const std::string& imagePath, std::string& error) {
    std::error_code ec;
    const fs::path rootPath = Utf8Path(folderPath);
    fs::create_directories(rootPath, ec);
    if (!fs::is_directory(rootPath, ec)) {
        error = "SD card folder does not exist: " + folderPath;
        return false;
    }

    DirNode root;
    root.isDir = true;
    root.hostPath = rootPath;
    uint64_t totalDataBytes = 0;
    ScanHostDir(rootPath, root, totalDataBytes);

    // Choose virtual SDHC capacity: at least 4 GiB, or enough for folder + 1 GiB headroom (up to 32 GiB).
    uint64_t capBytes = 4ull << 30;
    const uint64_t needBytes = totalDataBytes + (1ull << 30);
    while (capBytes < needBytes && capBytes < (32ull << 30)) capBytes <<= 1;
    const uint32_t totalSectors = uint32_t(capBytes / kSectorSize);
    const uint32_t partSectors = totalSectors - kPartStartLba;

    // Solve FAT size in sectors for FAT32.
    uint32_t fatSectors = 1;
    for (int i = 0; i < 4; ++i) {
        const uint32_t dataSec = partSectors - kReservedSectors - kFatCount * fatSectors;
        const uint32_t clusters = dataSec / kSectorsPerCluster;
        fatSectors = ((clusters + 2) * 4 + kSectorSize - 1) / kSectorSize;
    }
    const uint32_t dataStartLba = kPartStartLba + kReservedSectors + kFatCount * fatSectors;
    const uint32_t totalClusters = (partSectors - kReservedSectors - kFatCount * fatSectors) / kSectorsPerCluster;

    if (!CreateSparseImage(imagePath, capBytes, error)) return false;

    ImageWriter w;
#ifdef _WIN32
    w.f = _wfopen(Utf8Path(imagePath).c_str(), L"r+b");
#else
    w.f = std::fopen(imagePath.c_str(), "r+b");
#endif
    if (!w.f) { error = "Could not open SD sync image for writing"; return false; }
    w.dataStartLba = dataStartLba;
    w.maxClusters = totalClusters;
    w.fat.assign(size_t(fatSectors) * 128, 0);
    w.fat[0] = 0x0FFFFFF8u;
    w.fat[1] = 0x0FFFFFFFu;
    root.firstCluster = w.AllocChain(1); // Cluster 2 = root directory

    const bool treeOk = WriteDirectoryTree(w, root, 0, true);
    if (!treeOk) {
        std::fclose(w.f);
        error = "SD card folder exceeded virtual SDHC capacity";
        return false;
    }

    // Write MBR (sector 0)
    uint8_t mbr[512]{};
    mbr[446 + 4] = 0x0C; // FAT32 LBA
    Wr32(mbr + 446 + 8, kPartStartLba);
    Wr32(mbr + 446 + 12, partSectors);
    mbr[510] = 0x55; mbr[511] = 0xAA;
    w.WriteAt(0, mbr, 512);

    // Write FAT32 VBR (sector 2048 and backup at 2054)
    uint8_t vbr[512]{};
    vbr[0] = 0xEB; vbr[1] = 0x58; vbr[2] = 0x90;
    std::memcpy(vbr + 3, "MSDOS5.0", 8);
    Wr16(vbr + 11, kSectorSize);
    vbr[13] = uint8_t(kSectorsPerCluster);
    Wr16(vbr + 14, kReservedSectors);
    vbr[16] = uint8_t(kFatCount);
    vbr[21] = 0xF8;
    Wr16(vbr + 24, 63);
    Wr16(vbr + 26, 255);
    Wr32(vbr + 28, kPartStartLba);
    Wr32(vbr + 32, partSectors);
    Wr32(vbr + 36, fatSectors);
    Wr32(vbr + 44, 2); // Root cluster
    Wr16(vbr + 48, 1); // FSInfo sector
    Wr16(vbr + 50, 6); // Backup boot sector
    vbr[64] = 0x80;
    vbr[66] = 0x29;
    Wr32(vbr + 67, 0x56575531u);
    std::memcpy(vbr + 71, "VIRTUAL SD ", 11);
    std::memcpy(vbr + 82, "FAT32   ", 8);
    vbr[510] = 0x55; vbr[511] = 0xAA;
    w.WriteAt(uint64_t(kPartStartLba) * kSectorSize, vbr, 512);
    w.WriteAt(uint64_t(kPartStartLba + 6) * kSectorSize, vbr, 512);

    // Write FSInfo (sector 2049 and backup at 2055)
    uint8_t fsi[512]{};
    Wr32(fsi + 0, 0x41615252u);
    Wr32(fsi + 484, 0x61417272u);
    const uint32_t usedClusters = w.nextCluster - 2;
    Wr32(fsi + 488, totalClusters > usedClusters ? totalClusters - usedClusters : 0u);
    Wr32(fsi + 492, w.nextCluster);
    Wr32(fsi + 508, 0xAA550000u);
    w.WriteAt(uint64_t(kPartStartLba + 1) * kSectorSize, fsi, 512);
    w.WriteAt(uint64_t(kPartStartLba + 7) * kSectorSize, fsi, 512);

    // Write FAT1 and FAT2
    const uint64_t fat1Off = uint64_t(kPartStartLba + kReservedSectors) * kSectorSize;
    const uint64_t fat2Off = fat1Off + uint64_t(fatSectors) * kSectorSize;
    w.WriteAt(fat1Off, w.fat.data(), w.fat.size() * 4);
    w.WriteAt(fat2Off, w.fat.data(), w.fat.size() * 4);

    std::fflush(w.f);
    std::fclose(w.f);
    return true;
}

bool SyncFat32ToFolder(const std::string& imagePath, const std::string& folderPath, std::string& error) {
    Fat32Reader r;
#ifdef _WIN32
    r.f = _wfopen(Utf8Path(imagePath).c_str(), L"rb");
#else
    r.f = std::fopen(imagePath.c_str(), "rb");
#endif
    if (!r.f) { error = "Could not open SD sync image for reading"; return false; }
    if (!r.Init()) {
        std::fclose(r.f);
        error = "Invalid FAT32 filesystem in SD sync image";
        return false;
    }
    SyncDirFromFat(r, r.rootCluster, Utf8Path(folderPath));
    std::fclose(r.f);
    return true;
}

} // namespace host::storage
