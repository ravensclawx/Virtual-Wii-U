#import <Foundation/Foundation.h>
#include "provision/nus.h"
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unordered_map>

namespace provision {

namespace {

constexpr const char* kNusBase = "http://ccs.cdn.c.shop.nintendowifi.net/ccs/download";

uint16_t Be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
uint32_t Be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | uint32_t(p[3]); }
uint64_t Be64(const uint8_t* p) { return (uint64_t(Be32(p)) << 32) | Be32(p + 4); }

void Aes128CbcDecrypt(const uint8_t key[16], const uint8_t iv[16], const uint8_t* in, uint8_t* out, size_t len) {
    if (len == 0) return;
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    int outl = 0, finl = 0;
    EVP_DecryptInit_ex(ctx, EVP_aes_128_cbc(), nullptr, key, iv);
    EVP_CIPHER_CTX_set_padding(ctx, 0);
    EVP_DecryptUpdate(ctx, out, &outl, in, static_cast<int>(len));
    EVP_DecryptFinal_ex(ctx, out + outl, &finl);
    EVP_CIPHER_CTX_free(ctx);
}

bool HttpGet(const std::string& urlStr, std::vector<uint8_t>& out, std::string& error,
             const std::atomic<bool>* cancel) {
    @autoreleasepool {
        NSURL* url = [NSURL URLWithString:[NSString stringWithUTF8String:urlStr.c_str()]];
        if (!url) { error = "Invalid URL: " + urlStr; return false; }

        static NSURLSession* session = nil;
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
            cfg.timeoutIntervalForRequest = 30.0;
            cfg.timeoutIntervalForResource = 300.0;
            cfg.HTTPMaximumConnectionsPerHost = 4;
            session = [NSURLSession sessionWithConfiguration:cfg];
        });

        for (int attempt = 0; attempt < 3; attempt++) {
            if (cancel && cancel->load()) { error = "Cancelled"; return false; }
            __block NSData* respData = nil;
            __block NSInteger statusCode = 0;
            __block NSError* reqErr = nil;
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);

            NSURLSessionDataTask* task = [session dataTaskWithURL:url
                completionHandler:^(NSData* data, NSURLResponse* response, NSError* err) {
                    respData = data;
                    reqErr = err;
                    if ([response isKindOfClass:NSHTTPURLResponse.class])
                        statusCode = ((NSHTTPURLResponse*)response).statusCode;
                    dispatch_semaphore_signal(sem);
                }];
            [task resume];
            while (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC)) != 0) {
                if (cancel && cancel->load()) {
                    [task cancel];
                    error = "Cancelled";
                    return false;
                }
            }
            if (!reqErr && statusCode == 200 && respData) {
                out.resize(respData.length);
                if (!out.empty()) std::memcpy(out.data(), respData.bytes, out.size());
                return true;
            }
            if (statusCode == 404) {
                error = "HTTP 404 for " + urlStr;
                return false;
            }
            error = reqErr ? std::string(reqErr.localizedDescription.UTF8String)
                           : ("HTTP " + std::to_string(statusCode) + " for " + urlStr);
        }
        return false;
    }
}

struct ContentInfo {
    uint32_t cid = 0;
    uint16_t index = 0;
    uint16_t type = 0;
    uint64_t size = 0;
    uint8_t hash[32]{};
};

