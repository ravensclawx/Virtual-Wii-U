#include "provision/isfs_builder.h"
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include "host/posix.h"

namespace provision {

namespace {

constexpr uint32_t kPageData = 2048;
constexpr uint32_t kPageSpare = 64;
constexpr uint32_t kPageTotal = kPageData + kPageSpare; // 2112
constexpr uint32_t kPagesPerCluster = 8;
constexpr uint32_t kClusterBytes = kPageData * kPagesPerCluster; // 16384
constexpr uint32_t kTotalClusters = 32768;
constexpr uint32_t kSuperClusters = 16;
constexpr uint32_t kTotalPages = kTotalClusters * kPagesPerCluster; // 262144
constexpr uint64_t kImageBytes = uint64_t(kTotalPages) * kPageTotal; // 0x21000000

constexpr uint16_t kFatFree = 0xFFFE;
constexpr uint16_t kFatEnd = 0xFFFB;
constexpr uint16_t kFatReserved = 0xFFFC;

void PutBe16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
void PutBe32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}

uint16_t GetBe16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
uint32_t GetBe32(const uint8_t* p) { return uint32_t(GetBe16(p)) << 16 | GetBe16(p + 2); }

uint8_t Parity(uint8_t x) {
    uint8_t p = 0;
    while (x) { p ^= (x & 1u); x >>= 1; }
    return p;
}

// Standard Wii / Wii U 512-byte sector Hamming ECC (4 x 4 bytes at spare[0x30..0x3F]).
void ComputePageEcc(const uint8_t data[kPageData], uint8_t eccOut[16]) {
    for (int k = 0; k < 4; k++) {
        uint8_t a[12][2] = {};
        const uint8_t* sec = data + k * 512;
        for (int i = 0; i < 512; i++) {
            const uint8_t x = sec[i];
            for (int j = 0; j < 9; j++) a[3 + j][(i >> j) & 1] ^= x;
        }
        const uint8_t x = uint8_t(a[3][0] ^ a[3][1]);
        a[0][0] = x & 0x55u; a[0][1] = x & 0xAAu;
        a[1][0] = x & 0x33u; a[1][1] = x & 0xCCu;
        a[2][0] = x & 0x0Fu; a[2][1] = x & 0xF0u;
        uint32_t a0 = 0, a1 = 0;
        for (int j = 0; j < 12; j++) {
            a0 |= uint32_t(Parity(a[j][0])) << j;
            a1 |= uint32_t(Parity(a[j][1])) << j;
        }
        eccOut[k * 4 + 0] = uint8_t(a0 & 0xFF);
        eccOut[k * 4 + 1] = uint8_t((a0 >> 8) & 0xFF);
        eccOut[k * 4 + 2] = uint8_t(a1 & 0xFF);
        eccOut[k * 4 + 3] = uint8_t((a1 >> 8) & 0xFF);
    }
}

void ComputeHmacSha1(const uint8_t key[20], const uint8_t seed[64], const uint8_t* data, size_t len, uint8_t out[20]) {
    EVP_MAC* mac = EVP_MAC_fetch(nullptr, "HMAC", nullptr);
    EVP_MAC_CTX* ctx = EVP_MAC_CTX_new(mac);
    OSSL_PARAM params[2] = {
        OSSL_PARAM_construct_utf8_string("digest", const_cast<char*>("SHA1"), 0),
        OSSL_PARAM_construct_end()
    };
    EVP_MAC_init(ctx, key, 20, params);
    EVP_MAC_update(ctx, seed, 64);
    EVP_MAC_update(ctx, data, len);
    size_t outl = 0;
    EVP_MAC_final(ctx, out, &outl, 20);
    EVP_MAC_CTX_free(ctx);
    EVP_MAC_free(mac);
}

void Aes128CbcEncrypt(const uint8_t key[16], const uint8_t* in, uint8_t* out, size_t len) {
    static const uint8_t kZeroIv[16] = {};
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    int outl = 0, finl = 0;
    EVP_EncryptInit_ex(ctx, EVP_aes_128_cbc(), nullptr, key, kZeroIv);
    EVP_CIPHER_CTX_set_padding(ctx, 0);
    EVP_EncryptUpdate(ctx, out, &outl, in, static_cast<int>(len));
    EVP_EncryptFinal_ex(ctx, out + outl, &finl);
    EVP_CIPHER_CTX_free(ctx);
}

void Aes128CbcDecrypt(const uint8_t key[16], const uint8_t* in, uint8_t* out, size_t len) {
    static const uint8_t kZeroIv[16] = {};
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    int outl = 0, finl = 0;
    EVP_DecryptInit_ex(ctx, EVP_aes_128_cbc(), nullptr, key, kZeroIv);
    EVP_CIPHER_CTX_set_padding(ctx, 0);
    EVP_DecryptUpdate(ctx, out, &outl, in, static_cast<int>(len));
    EVP_DecryptFinal_ex(ctx, out + outl, &finl);
    EVP_CIPHER_CTX_free(ctx);
}

std::vector<uint8_t> EncodeFileCluster(const uint8_t aesKey[16], const uint8_t hmacKey[20], uint32_t uid,
                                       const std::string& name, uint32_t seq, uint32_t fstIndex, const uint8_t* plain) {
    // File cluster HMAC seed (64 bytes): uid(4) + name(12) + iblk(4) + ifst(4) + x3(4) + 36 zeros
    uint8_t seed[64] = {};
    PutBe32(&seed[0], uid);
    std::memcpy(&seed[4], name.c_str(), std::min<size_t>(12, name.size()));
    PutBe32(&seed[16], seq);
    PutBe32(&seed[20], fstIndex);
    PutBe32(&seed[24], 0u);
    uint8_t hmac[20] = {};
    ComputeHmacSha1(hmacKey, seed, plain, kClusterBytes, hmac);

    std::vector<uint8_t> encCl(kClusterBytes), pages(kPagesPerCluster * kPageTotal);
    Aes128CbcEncrypt(aesKey, plain, encCl.data(), kClusterBytes);
    for (uint32_t p = 0; p < kPagesPerCluster; p++) {
        uint8_t* page = &pages[p * kPageTotal];
        uint8_t* spare = page + kPageData;
        std::memcpy(page, &encCl[p * kPageData], kPageData);
        spare[0] = 0xFF;
        if (p == 6) {
            std::memcpy(&spare[1], hmac, 20);
            std::memcpy(&spare[21], hmac, 12);
        } else if (p == 7) {
            std::memcpy(&spare[1], hmac + 12, 8);
        }
        ComputePageEcc(page, &spare[0x30]);
    }
    return pages;
}

bool WritePageAt(int fd, uint32_t pageIdx, const uint8_t data[kPageData], const uint8_t spare[kPageSpare]) {
    uint8_t full[kPageTotal];
    std::memcpy(full, data, kPageData);
    std::memcpy(full + kPageData, spare, kPageSpare);
    const off_t off = off_t(pageIdx) * kPageTotal;
    return ::pwrite(fd, full, kPageTotal, off) == ssize_t(kPageTotal);
}

} // namespace

