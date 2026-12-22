#include "console/boot.h"
#include "debug/switches.h"
#include "console/memory.h"
#include "console/latte/latte.h"
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

static inline uint16_t be16(const uint8_t* p) {
    return (uint16_t(p[0]) << 8) | uint16_t(p[1]);
}
static inline uint32_t be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

namespace {

void Aes128CbcDecrypt(const uint8_t key[16], const uint8_t iv[16], const uint8_t* in, uint8_t* out, size_t len) {
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    int outl = 0, finl = 0;
    EVP_DecryptInit_ex(ctx, EVP_aes_128_cbc(), nullptr, key, iv);
    EVP_CIPHER_CTX_set_padding(ctx, 0);
    EVP_DecryptUpdate(ctx, out, &outl, in, int(len));
    EVP_DecryptFinal_ex(ctx, out + outl, &finl);
    EVP_CIPHER_CTX_free(ctx);
}

// The Wii U system flash's file system ("SFS!"), read as boot1 reads it. 32768 clusters of 8 pages; 64
// superblocks of 16 clusters each from cluster 0x7C00, the valid one with the highest generation being current.
// A superblock holds the FAT (a 16-bit next-cluster word for each cluster) at 0x0C and the file table (32-byte
// entries: name[12], attributes, -, first child or first cluster, next sibling, size, owner, group) at 0x1000C.
// Clusters of files are AES-128-CBC with a zero IV under the SLC key; superblocks are not encrypted.
class SystemFlash {
public:
    static constexpr uint32_t kPagesPerCluster = 8, kClusterBytes = 8 * console::NandFlash::kDataBytes;
    static constexpr uint32_t kClusters = 32768, kSuperStart = 0x7C00, kSuperCount = 64, kSuperClusters = 16;

    SystemFlash(console::NandFlash& chip, const uint8_t key[16]) : chip_(chip) { std::memcpy(key_, key, 16); }

    bool Mount() {
        uint32_t best = 0, bestGeneration = 0;
        bool found = false;
        uint8_t page[console::NandFlash::kPageBytes];
        for (uint32_t i = 0; i < kSuperCount; i++) {
            const uint32_t cluster = kSuperStart + i * kSuperClusters;
            chip_.ReadPage(cluster * kPagesPerCluster, page);
            if (std::memcmp(page, "SFS!", 4) != 0) continue;
            const uint32_t generation = be32(page + 4);
            if (!found || generation > bestGeneration) { found = true; best = cluster; bestGeneration = generation; }
        }
        if (!found) return false;
        super_.resize(kSuperClusters * kClusterBytes);
        for (uint32_t p = 0; p < kSuperClusters * kPagesPerCluster; p++) {
            chip_.ReadPage(best * kPagesPerCluster + p, page);
            std::memcpy(&super_[p * console::NandFlash::kDataBytes], page, console::NandFlash::kDataBytes);
        }
        std::printf("[BOOT1] system flash: superblock at cluster 0x%04x, generation %u\n", best, bestGeneration);
        return true;
    }

    bool ReadFile(const std::string& path, std::vector<uint8_t>& out) {
        uint32_t node = 0;   // the root
        size_t i = 0;
        while (i < path.size()) {
            while (i < path.size() && path[i] == '/') i++;
            if (i >= path.size()) break;
            size_t j = path.find('/', i);
            if (j == std::string::npos) j = path.size();
            const std::string part = path.substr(i, j - i);
            uint32_t child = be16(Entry(node) + 14);
            while (child < kEntries && !Named(child, part)) child = be16(Entry(child) + 16);
            if (child >= kEntries) return false;
            node = child;
            i = j;
        }
        const uint8_t* e = Entry(node);
        if ((e[12] & 3) != 1) return false;   // not a file
        uint32_t remaining = be32(e + 18), cluster = be16(e + 14);
        out.clear();
        std::vector<uint8_t> plain(kClusterBytes), cipher(kClusterBytes);
        uint8_t page[console::NandFlash::kPageBytes];
        static const uint8_t kZeroIv[16] = {};
        for (uint32_t n = 0; remaining > 0; n++) {
            if (cluster >= kClusters || n >= kClusters) return false;
            for (uint32_t p = 0; p < kPagesPerCluster; p++) {
                chip_.ReadPage(cluster * kPagesPerCluster + p, page);
                std::memcpy(&cipher[p * console::NandFlash::kDataBytes], page, console::NandFlash::kDataBytes);
            }
            Aes128CbcDecrypt(key_, kZeroIv, cipher.data(), plain.data(), kClusterBytes);
            const uint32_t take = std::min(remaining, kClusterBytes);
            out.insert(out.end(), plain.begin(), plain.begin() + take);
            remaining -= take;
            cluster = be16(&super_[0x0C + cluster * 2]);
        }
        return true;
    }

private:
    static constexpr uint32_t kEntries = 6143;
    const uint8_t* Entry(uint32_t i) const { return &super_[0x1000C + i * 32]; }
    bool Named(uint32_t i, const std::string& name) const {
        char stored[13] = {};
        std::memcpy(stored, Entry(i), 12);
        return name.size() <= 12 && name == stored;
    }