// Decrypts a raw (non-H3) or H3-hashed content file and reads [offset, offset + size).
bool ReadFromContent(const std::vector<uint8_t>& rawContent, const ContentInfo& ci,
                     const uint8_t titleKey[16], uint64_t offset, uint64_t size,
                     std::vector<uint8_t>& out, std::string& error) {
    out.resize(size_t(size));
    if (size == 0) return true;

    if ((ci.type & 0x0002u) == 0) {
        // Plain AES-128-CBC content (no hash blocks)
        if (offset + size > rawContent.size()) {
            error = "Content truncated (plain)";
            return false;
        }
        const uint64_t alignedStart = offset & ~uint64_t(15);
        const uint64_t alignedEnd = (offset + size + 15) & ~uint64_t(15);
        if (alignedEnd > rawContent.size()) {
            error = "Content unaligned tail";
            return false;
        }
        uint8_t iv[16] = {};
        if (alignedStart == 0) {
            iv[0] = uint8_t(ci.index >> 8);
            iv[1] = uint8_t(ci.index);
        } else {
            std::memcpy(iv, &rawContent[size_t(alignedStart - 16)], 16);
        }
        std::vector<uint8_t> dec(size_t(alignedEnd - alignedStart));
        Aes128CbcDecrypt(titleKey, iv, &rawContent[size_t(alignedStart)], dec.data(), dec.size());
        std::memcpy(out.data(), &dec[size_t(offset - alignedStart)], size_t(size));
        return true;
    }

    // Hashed (H3) content: 0x10000-byte chunks = 0x400 hash block + 0xFC00 data block (63 x 0x400 sub-blocks).
    constexpr uint64_t kChunkRaw = 0x10000;
    constexpr uint64_t kHashSize = 0x400;
    constexpr uint64_t kChunkData = 0xFC00;
    uint64_t pos = offset;
    uint64_t remaining = size;
    size_t outPos = 0;

    std::vector<uint8_t> h0(kHashSize);
    std::vector<uint8_t> decChunk(kChunkData);
    uint64_t cachedChunk = ~uint64_t(0);

    while (remaining > 0) {
        const uint64_t chunkIdx = pos / kChunkData;
        const uint64_t inChunk = pos % kChunkData;
        const uint64_t take = std::min(remaining, kChunkData - inChunk);

        if (chunkIdx != cachedChunk) {
            const uint64_t rawOff = chunkIdx * kChunkRaw;
            if (rawOff + kChunkRaw > rawContent.size()) {
                error = "Hashed content truncated";
                return false;
            }
            uint8_t hashIv[16] = {};
            hashIv[0] = uint8_t(ci.index >> 8);
            hashIv[1] = uint8_t(ci.index);
            Aes128CbcDecrypt(titleKey, hashIv, &rawContent[size_t(rawOff)], h0.data(), kHashSize);

            const uint32_t h0Idx = uint32_t(chunkIdx % 16);
            uint8_t iv[16];
            std::memcpy(iv, &h0[size_t(h0Idx) * 20], 16);
            if (h0Idx == 0) {
                iv[0] ^= uint8_t(ci.index >> 8);
                iv[1] ^= uint8_t(ci.index);
            }
            Aes128CbcDecrypt(titleKey, iv, &rawContent[size_t(rawOff + kHashSize)], decChunk.data(), kChunkData);

            uint8_t checkSha[20] = {};
            SHA1(decChunk.data(), kChunkData, checkSha);
            if (h0Idx == 0) {
                checkSha[0] ^= uint8_t(ci.index >> 8);
                checkSha[1] ^= uint8_t(ci.index);
            }
            if (std::memcmp(checkSha, &h0[size_t(h0Idx) * 20], 20) != 0) {
                error = "H0 SHA-1 verification failed";
                return false;
            }
            cachedChunk = chunkIdx;
        }
        std::memcpy(&out[outPos], &decChunk[size_t(inChunk)], size_t(take));
        pos += take;
        outPos += size_t(take);
        remaining -= take;
    }
    return true;
}

// Exact ticket length from CETK: v0 tickets are 0x2A4 (676 B); v1 tickets have a 0x2A4 base plus
// the v1 header/section length stored at [0x2A8..0x2AB] (e.g. 0x2B8 for boot1, 0x350 for normal Wii U titles).
size_t ParseTicketSize(const std::vector<uint8_t>& cetkFull) {
    if (cetkFull.size() < 0x2A4) return cetkFull.size();
    if (cetkFull[0x1BC] == 1 && cetkFull.size() >= 0x2B8) {
        const uint32_t v1Len = Be32(&cetkFull[0x2A8]);
        if (v1Len >= 0x14 && 0x2A4u + size_t(v1Len) <= cetkFull.size()) {
            return 0x2A4u + size_t(v1Len);
        }
        return std::min<size_t>(0x350u, cetkFull.size());
    }
    return 0x2A4u;
}

} // namespace