IsfsBuilder::IsfsBuilder(bool isWiiUSlc, const std::array<uint8_t, 16>& aesKey, const std::array<uint8_t, 20>& hmacKey)
    : isWiiUSlc_(isWiiUSlc), aesKey_(aesKey), hmacKey_(hmacKey) {
    Node root;
    root.name = "/";
    root.isDir = true;
    root.attr = 0x02;
    nodes_.push_back(std::move(root));
}

int IsfsBuilder::FindChild(int dirIdx, const std::string& name) const {
    int c = nodes_[size_t(dirIdx)].firstChild;
    while (c >= 0) {
        if (nodes_[size_t(c)].name == name) return c;
        c = nodes_[size_t(c)].nextSibling;
    }
    return -1;
}

int IsfsBuilder::EnsureDir(const std::string& path, uint8_t attr, uint32_t uid, uint16_t gid) {
    int cur = 0;
    size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') i++;
        if (i >= path.size()) break;
        size_t j = path.find('/', i);
        if (j == std::string::npos) j = path.size();
        std::string part = path.substr(i, j - i);
        if (part.size() > 12) part.resize(12);
        int child = FindChild(cur, part);
        if (child < 0) {
            Node n;
            n.name = part;
            n.isDir = true;
            n.attr = (j == path.size()) ? attr : 0x02;
            n.uid = (j == path.size()) ? uid : 0;
            n.gid = (j == path.size()) ? gid : 0;
            n.nextSibling = nodes_[size_t(cur)].firstChild;
            child = int(nodes_.size());
            nodes_[size_t(cur)].firstChild = child;
            nodes_.push_back(std::move(n));
        }
        cur = child;
        i = j;
    }
    return cur;
}