    console::NandFlash& chip_;
    uint8_t key_[16];
    std::vector<uint8_t> super_;
};

// An Ancast image for Starbuck: the body's SHA-1 in the header is checked, the body decrypted with the Starbuck
// Ancast key, and the ELF in it (after the loader the body starts with) returned.
bool StarbuckAncast(const std::vector<uint8_t>& img, const uint8_t key[16], std::vector<uint8_t>& elf) {
    if (img.size() < 0x200 || be32(img.data()) != 0xEFA282D9u) return false;
    const uint32_t sigOff = be32(&img[0x08]);
    if (size_t(sigOff) + 4 > img.size()) return false;
    const uint32_t sigType = be32(&img[sigOff]);
    const size_t header = sigType == 2 ? 0x1A0u : sigType == 1 ? 0xA0u : 0u;
    if (!header || header + 0x60 > img.size()) return false;
    const size_t bodyOff = header + 0x60;
    const uint32_t bodySize = be32(&img[header + 0x0C]);
    if (!bodySize || (bodySize & 15u) || bodyOff + bodySize > img.size()) return false;
    uint8_t hash[20];
    SHA1(&img[bodyOff], bodySize, hash);
    if (std::memcmp(hash, &img[header + 0x10], 20) != 0) {
        std::fprintf(stderr, "[BOOT1] fw.img: the body does not match its hash\n");
        return false;
    }
    static const uint8_t kIv[16] = { 0x91, 0xC9, 0xD0, 0x08, 0x31, 0x28, 0x51, 0xEF,
                                     0x6B, 0x22, 0x8B, 0xF1, 0x4B, 0xAD, 0x43, 0x22 };
    std::vector<uint8_t> body(bodySize);
    Aes128CbcDecrypt(key, kIv, &img[bodyOff], body.data(), bodySize);
    static const uint8_t kElf[6] = { 0x7F, 'E', 'L', 'F', 0x01, 0x02 };
    if (body.size() >= 12) {
        const uint64_t at = uint64_t(be32(&body[0])) + be32(&body[4]), size = be32(&body[8]);
        if (size >= 64 && at + size <= body.size() && std::memcmp(&body[at], kElf, 6) == 0) {
            elf.assign(body.begin() + long(at), body.begin() + long(at + size));
            return true;
        }
    }
    auto it = std::search(body.begin(), body.end(), std::begin(kElf), std::end(kElf));
    if (it == body.end()) return false;
    elf.assign(it, body.end());
    return true;
}

} // namespace