bool DownloadAndDecryptTitle(uint64_t titleId, const SystemKeys& keys, DownloadedTitle& out,
                             std::string& error, const std::atomic<bool>* cancel,
                             const StatusCallback& status, int32_t titleVersion) {
    out = {};
    out.titleId = titleId;

    char tidHex[20];
    std::snprintf(tidHex, sizeof tidHex, "%016llx", static_cast<unsigned long long>(titleId));
    const std::string base = std::string(kNusBase) + "/" + tidHex;

    if (status) status(std::string("Downloading ") + tidHex + " (TMD/CETK)");

    const std::string tmdUrl = (titleVersion >= 0) ? (base + "/tmd." + std::to_string(titleVersion)) : (base + "/tmd");
    std::vector<uint8_t> tmdFull, cetkFull;
    if (!HttpGet(tmdUrl, tmdFull, error, cancel)) {
        // Some regions expose the requested revision only at the unversioned URL.
        // Check the revision below before accepting it for a historical release.
        if (titleVersion < 0 || !error.starts_with("HTTP 404")) return false;
        error.clear();
        if (!HttpGet(base + "/tmd", tmdFull, error, cancel)) return false;
    }
    if (!HttpGet(base + "/cetk", cetkFull, error, cancel)) return false;

    // Parse TMD v1
    if (tmdFull.size() < 0xB04) { error = "TMD too small"; return false; }
    out.version = Be16(&tmdFull[0x1DC]);
    if (titleVersion >= 0 && out.version != titleVersion) {
        error = "This version is unavailable. Choose another system version.";
        return false;
    }
    const uint16_t numContents = Be16(&tmdFull[0x1DE]);
    const size_t tmdCoreSize = 0xB04 + size_t(numContents) * 48;
    if (tmdFull.size() < tmdCoreSize) { error = "TMD truncated"; return false; }
    out.tmd.assign(tmdFull.begin(), tmdFull.begin() + std::ptrdiff_t(tmdCoreSize));

    std::vector<ContentInfo> contents(numContents);
    for (uint16_t i = 0; i < numContents; i++) {
        const uint8_t* p = &tmdFull[0xB04 + size_t(i) * 48];
        contents[i].cid = Be32(p + 0);
        contents[i].index = Be16(p + 4);
        contents[i].type = Be16(p + 6);
        contents[i].size = Be64(p + 8);
        std::memcpy(contents[i].hash, p + 16, 32);
    }

    // Parse Ticket (CETK): exact ticket size (0x2B8 or 0x350 for v1), followed by certs
    if (cetkFull.size() < 0x2B8) { error = "CETK too small"; return false; }
    const size_t tikSize = ParseTicketSize(cetkFull);
    out.ticket.assign(cetkFull.begin(), cetkFull.begin() + std::ptrdiff_t(std::min(tikSize, cetkFull.size())));
    if (cetkFull.size() > tikSize) {
        out.certChain.assign(cetkFull.begin() + std::ptrdiff_t(tikSize), cetkFull.end());
    }
    // Also grab CP cert from TMD tail if present
    if (tmdFull.size() > tmdCoreSize) {
        // Combine certs cleanly (CP from TMD + CA/XS from CETK if needed)
        // cert.sys in Wii U is CA00000003 (0x400) + CP0000000B (0x300) + XS0000000C (0x300) = 0xA00 (2560 B).
        // Keep raw cert blocks attached so caller can assemble cert.sys.
        const size_t tmdCertLen = tmdFull.size() - tmdCoreSize;
        if (out.certChain.size() < 0xA00 && tmdCertLen >= 0x300) {
            out.certChain.insert(out.certChain.end(), tmdFull.begin() + std::ptrdiff_t(tmdCoreSize), tmdFull.end());
        }
    }

    // Decrypt Title Key: AES-128-CBC(commonKey, IV = be64(titleId) || 8 zero bytes, cetk[0x1BF..0x1CE])
    uint8_t titleKeyIv[16] = {};
    for (int i = 0; i < 8; i++) titleKeyIv[i] = uint8_t(titleId >> (56 - i * 8));
    uint8_t titleKey[16] = {};
    Aes128CbcDecrypt(keys.commonKey.data(), titleKeyIv, &cetkFull[0x1BF], titleKey, 16);

    // Download and decrypt Content 0 (FST)
    if (contents.empty()) { error = "Title has no contents"; return false; }
    char cidHex[12];
    std::snprintf(cidHex, sizeof cidHex, "%08x", contents[0].cid);
    std::vector<uint8_t> rawFst;
    if (!HttpGet(base + "/" + cidHex, rawFst, error, cancel)) return false;

    const size_t fstAligned = rawFst.size() & ~size_t(15);
    out.fst.resize(fstAligned);
    uint8_t fstIv[16] = {};
    fstIv[0] = uint8_t(contents[0].index >> 8);
    fstIv[1] = uint8_t(contents[0].index);
    Aes128CbcDecrypt(titleKey, fstIv, rawFst.data(), out.fst.data(), fstAligned);

    if (out.fst.size() < 0x20 || std::memcmp(out.fst.data(), "FST\0", 4) != 0) {
        error = "FST decryption failed for " + std::string(tidHex) + " (check your Wii U Common Key!)";
        return false;
    }

    const uint32_t sectorSize = Be32(&out.fst[4]);
    const uint32_t clusterCount = Be32(&out.fst[8]);
    const size_t entriesOff = 0x20 + size_t(clusterCount) * 0x20;
    if (entriesOff + 16 > out.fst.size()) { error = "FST header truncated"; return false; }
    const uint32_t totalEntries = Be32(&out.fst[entriesOff + 8]);
    const size_t namesOff = entriesOff + size_t(totalEntries) * 16;
    if (namesOff > out.fst.size()) { error = "FST entries truncated"; return false; }

    // Walk FST to collect all files and which content indices are actually needed
    struct FstFile {
        std::string path;
        uint64_t offset;
        uint64_t size;
        uint16_t flags;
        uint16_t contentIdx;
    };
    std::vector<FstFile> fstFiles;
    std::vector<std::pair<uint32_t, std::string>> dirStack; // (end_index, prefix)
    dirStack.push_back({ totalEntries, "" });

    for (uint32_t i = 1; i < totalEntries; i++) {
        while (dirStack.size() > 1 && i >= dirStack.back().first) dirStack.pop_back();
        const uint8_t* e = &out.fst[entriesOff + size_t(i) * 16];
        const uint8_t type = e[0];
        const uint32_t nameOff = (uint32_t(e[1]) << 16) | (uint32_t(e[2]) << 8) | e[3];
        const uint32_t offVal = Be32(e + 4);
        const uint32_t szVal = Be32(e + 8);
        const uint16_t flags = Be16(e + 12);
        const uint16_t cidx = Be16(e + 14);

        const size_t np = namesOff + nameOff;
        if (np >= out.fst.size()) continue;
        const char* nm = reinterpret_cast<const char*>(&out.fst[np]);
        const std::string name(nm, strnlen(nm, out.fst.size() - np));
        const std::string fullPath = dirStack.back().second.empty() ? name : (dirStack.back().second + "/" + name);

        if (type & 0x80u) continue; // deleted / not present
        if (type & 0x01u) {
            dirStack.push_back({ szVal, fullPath });
        } else {
            const uint64_t byteOff = uint64_t(offVal) * uint64_t(sectorSize);
            fstFiles.push_back({ fullPath, byteOff, uint64_t(szVal), flags, cidx });
        }
    }

    // Group files by content index so each content is downloaded once and discarded immediately after extraction.
    std::unordered_map<uint16_t, std::vector<size_t>> byContent;
    for (size_t i = 0; i < fstFiles.size(); i++) byContent[fstFiles[i].contentIdx].push_back(i);

    std::unordered_map<uint16_t, ContentInfo> contentByIdx;
    for (const auto& ci : contents) contentByIdx[ci.index] = ci;

    for (const auto& [cidx, fileIndices] : byContent) {
        if (cancel && cancel->load()) { error = "Cancelled"; return false; }
        auto it = contentByIdx.find(cidx);
        if (it == contentByIdx.end()) continue;
        const ContentInfo& ci = it->second;
        std::vector<uint8_t> rawContent;
        if (cidx == 0) {
            rawContent = rawFst;
        } else {
            std::snprintf(cidHex, sizeof cidHex, "%08x", ci.cid);
            if (!HttpGet(base + "/" + cidHex, rawContent, error, cancel)) return false;
        }
        for (size_t fi : fileIndices) {
            const auto& ff = fstFiles[fi];
            DecryptedFile df;
            df.path = ff.path;
            df.flags = ff.flags;
            if (!ReadFromContent(rawContent, ci, titleKey, ff.offset, ff.size, df.data, error)) {
                error = "Failed reading " + ff.path + " in " + tidHex + ": " + error;
                return false;
            }
            out.files.push_back(std::move(df));
        }
    }

    return true;
}