void IsfsBuilder::Mkdir(const std::string& path, uint8_t attr, uint32_t uid, uint16_t gid) {
    EnsureDir(path, attr, uid, gid);
}

void IsfsBuilder::AddFile(const std::string& path, std::vector<uint8_t> data,
                          uint8_t attr, uint32_t uid, uint16_t gid) {
    const size_t slash = path.find_last_of('/');
    const std::string dirPath = (slash == std::string::npos || slash == 0) ? "/" : path.substr(0, slash);
    std::string fname = (slash == std::string::npos) ? path : path.substr(slash + 1);
    if (fname.size() > 12) fname.resize(12);

    const int dir = EnsureDir(dirPath, 0x02, 0, 0);
    const uint32_t sz = uint32_t(data.size());
    int existing = FindChild(dir, fname);
    if (existing >= 0) {
        nodes_[size_t(existing)].data = std::move(data);
        nodes_[size_t(existing)].totalSize = sz;
        nodes_[size_t(existing)].raw = false;
        nodes_[size_t(existing)].attr = attr;
        nodes_[size_t(existing)].uid = uid;
        nodes_[size_t(existing)].gid = gid;
        return;
    }
    Node n;
    n.name = fname;
    n.isDir = false;
    n.raw = false;
    n.attr = attr;
    n.uid = uid;
    n.gid = gid;
    n.totalSize = sz;
    n.data = std::move(data);
    n.nextSibling = nodes_[size_t(dir)].firstChild;
    const int idx = int(nodes_.size());
    nodes_[size_t(dir)].firstChild = idx;
    nodes_.push_back(std::move(n));
}

void IsfsBuilder::AddRawFile(const std::string& path, std::vector<uint8_t> headData, uint32_t totalSize,
                             uint8_t attr, uint32_t uid, uint16_t gid) {
    const size_t slash = path.find_last_of('/');
    const std::string dirPath = (slash == std::string::npos || slash == 0) ? "/" : path.substr(0, slash);
    std::string fname = (slash == std::string::npos) ? path : path.substr(slash + 1);
    if (fname.size() > 12) fname.resize(12);

    const int dir = EnsureDir(dirPath, 0x02, 0, 0);
    int existing = FindChild(dir, fname);
    if (existing >= 0) {
        nodes_[size_t(existing)].data = std::move(headData);
        nodes_[size_t(existing)].totalSize = totalSize;
        nodes_[size_t(existing)].raw = true;
        nodes_[size_t(existing)].attr = attr;
        nodes_[size_t(existing)].uid = uid;
        nodes_[size_t(existing)].gid = gid;
        return;
    }
    Node n;
    n.name = fname;
    n.isDir = false;
    n.raw = true;
    n.attr = attr;
    n.uid = uid;
    n.gid = gid;
    n.totalSize = totalSize;
    n.data = std::move(headData);
    n.nextSibling = nodes_[size_t(dir)].firstChild;
    const int idx = int(nodes_.size());
    nodes_[size_t(dir)].firstChild = idx;
    nodes_.push_back(std::move(n));
}

void IsfsBuilder::SetBoot1Image(std::vector<uint8_t> img) {
    boot1Image_ = std::move(img);
}