// STAND-IN for Starbuck's boot chain (boot0, boot1), which is not run: see boot.h.
bool StarbuckBootChain(console::Bus& bus, uint32_t& outEntry, PowerCause cause,
                       const std::vector<uint8_t>* kept) {
    static const char* const kIosu = "/sys/title/00050010/1000400a/code/fw.img";
    const auto& otp = bus.HW().OtpContents();
    SystemFlash slc(bus.HW().SystemFlash(), &otp[0x170]);
    std::vector<uint8_t> img, elf;
    if (!slc.Mount()) {
        std::fprintf(stderr, "[BOOT1] no file system on the system flash\n");
        return false;
    }
    if (!slc.ReadFile(kIosu, img)) {
        std::fprintf(stderr, "[BOOT1] %s is not on the system flash\n", kIosu);
        return false;
    }
    if (!StarbuckAncast(img, &otp[0x090], elf)) {
        std::fprintf(stderr, "[BOOT1] %s could not be decrypted with the OTP's Starbuck Ancast key\n", kIosu);
        return false;
    }
    const size_t sz = elf.size();
    const char* elfPath = kIosu;

    if (sz < 52 || std::memcmp(elf.data(), "\x7f""ELF", 4) != 0) {
        std::fprintf(stderr, "[BUS] Invalid ELF magic\n");
        return false;
    }

    outEntry = be32(elf.data() + 24);
    uint32_t phoff = be32(elf.data() + 28);
    uint16_t phentsize = be16(elf.data() + 42);
    uint16_t phnum = be16(elf.data() + 44);

    int loaded = 0;
    for (uint16_t i = 0; i < phnum; i++) {
        const uint8_t* ph = elf.data() + phoff + i * phentsize;
        uint32_t p_type   = be32(ph + 0);
        uint32_t p_offset = be32(ph + 4);
        uint32_t p_vaddr  = be32(ph + 8);
        uint32_t p_paddr  = be32(ph + 12);
        uint32_t p_filesz = be32(ph + 16);
        uint32_t p_memsz  = be32(ph + 20);
        if (p_type != 1 || p_memsz == 0)
            continue;
        uint8_t* dst = bus.GetPhysPtr(p_paddr, p_memsz);
        if (!dst) {
            std::fprintf(stderr, "[BUS] WARN: skipping unmapped PT_LOAD %u paddr=0x%08x vaddr=0x%08x memsz=0x%x\n",
                         i, p_paddr, p_vaddr, p_memsz);
            continue;
        }
        std::memset(dst, 0, p_memsz);
        if (p_filesz > 0 && p_offset + p_filesz <= elf.size())
            std::memcpy(dst, elf.data() + p_offset, p_filesz);
        loaded++;
    }
    std::printf("[BUS] Loaded %d PT_LOAD segments from %s (entry=0x%08x)\n", loaded, elfPath, outEntry);

    // Populate boot1 PRSH (Persistent RAM Shared Heap) at physical 0x10000400 with retail "boot_info"
    // so IOS-MCP sees normal retail SLC boot (boot_info[4] = 0xA0: valid | boot_from_slc) instead of CAT-DEV HFIO!
    const uint32_t prshBase = 0x10000400u;
    const uint32_t prshSize = 0x259Cu; // 0x1C header + 32 * 0x12C sections
    const uint32_t bootInfoAddr = 0x100FFFA8u;
    const uint32_t bootInfoSize = 0x58u;
    // Warm resets retain MEM2. Rebuild the whole boot-chain table so
    // leftover Wii data cannot supply section names, flags or pointers.
    std::memset(bus.GetPhysPtr(prshBase, prshSize), 0, prshSize);
    bus.Write32(prshBase + 0x04, 0x50525348u); // "PRSH"
    bus.Write32(prshBase + 0x08, 1u);          // version
    bus.Write32(prshBase + 0x0C, prshSize);    // size (distance to PRST footer)
    bus.Write32(prshBase + 0x10, 1u);          // flags
    bus.Write32(prshBase + 0x14, 32u);         // max_sections
    bus.Write32(prshBase + 0x18, 1u);          // num_sections = 1
    // Section 0 at prshBase + 0x1C (0x12C bytes): "boot_info"
    const uint32_t sec0 = prshBase + 0x1Cu;
    const char* secName = "boot_info";
    for (uint32_t i = 0; secName[i]; i++) bus.Write8(sec0 + i, uint8_t(secName[i]));
    bus.Write32(sec0 + 0x100, bootInfoAddr);
    bus.Write32(sec0 + 0x104, bootInfoSize);
    bus.Write32(sec0 + 0x108, 0x80000000u); // bit 31 = active section, bit 0 = 0 (no SHA-1 hash check)
    // XOR checksum over header[4..24] + 75 words of section 0
    uint32_t xsum = 0;
    for (uint32_t off = 4; off < 0x1Cu + 0x12Cu; off += 4) xsum ^= bus.Read32(prshBase + off);
    bus.Write32(prshBase + 0x00, xsum);
    // "PRST" footer at prshBase + prshSize
    const uint32_t prst = prshBase + prshSize;
    bus.Write32(prst + 0x04, prshSize);
    bus.Write32(prst + 0x08, 1u);
    bus.Write32(prst + 0x0C, 0x50525354u); // "PRST"
    bus.Write32(prst + 0x00, prshSize ^ 1u ^ 0x50525354u);
    // Populate boot_info struct (88 bytes at 0x100FFFA8)
    for (uint32_t i = 0; i < bootInfoSize; i++) bus.Write8(bootInfoAddr + i, 0);
    bus.Write8(bootInfoAddr + 3, 0x01); // version = 1
    bus.Write8(bootInfoAddr + 4, 0xA0); // bit 7 (valid) | bit 5 (boot from retail SLC)
    bus.Write32(bootInfoAddr + 8, cause == PowerCause::PowerButton ? 0x80000000u : cause == PowerCause::Timer ? 0x00020000u : cause == PowerCause::Gamepad ? 0x08000000u : cause == PowerCause::Bluetooth ? 0x20000000u : 0u);
    for (uint32_t i = 24; i < 40; i++) bus.Write8(bootInfoAddr + i, 0xFF);
    // A reset: IOSU left the record for the boot chain, which hands it back (ASSUMPTION: unchanged; the real
    // boot chain is not run, and what it adds for a reset is not known).
    if (cause == PowerCause::Reset && kept && kept->size() == bootInfoSize) for (uint32_t i = 0; i < bootInfoSize; i++) bus.Write8(bootInfoAddr + i, (*kept)[i]);
    if (const char* pm = debug::Value("boot.pm")) bus.Write32(bootInfoAddr + 8, uint32_t(std::strtoul(pm, nullptr, 16)));

    return true;
}