bool DownloadRawSystemTitle(uint64_t titleId, const SystemKeys& keys, DownloadedTitle& out,
                            std::string& error, const std::atomic<bool>* cancel,
                            const StatusCallback& status, int32_t titleVersion) {
    out = {};
    out.titleId = titleId;

    char tidHex[20];
    std::snprintf(tidHex, sizeof tidHex, "%016llx", static_cast<unsigned long long>(titleId));
    const std::string base = std::string(kNusBase) + "/" + tidHex;
    if (status) status(std::string("Downloading ") + tidHex + " (raw system title)");

    const std::string tmdUrl = (titleVersion >= 0) ? (base + "/tmd." + std::to_string(titleVersion)) : (base + "/tmd");
    std::vector<uint8_t> tmdFull, cetkFull;
    if (!HttpGet(tmdUrl, tmdFull, error, cancel)) {
        if (titleVersion < 0 || !error.starts_with("HTTP 404")) return false;
        error.clear();
        if (!HttpGet(base + "/tmd", tmdFull, error, cancel)) return false;
    }
    if (!HttpGet(base + "/cetk", cetkFull, error, cancel)) return false;

    if (tmdFull.size() < 0xB04) { error = "TMD too small"; return false; }
    out.version = Be16(&tmdFull[0x1DC]);
    if (titleVersion >= 0 && out.version != titleVersion) {
        error = "Requested version unavailable for " + std::string(tidHex);
        return false;
    }
    const uint16_t numContents = Be16(&tmdFull[0x1DE]);
    const size_t tmdCoreSize = 0xB04 + size_t(numContents) * 48;
    if (numContents == 0 || tmdFull.size() < tmdCoreSize) { error = "TMD truncated"; return false; }
    out.tmd.assign(tmdFull.begin(), tmdFull.begin() + std::ptrdiff_t(tmdCoreSize));

    if (cetkFull.size() < 0x2B8) { error = "CETK too small"; return false; }
    const size_t tikSize = ParseTicketSize(cetkFull);
    out.ticket.assign(cetkFull.begin(), cetkFull.begin() + std::ptrdiff_t(tikSize));
    if (cetkFull.size() > tikSize) {
        out.certChain.assign(cetkFull.begin() + std::ptrdiff_t(tikSize), cetkFull.end());
    }
    if (tmdFull.size() > tmdCoreSize) {
        out.certChain.insert(out.certChain.end(), tmdFull.begin() + std::ptrdiff_t(tmdCoreSize), tmdFull.end());
    }

    uint8_t titleKeyIv[16] = {};
    for (int i = 0; i < 8; i++) titleKeyIv[i] = uint8_t(titleId >> (56 - i * 8));
    uint8_t titleKey[16] = {};
    Aes128CbcDecrypt(keys.commonKey.data(), titleKeyIv, &cetkFull[0x1BF], titleKey, 16);

    const uint8_t* cp = &tmdFull[0xB04];
    ContentInfo ci;
    ci.cid = Be32(cp + 0);
    ci.index = Be16(cp + 4);
    ci.type = Be16(cp + 6);
    ci.size = Be64(cp + 8);
    std::memcpy(ci.hash, cp + 16, 32);

    char cidHex[12];
    std::snprintf(cidHex, sizeof cidHex, "%08x", ci.cid);
    std::vector<uint8_t> rawContent;
    if (!HttpGet(base + "/" + cidHex, rawContent, error, cancel)) return false;

    DecryptedFile df;
    df.path = cidHex;
    if (!ReadFromContent(rawContent, ci, titleKey, 0, ci.size, df.data, error)) {
        error = "Failed decrypting raw content for " + std::string(tidHex) + ": " + error;
        return false;
    }
    uint8_t sha[20] = {};
    SHA1(df.data.data(), df.data.size(), sha);
    if (std::memcmp(sha, ci.hash, 20) != 0) {
        error = "SHA-1 verification failed for " + std::string(tidHex) + " (check your Wii U Common Key!)";
        return false;
    }
    out.files.push_back(std::move(df));
    return true;
}