bool IsfsBuilder::WriteImage(const std::string& outputPath, std::string& error) const {
    if (nodes_.size() > 6143) {
        error = "ISFS FST entry limit exceeded";
        return false;
    }

    int fd = ::open(outputPath.c_str(), O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (fd < 0) {
        error = "Cannot create " + outputPath;
        return false;
    }

    // Pre-fill all 512 MiB with 0xFF (erased NAND flash). Writing 8 MiB chunks takes ~0.15 s on Apple Silicon.
    {
        std::vector<uint8_t> erased(8 * 1024 * 1024, 0xFF);
        uint64_t written = 0;
        while (written < kImageBytes) {
            const size_t chunk = size_t(std::min<uint64_t>(erased.size(), kImageBytes - written));
            if (::pwrite(fd, erased.data(), chunk, off_t(written)) != ssize_t(chunk)) {
                ::close(fd);
                error = "Failed writing erased NAND image " + outputPath;
                return false;
            }
            written += chunk;
        }
    }

    const uint32_t superCount = isWiiUSlc_ ? 64u : 16u;
    const uint32_t superStart = kTotalClusters - superCount * kSuperClusters; // 0x7C00 (SLC) or 0x7F00 (SLCCMPT)
    const uint32_t dataEnd = superStart - (isWiiUSlc_ ? 0x300u : 0x100u);     // wear-leveling reserved pool

    std::vector<uint16_t> fat(kTotalClusters, kFatFree);
    // Reserve blocks 0..7 (clusters 0..0x3F, boot1 area), wear-leveling pool, and all superblock slots (0xFFFC).
    for (uint32_t c = 0; c < 0x40; c++) fat[c] = kFatReserved;
    for (uint32_t c = dataEnd; c < kTotalClusters; c++) fat[c] = kFatReserved;

    // Write boot1 Ancast binary into raw SLC blocks 0 and 1 (pages 0..63 and 64..127, 128 KiB each, ECC-only).
    // Matches SEEPROM boot1_params (sector 0x1000 -> block 0) and boot1_copy_params (sector 0x1001 -> block 1).
    if (isWiiUSlc_ && !boot1Image_.empty()) {
        constexpr uint32_t kPagesPerBlock = 64;
        constexpr uint32_t kBlockBytes = kPagesPerBlock * kPageData; // 131072 (128 KiB)
        std::vector<uint8_t> blk(kBlockBytes, 0);
        std::memcpy(blk.data(), boot1Image_.data(), std::min<size_t>(boot1Image_.size(), kBlockBytes));
        for (uint32_t copy = 0; copy < 2; copy++) {
            for (uint32_t p = 0; p < kPagesPerBlock; p++) {
                uint8_t spare[kPageSpare] = {};
                spare[0] = 0xFF;
                const uint8_t* pgData = blk.data() + p * kPageData;
                ComputePageEcc(pgData, &spare[0x30]);
                if (!WritePageAt(fd, copy * kPagesPerBlock + p, pgData, spare)) {
                    ::close(fd);
                    error = "Failed writing boot1 block to " + outputPath;
                    return false;
                }
            }
        }
    }

    uint32_t nextCluster = 0x40;
    std::vector<uint16_t> firstCluster(nodes_.size(), 0xFFFF);

    // Precompute a 1-cluster (8 pages = 16,896 bytes) zero-data raw NAND block for fast zero-tail writes (scfm.img).
    std::vector<uint8_t> rawZeroCluster(kPagesPerCluster * kPageTotal, 0);
    for (uint32_t p = 0; p < kPagesPerCluster; p++) {
        rawZeroCluster[p * kPageTotal + kPageData] = 0xFF; // valid block marker; ECC of all-zero data is all zeros
    }

    // Write every file's clusters (AES-128-CBC encrypted + HMAC + Hamming ECC, or raw ECC-only for scfm.img)
    std::vector<uint8_t> plainCl(kClusterBytes);
    for (size_t idx = 0; idx < nodes_.size(); idx++) {
        const Node& n = nodes_[idx];
        if (n.isDir) continue;
        if (n.totalSize == 0) {
            firstCluster[idx] = kFatEnd;
            continue;
        }
        const uint32_t numCl = uint32_t((uint64_t(n.totalSize) + kClusterBytes - 1) / kClusterBytes);
        if (nextCluster + numCl > dataEnd) {
            ::close(fd);
            error = "ISFS NAND out of space";
            return false;
        }
        firstCluster[idx] = uint16_t(nextCluster);
        for (uint32_t seq = 0; seq < numCl; seq++) {
            const uint32_t cl = nextCluster++;
            fat[cl] = (seq + 1 < numCl) ? uint16_t(nextCluster) : kFatEnd;

            const size_t srcOff = size_t(seq) * kClusterBytes;
            if (n.raw && srcOff >= n.data.size()) {
                // Fast path: raw unencrypted zero cluster (e.g. /scfm.img 128 MiB cache body)
                const off_t off = off_t(cl * kPagesPerCluster) * kPageTotal;
                if (::pwrite(fd, rawZeroCluster.data(), rawZeroCluster.size(), off) != ssize_t(rawZeroCluster.size())) {
                    ::close(fd);
                    error = "Failed writing raw zero cluster to " + outputPath;
                    return false;
                }
                continue;
            }

            std::memset(plainCl.data(), 0, kClusterBytes);
            if (srcOff < n.data.size()) {
                const size_t copyLen = std::min<size_t>(kClusterBytes, n.data.size() - srcOff);
                std::memcpy(plainCl.data(), n.data.data() + srcOff, copyLen);
            }

            if (n.raw) {
                for (uint32_t p = 0; p < kPagesPerCluster; p++) {
                    uint8_t spare[kPageSpare] = {};
                    spare[0] = 0xFF;
                    const uint8_t* pgData = plainCl.data() + p * kPageData;
                    ComputePageEcc(pgData, &spare[0x30]);
                    if (!WritePageAt(fd, cl * kPagesPerCluster + p, pgData, spare)) {
                        ::close(fd);
                        error = "Failed writing raw cluster to " + outputPath;
                        return false;
                    }
                }
                continue;
            }

            const auto pages = EncodeFileCluster(aesKey_.data(), hmacKey_.data(), n.uid, n.name, seq, uint32_t(idx), plainCl.data());
            for (uint32_t p = 0; p < kPagesPerCluster; p++) {
                const uint8_t* page = &pages[p * kPageTotal];
                if (!WritePageAt(fd, cl * kPagesPerCluster + p, page, page + kPageData)) {
                    ::close(fd);
                    error = "Failed writing file cluster to " + outputPath;
                    return false;
                }
            }
        }
    }

    // Build 256 KiB superblock (16 clusters)
    std::vector<uint8_t> sb(kSuperClusters * kClusterBytes, 0);
    std::memcpy(&sb[0], isWiiUSlc_ ? "SFS!" : "SFFS", 4);
    PutBe32(&sb[4], 1u); // generation = 1
    PutBe32(&sb[8], 0u);
    for (uint32_t c = 0; c < kTotalClusters; c++) PutBe16(&sb[0x0C + c * 2], fat[c]);

    const size_t fstOff = 0x1000C;
    for (size_t idx = 0; idx < nodes_.size(); idx++) {
        const Node& n = nodes_[idx];
        uint8_t* e = &sb[fstOff + idx * 32];
        std::memcpy(e, n.name.c_str(), std::min<size_t>(12, n.name.size()));
        e[12] = n.attr;
        e[13] = 0;
        const uint16_t sub = n.isDir ? uint16_t(n.firstChild >= 0 ? n.firstChild : 0xFFFF) : firstCluster[idx];
        const uint16_t sib = uint16_t(n.nextSibling >= 0 ? n.nextSibling : 0xFFFF);
        PutBe16(e + 14, sub);
        PutBe16(e + 16, sib);
        PutBe32(e + 18, n.isDir ? 0u : n.totalSize);
        PutBe32(e + 22, n.uid);
        PutBe16(e + 26, n.gid);
        PutBe32(e + 28, 0u);
    }

    // Write superblock to slot 0 (cluster `superStart`) with superblock HMAC + ECC
    uint8_t sbSeed[64] = {};
    PutBe16(&sbSeed[0x12], uint16_t(superStart));
    uint8_t sbHmac[20] = {};
    ComputeHmacSha1(hmacKey_.data(), sbSeed, sb.data(), sb.size(), sbHmac);

    const uint32_t totalSbPages = kSuperClusters * kPagesPerCluster; // 128
    for (uint32_t p = 0; p < totalSbPages; p++) {
        uint8_t spare[kPageSpare] = {};
        spare[0] = 0xFF;
        if (p == totalSbPages - 2) {
            std::memcpy(&spare[1], sbHmac, 20);
            std::memcpy(&spare[21], sbHmac, 12);
        } else if (p == totalSbPages - 1) {
            std::memcpy(&spare[1], sbHmac + 12, 8);
        }
        const uint8_t* pgData = sb.data() + p * kPageData;
        ComputePageEcc(pgData, &spare[0x30]);
        if (!WritePageAt(fd, superStart * kPagesPerCluster + p, pgData, spare)) {
            ::close(fd);
            error = "Failed writing superblock to " + outputPath;
            return false;
        }
    }

    ::fsync(fd);
    ::close(fd);
    return true;
}

bool RepairWirelessCountry(const std::array<uint8_t, 16>& aesKey, const std::array<uint8_t, 20>& hmacKey,
                           const std::function<void(uint32_t page, uint8_t* out)>& readPage,
                           const std::function<void(uint32_t page, const uint8_t* in)>& writePage) {
    auto readClusters = [&](uint32_t first, uint32_t count) {
        std::vector<uint8_t> data(size_t(count) * kClusterBytes);
        uint8_t page[kPageTotal];
        for (uint32_t p = 0; p < count * kPagesPerCluster; p++) {
            readPage(first * kPagesPerCluster + p, page);
            std::memcpy(&data[size_t(p) * kPageData], page, kPageData);
        }
        return data;
    };

    constexpr uint32_t kSuperSlots = 64;
    constexpr uint32_t kSuperStart = kTotalClusters - kSuperSlots * kSuperClusters;
    uint32_t newest = 0, generation = 0;
    for (uint32_t slot = 0; slot < kSuperSlots; slot++) {
        const uint32_t cluster = kSuperStart + slot * kSuperClusters;
        uint8_t page[kPageTotal];
        readPage(cluster * kPagesPerCluster, page);
        if (std::memcmp(page, "SFS!", 4) == 0 && GetBe32(page + 4) >= generation) {
            newest = cluster;
            generation = GetBe32(page + 4);
        }
    }
    if (!newest) return false;

    const auto sb = readClusters(newest, kSuperClusters);
    constexpr size_t kFstOffset = 0x1000C, kFstEntries = 6143;
    const std::string name = "sys_prod.xml";
    for (size_t idx = 0; idx < kFstEntries; idx++) {
        const uint8_t* e = &sb[kFstOffset + idx * 32];
        const uint32_t cluster = GetBe16(e + 14), size = GetBe32(e + 18), uid = GetBe32(e + 22);
        if (std::memcmp(e, name.data(), 12) != 0 || (e[12] & 3u) != 1u || cluster >= kSuperStart || !size || size > kClusterBytes) continue;

        const auto encrypted = readClusters(cluster, 1);
        std::vector<uint8_t> plain(kClusterBytes);
        Aes128CbcDecrypt(aesKey.data(), encrypted.data(), plain.data(), kClusterBytes);
        std::string xml(plain.begin(), plain.begin() + long(size));
        auto replace = [&](const std::string& from, const std::string& to) {
            const size_t at = xml.find(from);
            if (at == std::string::npos) return false;
            xml.replace(at, from.size(), to);
            return true;
        };
        if (!replace(">1</5ghz_country_code_revision>\n  <", ">24</5ghz_country_code_revision>\n <")) return false;
        if (!replace(">JP</5ghz_country_code>", ">EU</5ghz_country_code>") &&
            xml.find(">EU</5ghz_country_code>") == std::string::npos) return false;
        std::copy(xml.begin(), xml.end(), plain.begin());
        const auto pages = EncodeFileCluster(aesKey.data(), hmacKey.data(), uid, name, 0, uint32_t(idx), plain.data());
        for (uint32_t p = 0; p < kPagesPerCluster; p++) writePage(cluster * kPagesPerCluster + p, &pages[p * kPageTotal]);
        return true;
    }
    return false;
}

} // namespace provision