// STAND-IN for the Espresso's boot ROM: see boot.h.
static bool ParseHex16(const std::string& s, uint8_t out[16]) {
    std::string hex;
    for (char c : s) if (std::isxdigit(static_cast<unsigned char>(c))) hex.push_back(c);
    if (hex.size() < 32) return false;
    for (int i = 0; i < 16; i++) out[i] = uint8_t(std::strtoul(hex.substr(size_t(i) * 2, 2).c_str(), nullptr, 16));
    return true;
}

bool EspressoBootRom(console::Bus& bus, const std::string& consoleDir, uint32_t& entry, const char*& missingKey) {
    missingKey = nullptr;
    const bool compat = bus.CompatWindow();
    const uint32_t base = compat ? 0x01330000u : 0x08000000u;
    const char* file = compat ? "vwii_ancast.key" : "espresso_ancast.key";
    const uint32_t magic = bus.Read32(base), bodySize = bus.Read32(base + 0xAC);
    if (magic != 0xEFA282D9u || bodySize == 0 || (bodySize & 15) ||
        bodySize > (compat ? 0x004CFF00u : 0x00280000u) ||
        (compat && bus.Read32(base + 0xA4) != 0x13)) {
        std::fprintf(stderr, "[BOOT ROM] invalid image at %08x (magic %08x, size %08x)\n", base, magic, bodySize);
        return false;
    }
    uint8_t* body = bus.GetPhysPtr(base + 0x100, bodySize);
    if (!body) return false;

    uint8_t key[16]{};
    bool haveKey = false;
    if (std::ifstream kf(consoleDir + "/" + file); kf) {
        std::string line;
        std::getline(kf, line);
        haveKey = ParseHex16(line, key);
    }
    if (!haveKey) {
        missingKey = file;
        std::fprintf(stderr, "[BOOT ROM] missing or invalid %s in %s: the main processor stays in reset\n", file, consoleDir.c_str());
        return false;
    }
    static const uint8_t kIv[16] = { 0x59, 0x6D, 0x5A, 0x9A, 0xD7, 0x05, 0xF9, 0x4F, 0xE1, 0x58, 0x02, 0x6F, 0xEA, 0xA7, 0xB8, 0x87 };
    std::vector<uint8_t> dec(bodySize);
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    int n1 = 0, n2 = 0;
    EVP_DecryptInit_ex(ctx, EVP_aes_128_cbc(), nullptr, key, kIv);
    EVP_CIPHER_CTX_set_padding(ctx, 0);
    EVP_DecryptUpdate(ctx, dec.data(), &n1, body, int(bodySize));
    EVP_DecryptFinal_ex(ctx, dec.data() + n1, &n2);
    EVP_CIPHER_CTX_free(ctx);

    uint8_t shaEnc[20]{}, shaDec[20]{}, expected[20]{};
    SHA1(body, bodySize, shaEnc);
    SHA1(dec.data(), bodySize, shaDec);
    for (int k = 0; k < 20; k++) expected[k] = bus.Read8(base + 0xB0 + uint32_t(k));
    if (std::memcmp(shaEnc, expected, 20) != 0 && std::memcmp(shaDec, expected, 20) != 0) {
        std::fprintf(stderr, "[BOOT ROM] the kernel image does not match its hash with the key in %s\n", file);
        return false;
    }
    std::memcpy(body, dec.data(), bodySize);
    if (!compat) {
        if (uint8_t* kdst = bus.GetPpcKernelSramPtr(0x100u, bodySize)) std::memcpy(kdst, dec.data(), bodySize);
    }
    entry = base + 0x100;
    std::printf("[BOOT ROM] image decrypted, Espresso entry %08x\n", entry);
    return true;
}