bool DownloadVwiiTitle(uint64_t nusTitleId, const SystemKeys& keys, DownloadedVwiiTitle& out,
                       std::string& error, const std::atomic<bool>* cancel,
                       const HasSharedCallback& hasShared, int32_t titleVersion) {
    out = {};
    out.nusTitleId = nusTitleId;

    char tidHex[20];
    std::snprintf(tidHex, sizeof tidHex, "%016llx", static_cast<unsigned long long>(nusTitleId));
    const std::string base = std::string(kNusBase) + "/" + tidHex;

    const std::string tmdUrl = (titleVersion >= 0) ? (base + "/tmd." + std::to_string(titleVersion)) : (base + "/tmd");
    std::vector<uint8_t> tmdFull, cetkFull;
    if (!HttpGet(tmdUrl, tmdFull, error, cancel)) {
        if (titleVersion < 0 || !error.starts_with("HTTP 404")) return false;
        error.clear();
        if (!HttpGet(base + "/tmd", tmdFull, error, cancel)) return false;
    }
    if (!HttpGet(base + "/cetk", cetkFull, error, cancel)) return false;

    // Parse v0 Wii/vWii TMD (0x1E4 header + numContents * 36 bytes)
    if (tmdFull.size() < 0x1E4 || tmdFull[0x180] != 0) {
        error = "Unexpected vWii TMD format for " + std::string(tidHex);
        return false;
    }
    out.installedTitleId = Be64(&tmdFull[0x18C]);
    out.version = Be16(&tmdFull[0x1DC]);
    if (titleVersion >= 0 && out.version != titleVersion) {
        error = "Requested vWii version unavailable for " + std::string(tidHex);
        return false;
    }
    const uint16_t numContents = Be16(&tmdFull[0x1DE]);
    const size_t tmdCoreSize = 0x1E4 + size_t(numContents) * 36;
    if (tmdFull.size() < tmdCoreSize) { error = "vWii TMD truncated"; return false; }
    out.tmd.assign(tmdFull.begin(), tmdFull.begin() + std::ptrdiff_t(tmdCoreSize));

    // Parse v0 Wii/vWii Ticket (0x2A4 = 676 bytes, followed by cert chain)
    if (cetkFull.size() < 0x2A4) { error = "vWii CETK too small"; return false; }
    out.ticket.assign(cetkFull.begin(), cetkFull.begin() + 0x2A4);
    if (cetkFull.size() > 0x2A4) {
        out.certChain.assign(cetkFull.begin() + 0x2A4, cetkFull.end());
    }
    if (tmdFull.size() > tmdCoreSize) {
        out.certChain.insert(out.certChain.end(), tmdFull.begin() + std::ptrdiff_t(tmdCoreSize), tmdFull.end());
    }

    // Decrypt Title Key with vWii Common Key (cetk[0x1F1] == 2), IV = ticket titleId (cetk[0x1DC..0x1E3]) || 8 zeros.
    uint8_t titleKeyIv[16] = {};
    std::memcpy(titleKeyIv, &cetkFull[0x1DC], 8);
    uint8_t titleKey[16] = {};
    Aes128CbcDecrypt(keys.vwiiCommonKey.data(), titleKeyIv, &cetkFull[0x1BF], titleKey, 16);

    out.contents.resize(numContents);
    for (uint16_t i = 0; i < numContents; i++) {
        if (cancel && cancel->load()) { error = "Cancelled"; return false; }
        const uint8_t* p = &tmdFull[0x1E4 + size_t(i) * 36];
        auto& vc = out.contents[i];
        vc.cid = Be32(p + 0);
        vc.index = Be16(p + 4);
        vc.type = Be16(p + 6);
        vc.size = Be64(p + 8);
        std::memcpy(vc.sha1.data(), p + 16, 20);
        vc.shared = (vc.type & 0x8000u) != 0;

        if (vc.shared && hasShared && hasShared(vc.sha1)) {
            vc.skipped = true;
            continue;
        }

        char cidHex[12];
        std::snprintf(cidHex, sizeof cidHex, "%08x", vc.cid);
        std::vector<uint8_t> raw;
        if (!HttpGet(base + "/" + cidHex, raw, error, cancel)) return false;

        const size_t aligned = (size_t(vc.size) + 15u) & ~size_t(15u);
        if (raw.size() < aligned) {
            error = "vWii content truncated for " + std::string(tidHex) + "/" + cidHex;
            return false;
        }
        std::vector<uint8_t> dec(aligned);
        uint8_t iv[16] = {};
        iv[0] = uint8_t(vc.index >> 8);
        iv[1] = uint8_t(vc.index);
        Aes128CbcDecrypt(titleKey, iv, raw.data(), dec.data(), aligned);
        dec.resize(size_t(vc.size));

        uint8_t checkSha[20] = {};
        SHA1(dec.data(), dec.size(), checkSha);
        if (std::memcmp(checkSha, vc.sha1.data(), 20) != 0) {
            error = "vWii content SHA-1 mismatch for " + std::string(tidHex) + " (check your vWii Common Key!)";
            return false;
        }
        vc.data = std::move(dec);
    }
    return true;
}

bool ExtractIosuElf(const std::vector<uint8_t>& fwImg, const SystemKeys& keys,
                    std::vector<uint8_t>& outElf, std::string& error) {
    if (fwImg.size() < 0x200 || Be32(fwImg.data()) != 0xEFA282D9u) {
        error = "fw.img is not a valid Ancast image";
        return false;
    }
    const uint32_t sigOff = Be32(&fwImg[0x08]);
    if (sigOff + 4 > fwImg.size()) { error = "Ancast sig_offset out of range"; return false; }
    const uint32_t sigType = Be32(&fwImg[sigOff]);
    const size_t hdrOff = (sigType == 2) ? 0x1A0u : (sigType == 1) ? 0xA0u : 0u;
    if (hdrOff == 0 || hdrOff + 0x60 > fwImg.size()) { error = "Unsupported Ancast signature type"; return false; }

    const size_t bodyOff = hdrOff + 0x60;
    const uint32_t bodySize = Be32(&fwImg[hdrOff + 0x0C]);
    if (bodySize == 0 || bodyOff + bodySize > fwImg.size() || (bodySize & 15u) != 0) {
        error = "Ancast body size invalid";
        return false;
    }

    // Verify SHA-1 of the Ancast body (Starbuck Ancast signs the encrypted body).
    uint8_t shaEnc[20] = {};
    SHA1(&fwImg[bodyOff], bodySize, shaEnc);
    if (std::memcmp(shaEnc, &fwImg[hdrOff + 0x10], 20) != 0) {
        error = "fw.img Ancast body SHA-1 mismatch";
        return false;
    }

    static const uint8_t kStarbuckIv[16] = {
        0x91, 0xC9, 0xD0, 0x08, 0x31, 0x28, 0x51, 0xEF,
        0x6B, 0x22, 0x8B, 0xF1, 0x4B, 0xAD, 0x43, 0x22
    };
    std::vector<uint8_t> dec(bodySize);
    Aes128CbcDecrypt(keys.starbuckAncastKey.data(), kStarbuckIv, &fwImg[bodyOff], dec.data(), bodySize);

    // Starbuck Ancast decrypted payload starts with a 12-byte header:
    //   be32 loader_off (0x100), be32 loader_size (e.g. 0x504), be32 elf_size.
    // The big-endian ARM ELF ("\x7fELF\x01\x02") sits at loader_off + loader_size.
    static const uint8_t kElfMagic[6] = { 0x7F, 'E', 'L', 'F', 0x01, 0x02 };
    if (dec.size() >= 12) {
        const uint64_t elfOff = uint64_t(Be32(&dec[0])) + uint64_t(Be32(&dec[4]));
        const uint64_t elfSize = uint64_t(Be32(&dec[8]));
        if (elfSize >= 64 && elfOff + elfSize <= dec.size() &&
            std::memcmp(&dec[elfOff], kElfMagic, sizeof kElfMagic) == 0) {
            outElf.assign(dec.begin() + elfOff, dec.begin() + elfOff + elfSize);
            return true;
        }
    }
    auto it = std::search(dec.begin(), dec.end(), std::begin(kElfMagic), std::end(kElfMagic));
    if (it == dec.end()) {
        error = "fw.img decryption failed (check your Starbuck Ancast Key!)";
        return false;
    }
    outElf.assign(it, dec.end());
    return true;
}

// Exact ticket length from CETK: v0 tickets are 0x2A4 (676 B); v1 tickets have a 0x2A4 base plus
// the v1 header/section length stored at [0x2A8..0x2AB] (e.g. 0x2B8 for boot1, 0x350 for normal Wii U titles).
size_t ParseTicketSize(const std::vector<uint8_t>& cetkFull) {
    if (cetkFull.size() < 0x2A4) return cetkFull.size();
    if (cetkFull[0x1BC] == 1 && cetkFull.size() >= 0x2B8) {
        const uint32_t v1Len = Be32(&cetkFull[0x2A8]);
        if (v1Len >= 0x14 && 0x2A4u + size_t(v1Len) <= cetkFull.size()) {
            return 0x2A4u + size_t(v1Len);
        }
        return std::min<size_t>(0x350u, cetkFull.size());
    }
    return 0x2A4u;
}

} // namespace provision
