#include "provision/provisioner.h"
#include "provision/gamepad_builder.h"
#include "provision/isfs_builder.h"
#include "provision/manifests.h"
#include "provision/nus.h"
#include "provision/otp_seeprom.h"
#include "provision/wfs_builder.h"
#include <openssl/sha.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <vector>

namespace provision {

namespace {

// Regional nibble for Wii U system titles: 0 = JPN, 1 = USA, 2 = EUR
uint64_t RegTid(uint64_t baseUsa, Region r) {
    // Replaces the region digit at nibble 2 (bits 8..11) from 1 (USA) to 0 (JPN) or 2 (EUR).
    const uint64_t digit = (r == Region::JPN) ? 0ull : (r == Region::EUR) ? 2ull : 1ull;
    return (baseUsa & ~0xF00ull) | (digit << 8);
}

bool WriteFile(const std::string& path, const void* data, size_t len, std::string& error) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) { error = "Cannot write " + path; return false; }
    f.write(reinterpret_cast<const char*>(data), std::streamsize(len));
    if (!f.good()) { error = "I/O error writing " + path; return false; }
    return true;
}

std::vector<uint8_t> StrBytes(const std::string& s) {
    return std::vector<uint8_t>(s.begin(), s.end());
}

// Builds a clean, empty 16 KiB SCFM metadata header for /scfm.img (total file 0x08004000 bytes).
// Providing a valid empty /scfm.img prevents IOSU SCFM from zeroing sector 0 of MLC on first boot.
std::vector<uint8_t> MakeCleanScfmHeader() {
    std::vector<uint8_t> h(0x4000, 0);
    auto putBe16 = [&](size_t off, uint16_t v) {
        h[off] = uint8_t(v >> 8);
        h[off + 1] = uint8_t(v);
    };
    auto putBe32 = [&](size_t off, uint32_t v) {
        h[off] = uint8_t(v >> 24);
        h[off + 1] = uint8_t(v >> 16);
        h[off + 2] = uint8_t(v >> 8);
        h[off + 3] = uint8_t(v);
    };
    putBe32(0x00, 0x00004000u); // metadata block size (16 KiB)
    putBe32(0x04, 0x00000010u); // 16 cache slots (16 x 8 MiB = 128 MiB)
    putBe32(0x08, 0x00800000u); // slot size (8 MiB)
    putBe32(0x0C, 0x00020000u); // cache block size (128 KiB)
    putBe32(0x10, 0x0001E000u);
    putBe32(0x14, 0x00000001u);
    putBe32(0x18, 0x08000000u); // cache data size (128 MiB)
    putBe32(0x1C, 0x0002CCC1u); // SCFM version (IOSU 5.5.x)
    putBe32(0x20, 0x0001B866u); // SCFM sub-version
    h[0x24] = 0xFE;             // empty LRU head
    h[0x28] = 0xFF;             // empty LRU tail
    h[0x2C] = 0x00;             // used slots count
    for (uint32_t i = 0; i < 16; i++) {
        const size_t off = 0x3C30u + size_t(i) * 16u;
        h[off + 0] = 0xFF;
        h[off + 1] = 0xFE;
        putBe16(off + 2, 0x3C00u); // invalid MLC table index (15360)
        h[0x3D30u + i] = uint8_t(15u - i);
    }
    putBe16(0x3E40, 0x3C00u);
    putBe16(0x3E44, 0x3C00u);
    h[0x3E48] = 0x02;
    return h;
}

uint64_t ParseAppXmlOsVersion(const DownloadedTitle& dt) {
    for (const auto& f : dt.files) {
        if (f.path != "code/app.xml") continue;
        std::string xml(reinterpret_cast<const char*>(f.data.data()), f.data.size());
        const size_t tag = xml.find("<os_version");
        if (tag == std::string::npos) return 0;
        const size_t gt = xml.find('>', tag);
        if (gt == std::string::npos) return 0;
        const size_t lt = xml.find('<', gt + 1);
        if (lt == std::string::npos) return 0;
        std::string hex = xml.substr(gt + 1, lt - gt - 1);
        hex.erase(std::remove_if(hex.begin(), hex.end(), [](unsigned char c) { return !std::isxdigit(c); }), hex.end());
        if (hex.size() != 16) return 0;
        return std::strtoull(hex.c_str(), nullptr, 16);
    }
    return 0;
}

std::string MakeSystemXml(Region r, uint64_t defaultOsTid, bool hasEcoTitle) {
    char osTid[20], menuTid[20];
    std::snprintf(osTid, sizeof osTid, "%016llx", static_cast<unsigned long long>(defaultOsTid));
    std::snprintf(menuTid, sizeof menuTid, "%016llx", static_cast<unsigned long long>(RegTid(0x0005001010040100ull, r)));
    return std::string(
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<system type=\"complex\" access=\"777\">\n"
        "  <version type=\"unsignedInt\" length=\"4\">21</version>\n"
        "  <cmdFlags type=\"unsignedInt\" length=\"4\">0</cmdFlags>\n"
        "  <default_os_id type=\"hexBinary\" length=\"8\">") + osTid + "</default_os_id>\n"
        "  <default_title_id type=\"hexBinary\" length=\"8\">" + menuTid + "</default_title_id>\n"
        "  <log type=\"complex\">\n"
        "    <enable type=\"unsignedInt\" length=\"4\">0</enable>\n"
        "    <max_size type=\"unsignedInt\" length=\"4\">8388607</max_size>\n"
        "  </log>\n"
        "  <standby type=\"complex\">\n"
        "    <enable type=\"unsignedInt\" length=\"4\">0</enable>\n"
        "  </standby>\n"
        "  <ramdisk type=\"complex\">\n"
        "    <cache_user_code type=\"unsignedInt\" length=\"4\">0</cache_user_code>\n"
        "    <max_file_size type=\"unsignedInt\" length=\"4\">10485760</max_file_size>\n"
        "    <cache_delay_ms type=\"unsignedInt\" length=\"4\">10000</cache_delay_ms>\n"
        "  </ramdisk>\n"
        "  <simulated_ppc_mem2_size type=\"hexBinary\" length=\"4\">00000000</simulated_ppc_mem2_size>\n"
        "  <dev_mode type=\"unsignedInt\" length=\"4\">0</dev_mode>\n"
        "  <prev_title_id type=\"hexBinary\" length=\"8\">0000000000000000</prev_title_id>\n"
        "  <prev_os_id type=\"hexBinary\" length=\"8\">0000000000000000</prev_os_id>\n"
        "  <default_app_type type=\"hexBinary\" length=\"4\">90000001</default_app_type>\n"
        "  <default_device_type type=\"string\" length=\"16\" />\n"
        "  <default_device_index type=\"unsignedInt\" length=\"4\">0</default_device_index>\n"
        "  <fast_relaunch_value type=\"unsignedInt\" length=\"4\">0</fast_relaunch_value>\n" +
        std::string(hasEcoTitle
            ? "  <default_eco_title_id type=\"hexBinary\" length=\"8\">0005001010066000</default_eco_title_id>\n"
            : "") +
        "</system>\n";
}

std::string MakeSysProdXml(const VirtualConsoleIdentity& id) {
    char buf[1024];
    std::snprintf(buf, sizeof buf,
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<sys_prod type=\"complex\" access=\"510\">\n"
        "  <version type=\"unsignedInt\" length=\"4\" access=\"510\">5</version>\n"
        "  <eeprom_version type=\"unsignedShort\" length=\"2\" access=\"510\">1</eeprom_version>\n"
        "  <product_area type=\"unsignedInt\" length=\"4\" access=\"510\">%u</product_area>\n"
        "  <game_region type=\"unsignedInt\" length=\"4\" access=\"510\">%u</game_region>\n"
        "  <ntsc_pal type=\"string\" length=\"5\" access=\"510\">%s</ntsc_pal>\n"
        "  <5ghz_country_code type=\"string\" length=\"4\" access=\"510\">%s</5ghz_country_code>\n"
        "  <5ghz_country_code_revision type=\"unsignedByte\" length=\"1\" access=\"510\">%u</5ghz_country_code_revision>\n"
        "  <code_id type=\"string\" length=\"8\" access=\"510\">%s</code_id>\n"
        "  <serial_id type=\"string\" length=\"12\" access=\"510\">%s</serial_id>\n"
        "  <model_number type=\"string\" length=\"16\" access=\"510\">%s</model_number>\n"
        "</sys_prod>\n",
        id.productArea, id.gameRegion, id.ntscPal.c_str(), id.countryCode.c_str(),
        unsigned(id.countryCodeRev), id.codeId.c_str(), id.serialId.c_str(), id.modelNumber.c_str());
    return buf;
}

std::string MakeRtcXml() {
    return
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<rtc type=\"complex\" access=\"777\">\n"
        "  <version type=\"unsignedInt\" length=\"4\">1</version>\n"
        "  <rtc_offset type=\"unsignedInt\" length=\"4\">1580410230</rtc_offset>\n"
        "</rtc>\n";
}

// Extracts XS (0x300), CA (0x400), CP (0x300) into a 2560-byte cert.sys.
std::vector<uint8_t> AssembleCertSys(const std::vector<uint8_t>& certPool,
                                     const char* xsName, const char* caName, const char* cpName) {
    auto findCert = [&](const char* name, size_t expectedLen) -> std::vector<uint8_t> {
        const size_t nlen = std::strlen(name);
        for (size_t i = 0; i + expectedLen <= certPool.size(); i += 4) {
            // Cert header: sigType(4) + sig(0x100 or 0x200) + pad(0x3C) + issuer(0x40) + keyType(4) + name(0x40)
            // For RSA-4096 CA (0x400): name is at +0x284; for RSA-2048 CP/XS (0x300): name is at +0x184.
            const size_t nameOff = (expectedLen == 0x400) ? 0x284 : 0x184;
            if (i + nameOff + nlen <= certPool.size() &&
                std::memcmp(&certPool[i + nameOff], name, nlen) == 0 &&
                certPool[i + nameOff + nlen] == 0) {
                return std::vector<uint8_t>(certPool.begin() + std::ptrdiff_t(i),
                                            certPool.begin() + std::ptrdiff_t(i + expectedLen));
            }
        }
        return {};
    };
    auto xs = findCert(xsName, 0x300);
    auto ca = findCert(caName, 0x400);
    auto cp = findCert(cpName, 0x300);
    std::vector<uint8_t> out;
    out.insert(out.end(), xs.begin(), xs.end());
    out.insert(out.end(), ca.begin(), ca.end());
    out.insert(out.end(), cp.begin(), cp.end());
    return out;
}

// Builds the 256-byte XOR-obfuscated vWii System Menu /title/00000001/00000002/data/setting.txt.
std::vector<uint8_t> MakeVwiiSettingTxt(Region r, const VirtualConsoleIdentity& id) {
    const char* area  = (r == Region::JPN) ? "JPN" : (r == Region::EUR) ? "EUR" : "USA";
    const char* model = (r == Region::JPN) ? "RVL-001(JPN)" : (r == Region::EUR) ? "RVL-001(EUR)" : "RVL-001(USA)";
    const char* video = (r == Region::EUR) ? "PAL" : "NTSC";
    const char* game  = (r == Region::JPN) ? "JP" : (r == Region::EUR) ? "EU" : "US";
    const std::string code = id.codeId.empty() ? "OW" : id.codeId;
    const std::string serno = id.serialId.empty() ? "100000001" : id.serialId;
    char plain[256] = {};
    std::snprintf(plain, sizeof plain,
        "AREA=%s\r\n"
        "MODEL=%s\r\n"
        "DVD=0\r\n"
        "MPCH=0x7FFE\r\n"
        "CODE=%s\r\n"
        "SERNO=%s\r\n"
        "VIDEO=%s\r\n"
        "GAME=%s\r\n",
        area, model, code.c_str(), serno.c_str(), video, game);
    std::vector<uint8_t> out(256, 0);
    std::memcpy(out.data(), plain, sizeof plain);
    uint32_t key = 0x73B5DBFAu;
    for (size_t i = 0; i < out.size(); i++) {
        out[i] ^= uint8_t(key & 0xFFu);
        key = (key << 1) | (key >> 31);
    }
    return out;
}

// Exact IOSU ES ticket bucket path for system titles (verified from fw_iosu.elf 0x0504eb60):
// SHA-1(be64(titleId)) -> dir = (hash[3] >> 4) & 3, file = hash[3] & 0xF.
std::string SysTicketBucketPath(uint64_t titleId) {
    uint8_t tidBe[8];
    for (int i = 0; i < 8; i++) tidBe[i] = uint8_t(titleId >> (56 - i * 8));
    uint8_t sha[20] = {};
    SHA1(tidBe, 8, sha);
    const unsigned dir = (sha[3] >> 4) & 3u;
    const unsigned file = sha[3] & 0xFu;
    char path[64];
    std::snprintf(path, sizeof path, "/sys/rights/ticket/sys/%04x/%08x.tik", dir, file);
    return path;
}

} // namespace

bool ProvisionFromNus(const ProvisionOptions& opts, std::string& error,
                      const std::atomic<bool>* cancel,
                      const ProgressCallback& onProgress) {
    auto report = [&](double frac, const std::string& stage, const std::string& detail) {
        if (onProgress) onProgress({ frac, stage, detail });
    };

    const bool hasCustomIdentity = !opts.otpPath.empty() || !opts.seepromPath.empty();
    if (hasCustomIdentity && (opts.otpPath.empty() || opts.seepromPath.empty())) {
        error = "Both otp.bin and seeprom.bin are required when importing a console online identity.";
        return false;
    }

    SystemKeys keys = opts.keys;
    Region region = opts.region;
    VirtualConsoleIdentity id;
    if (hasCustomIdentity) {
        report(0.02, "Loading console identity", "Importing otp.bin and seeprom.bin");
        if (!LoadConsoleIdentity(opts.otpPath, opts.seepromPath, id, region, error)) return false;
        // Fill any omitted global keys directly from otp.bin
        if (!keys.hasStarbuck)   { std::memcpy(keys.starbuckAncastKey.data(), &id.otp[0x090], 16); keys.hasStarbuck = true; }
        if (!keys.hasVwiiCommon) { std::memcpy(keys.vwiiCommonKey.data(),     &id.otp[0x0D0], 16); keys.hasVwiiCommon = true; }
        if (!keys.hasCommon)     { std::memcpy(keys.commonKey.data(),         &id.otp[0x0E0], 16); keys.hasCommon = true; }
        if (!keys.hasSslRsa)     { std::memcpy(keys.sslRsaKey.data(),         &id.otp[0x120], 16); keys.hasSslRsa = true; }
    }

    if (!keys.Complete()) {
        error = "All five 16-byte keys (Wii U Common Key, vWii Common Key, Starbuck Ancast Key, Espresso Ancast Key, SSL RSA Key) are required.";
        return false;
    }

    if (!hasCustomIdentity) {
        report(0.02, "Generating console identity", "Synthesizing virtual OTP and SEEPROM");
        id = GenerateConsoleIdentity(region, keys);
    }

    const std::string sub = opts.systemSubdir.empty() ? "system" : opts.systemSubdir;
    const std::filesystem::path root(opts.outputRoot);
    const std::filesystem::path consoleDir = root / sub / "console";
    const std::filesystem::path gamepadDir = root / sub / "gamepad";
    std::error_code ec;
    std::filesystem::create_directories(consoleDir, ec);
    std::filesystem::create_directories(gamepadDir, ec);
    if (ec) {
        error = "Cannot create output folders in " + opts.outputRoot + ": " + ec.message();
        return false;
    }

    // Clear stale runtime overlays/state files so an old NAND's encrypted sectors are never mixed with the new one.
    for (const char* stale : { "slc.bin.overlay", "slccmpt.bin.overlay", "mlc.bin.overlay",
                               "drh_flash.bin", "drh_wifi_memory.bin", "rtc_memory.bin",
                               "bt_module_memory.bin", "wii_remote_memory.bin", "pro_controller_memory.bin" }) {
        std::filesystem::remove(consoleDir / stale, ec);
    }
    for (const char* stale : { "flash.bin.overlay", "uic_eeprom.bin.overlay", "gamepad_wifi_memory.bin" }) {
        std::filesystem::remove(gamepadDir / stale, ec);
    }

    if (!WriteFile((consoleDir / "otp.bin").string(), id.otp.data(), id.otp.size(), error)) return false;
    if (!WriteFile((consoleDir / "seeprom.bin").string(), id.seeprom.data(), id.seeprom.size(), error)) return false;
    if (keys.hasVwiiAncast) {
        const std::string key = ToHex16(keys.vwiiAncastKey) + "\n";
        if (!WriteFile((consoleDir / "vwii_ancast.key").string(), key.data(), key.size(), error)) return false;
    }
    const std::string espKeyText = ToHex16(keys.espressoAncastKey) + "\n";
    if (!WriteFile((consoleDir / "espresso_ancast.key").string(), espKeyText.data(), espKeyText.size(), error)) return false;

    report(0.05, "Formatting MLC (WFS)", "Creating sparse 32 GB MLC image");
    WfsMlcBuilder mlc;
    if (!mlc.Create((consoleDir / "mlc.bin").string(), id.mlcKey, error)) return false;

    IsfsBuilder slc(true, id.slcKey, id.slcHmac);
    // Standard SLC directory hierarchy
    slc.Mkdir("/sys/tmp", 0x02, 0, 0);
    slc.Mkdir("/sys/import", 0x02, 0, 0);
    slc.Mkdir("/sys/security", 0x02, 0, 0);
    slc.Mkdir("/sys/config", 0x02, 0, 0);
    slc.Mkdir("/sys/proc/prefs", 0xC2, 0x100000F5u, 0);
    slc.Mkdir("/sys/proc/prefs/tmp", 0xC2, 0x100000F5u, 0xFF);
    slc.Mkdir("/sys/proc/usb", 0xC2, 0x100000FAu, 0);
    slc.Mkdir("/sys/proc/usb/uhs", 0xC2, 0x100000FAu, 0xFF);
    slc.Mkdir("/sys/proc/nsec", 0xC2, 0x100000F4u, 0);
    slc.Mkdir("/sys/proc/acp", 0xC2, 0x100000F6u, 0);
    slc.Mkdir("/sys/rights/tmp", 0x02, 0, 0);
    slc.Mkdir("/sys/rights/sys", 0x02, 0, 0);
    slc.Mkdir("/sys/rights/ticket/apps", 0x02, 0, 0);
    slc.Mkdir("/sys/rights/ticket/sys", 0x02, 0, 0);

    slc.AddRawFile("/scfm.img", MakeCleanScfmHeader(), 0x08004000u, 0xC1, 0x100000F1u, 0x00FF);
    slc.AddFile("/sys/config/sys_prod.xml", StrBytes(MakeSysProdXml(id)), 0xC1, 0, 0);
    slc.AddFile("/sys/config/rtc.xml", StrBytes(MakeRtcXml()), 0xC1, 0, 0);

    const auto titles = BuildFirmwareManifest(region, opts.versionId);
    if (titles.empty()) {
        error = "Unknown system software version: " + opts.versionId;
        return false;
    }
    const bool hasEcoTitle = std::any_of(titles.begin(), titles.end(),
        [](const ManifestEntry& e) { return e.tid == 0x0005001010066000ull; });
    std::vector<uint64_t> installedTids;
    std::map<std::string, std::vector<uint8_t>> ticketBuckets;
    std::vector<uint8_t> certPool;

    DownloadedTitle drcFwTitle, drcLangTitle;
    bool haveDrcFw = false, haveDrcLang = false;
    bool haveDrhFw = false;
    std::map<uint64_t, std::vector<uint8_t>> osFwImages;
    uint64_t defaultOsTid = 0x000500101000400Aull;

    const uint64_t menuTid = RegTid(0x0005001010040100ull, region);
    const uint64_t drcFwTid = RegTid(0x0005001010043100ull, region);
    const uint64_t drcLangTid = RegTid(0x0005001010044100ull, region);

    for (size_t i = 0; i < titles.size(); i++) {
        if (cancel && cancel->load()) { error = "Cancelled"; return false; }
        const auto& spec = titles[i];
        const double frac = 0.06 + 0.59 * (double(i) / double(titles.size()));
        report(frac, "Downloading system software (" + std::to_string(i + 1) + "/" + std::to_string(titles.size()) + ")",
               spec.name);

        DownloadedTitle dt;
        std::string dlErr;
        const int32_t pinVer = spec.version;
        const bool isBoot1 = (spec.tid == 0x0005001010000100ull);
        const bool ok = isBoot1
            ? DownloadRawSystemTitle(spec.tid, keys, dt, dlErr, cancel, {}, pinVer)
            : DownloadAndDecryptTitle(spec.tid, keys, dt, dlErr, cancel, {}, pinVer);
        if (!ok) {
            if (cancel && cancel->load()) { error = "Cancelled"; return false; }
            if (spec.optional) {
                std::fprintf(stderr, "[PROVISION] optional title %016llx (%s) skipped: %s\n",
                             static_cast<unsigned long long>(spec.tid), spec.name, dlErr.c_str());
                continue;
            }
            error = std::string("Failed downloading ") + spec.name + ": " + dlErr;
            return false;
        }

        if (certPool.size() < 0x4000 && !dt.certChain.empty()) {
            certPool.insert(certPool.end(), dt.certChain.begin(), dt.certChain.end());
        }
        installedTids.push_back(spec.tid);
        if (!dt.ticket.empty()) {
            auto& bucket = ticketBuckets[SysTicketBucketPath(spec.tid)];
            bucket.insert(bucket.end(), dt.ticket.begin(), dt.ticket.end());
        }

        // Special extractions: boot1 onto raw SLC blocks 0-1, OSv* titles onto SLC, DRH firmware, DRC GamePad firmware
        if (isBoot1) {
            if (!dt.files.empty()) {
                slc.SetBoot1Image(std::move(dt.files[0].data));
                if (!hasCustomIdentity) {
                    UpdateSeepromBoot1Version(id, dt.version);
                    if (!WriteFile((consoleDir / "seeprom.bin").string(), id.seeprom.data(), id.seeprom.size(), error))
                        return false;
                }
            }
        } else if (spec.slc) {
            char hiHex[12], loHex[12];
            std::snprintf(hiHex, sizeof hiHex, "%08x", uint32_t(spec.tid >> 32));
            std::snprintf(loHex, sizeof loHex, "%08x", uint32_t(spec.tid & 0xFFFFFFFFu));
            const std::string base = std::string("/sys/title/") + hiHex + "/" + loHex;
            slc.Mkdir(std::string("/sys/title/") + hiHex, 0xC2, 0, 0);
            slc.Mkdir(base, 0xC2, 0, 0);
            slc.Mkdir(base + "/code", 0x02, 0, 0);
            slc.AddFile(base + "/code/title.tmd", dt.tmd, 0xC1, 0, 0);
            slc.AddFile(base + "/code/title.fst", dt.fst, 0xC1, 0, 0);
            for (const auto& f : dt.files) {
                if (f.path == "code/fw.img") {
                    osFwImages[spec.tid] = f.data;
                }
                slc.AddFile(base + "/" + f.path, f.data, 0xC1, 0, 0);
            }
        } else if (spec.tid == 0x0005001010000200ull) {
            // DRH firmware title: extract drh_fw.bin (file with INDX table at 0x5010) and also install to MLC
            for (const auto& f : dt.files) {
                if (f.data.size() > 0x5050 && std::memcmp(&f.data[0x5010 + 8], "INDX", 4) == 0) {
                    if (!WriteFile((consoleDir / "drh_fw.bin").string(), f.data.data(), f.data.size(), error)) return false;
                    haveDrhFw = true;
                    break;
                }
            }
            if (!mlc.InstallSystemTitle(dt, error)) return false;
        } else {
            if (spec.tid == menuTid) {
                if (const uint64_t reqOs = ParseAppXmlOsVersion(dt); reqOs != 0) defaultOsTid = reqOs;
            }
            if (!mlc.InstallSystemTitle(dt, error)) return false;
            if (spec.tid == drcFwTid) { drcFwTitle = std::move(dt); haveDrcFw = true; }
            else if (spec.tid == drcLangTid) { drcLangTitle = std::move(dt); haveDrcLang = true; }
        }
    }

    auto osIt = osFwImages.find(defaultOsTid);
    if (osIt == osFwImages.end()) {
        defaultOsTid = 0x000500101000400Aull;
        osIt = osFwImages.find(defaultOsTid);
    }
    if (osIt == osFwImages.end()) { error = "Default OS fw.img / fw_iosu.elf was not downloaded"; return false; }
    {
        std::vector<uint8_t> elf;
        if (!ExtractIosuElf(osIt->second, keys, elf, error)) return false;
        if (!WriteFile((consoleDir / "fw_iosu.elf").string(), elf.data(), elf.size(), error)) return false;
    }
    slc.AddFile("/sys/config/system.xml", StrBytes(MakeSystemXml(region, defaultOsTid, hasEcoTitle)), 0xC1, 0, 0);
    if (!haveDrhFw) { error = "DRH firmware (drh_fw.bin) was not found in 00050010-10000200"; return false; }
    if (!haveDrcFw) { error = "GamePad firmware title was not downloaded"; return false; }

    // Download and install era-accurate vWii system titles into SLCCMPT (empty on factory 1.0.x; 38 titles on 2.0.0+)
    const auto vwiiTitles = BuildVwiiManifest(region, opts.versionId);
    IsfsBuilder slccmpt(false, id.slccmptKey, id.slccmptHmac);
    if (!vwiiTitles.empty()) {
        slccmpt.Mkdir("/import", 0xF2, 0, 0);
        slccmpt.Mkdir("/meta", 0xFE, 0, 0x1000);
        slccmpt.Mkdir("/shared1", 0xF2, 0, 0);
        slccmpt.Mkdir("/shared2", 0xFE, 0, 0);
        slccmpt.Mkdir("/sys", 0xF2, 0, 0);
        slccmpt.Mkdir("/ticket", 0xF2, 0, 0);
        slccmpt.Mkdir("/ticket/00000001", 0x02, 0, 0);
        slccmpt.Mkdir("/ticket/00010002", 0x02, 0, 0);
        slccmpt.Mkdir("/ticket/00010008", 0x02, 0, 0);
        slccmpt.Mkdir("/title", 0xF6, 0, 0);
        slccmpt.Mkdir("/title/00000001", 0xF6, 0, 0);
        slccmpt.Mkdir("/title/00010002", 0xF6, 0, 0);
        slccmpt.Mkdir("/title/00010008", 0xF6, 0, 0);
        slccmpt.Mkdir("/tmp", 0xFE, 0, 0);

        std::map<std::array<uint8_t, 20>, uint32_t> vwiiSharedBySha1;
        std::vector<uint8_t> vwiiContentMap;
        std::vector<uint8_t> vwiiUidSys;
        std::vector<uint8_t> vwiiCertPool;
        uint32_t nextVwiiUid = 0x1000u;

        auto hasShared = [&](const std::array<uint8_t, 20>& sha1) {
            return vwiiSharedBySha1.find(sha1) != vwiiSharedBySha1.end();
        };

        for (size_t i = 0; i < vwiiTitles.size(); i++) {
            if (cancel && cancel->load()) { error = "Cancelled"; return false; }
            const auto& spec = vwiiTitles[i];
            const double frac = 0.65 + 0.22 * (double(i) / double(vwiiTitles.size()));
            report(frac, "Downloading vWii software (" + std::to_string(i + 1) + "/" + std::to_string(vwiiTitles.size()) + ")",
                   spec.name);

            DownloadedVwiiTitle vdt;
            std::string dlErr;
            if (!DownloadVwiiTitle(spec.tid, keys, vdt, dlErr, cancel, hasShared, spec.version)) {
                if (cancel && cancel->load()) { error = "Cancelled"; return false; }
                error = std::string("Failed downloading ") + spec.name + ": " + dlErr;
                return false;
            }
            if (vwiiCertPool.size() < 0x4000 && !vdt.certChain.empty()) {
                vwiiCertPool.insert(vwiiCertPool.end(), vdt.certChain.begin(), vdt.certChain.end());
            }

            const uint32_t hi = uint32_t(vdt.installedTitleId >> 32);
            const uint32_t lo = uint32_t(vdt.installedTitleId & 0xFFFFFFFFu);
            char hiHex[12], loHex[12];
            std::snprintf(hiHex, sizeof hiHex, "%08x", hi);
            std::snprintf(loHex, sizeof loHex, "%08x", lo);

            const uint32_t uid = nextVwiiUid++;
            for (int b = 0; b < 8; b++) vwiiUidSys.push_back(uint8_t(vdt.installedTitleId >> (56 - b * 8)));
            for (int b = 0; b < 4; b++) vwiiUidSys.push_back(uint8_t(uid >> (24 - b * 8)));

            slccmpt.AddFile(std::string("/ticket/") + hiHex + "/" + loHex + ".tik", std::move(vdt.ticket), 0xF1, 0, 0);

            const std::string tbase = std::string("/title/") + hiHex + "/" + loHex;
            slccmpt.Mkdir(tbase, 0xF6, 0, 0);
            slccmpt.Mkdir(tbase + "/content", 0xF2, 0, 0);
            slccmpt.Mkdir(tbase + "/data", 0xC2, uid, vdt.groupId);
            slccmpt.AddFile(tbase + "/content/title.tmd", std::move(vdt.tmd), 0xF1, 0, 0);

            for (auto& vc : vdt.contents) {
                if (vc.shared) {
                    if (!vc.skipped && vwiiSharedBySha1.find(vc.sha1) == vwiiSharedBySha1.end()) {
                        const uint32_t sid = uint32_t(vwiiSharedBySha1.size());
                        vwiiSharedBySha1[vc.sha1] = sid;
                        char sidHex[12];
                        std::snprintf(sidHex, sizeof sidHex, "%08x", sid);
                        slccmpt.AddFile(std::string("/shared1/") + sidHex + ".app", std::move(vc.data), 0xF1, 0, 0);
                        vwiiContentMap.insert(vwiiContentMap.end(), sidHex, sidHex + 8);
                        vwiiContentMap.insert(vwiiContentMap.end(), vc.sha1.begin(), vc.sha1.end());
                    }
                } else {
                    char cidHex[12];
                    std::snprintf(cidHex, sizeof cidHex, "%08x", vc.cid);
                    slccmpt.AddFile(tbase + "/content/" + cidHex + ".app", std::move(vc.data), 0xF1, 0, 0);
                }
            }
        }

        const auto vwiiCertSys = AssembleCertSys(vwiiCertPool, "XS00000003", "CA00000001", "CP00000004");
        if (vwiiCertSys.size() != 0xA00) {
            error = "Failed assembling vWii /sys/cert.sys (missing CA00000001/CP00000004/XS00000003 certificates)";
            return false;
        }
        slccmpt.AddFile("/sys/cert.sys", vwiiCertSys, 0xF5, 0, 0);
        slccmpt.AddFile("/sys/uid.sys", std::move(vwiiUidSys), 0xF1, 0, 0);
        slccmpt.AddFile("/shared1/content.map", std::move(vwiiContentMap), 0xF1, 0, 0);
        slccmpt.AddFile("/title/00000001/00000002/data/setting.txt", MakeVwiiSettingTxt(region, id), 0x55, 0, 0x1000);
    }

    report(0.88, "Flushing MLC image", "Committing WFS metadata and blocks");
    if (!mlc.FlushAndClose()) { error = "Failed flushing MLC image"; return false; }

    report(0.90, "Building GamePad flash", "Assembling flash.bin and uic_eeprom.bin");
    if (!BuildGamepadFiles(gamepadDir.string(), region, drcFwTitle, haveDrcLang ? &drcLangTitle : nullptr, error))
        return false;

    report(0.93, "Building SLC NAND", "Writing encrypted ISFS superblock and tickets");
    // Assemble /sys/rights/sys/cert.sys & /sys/rights/sys/title.list & ticket buckets
    const auto certSys = AssembleCertSys(certPool, "XS0000000c", "CA00000003", "CP0000000b");
    if (certSys.size() != 0xA00) {
        error = "Failed assembling /sys/rights/sys/cert.sys (missing CA/CP/XS certificates)";
        return false;
    }
    slc.AddFile("/sys/rights/sys/cert.sys", certSys, 0xC1, 0, 0);

    std::sort(installedTids.begin(), installedTids.end());
    std::vector<uint8_t> tlist(installedTids.size() * 8);
    for (size_t i = 0; i < installedTids.size(); i++) {
        for (int b = 0; b < 8; b++) tlist[i * 8 + size_t(b)] = uint8_t(installedTids[i] >> (56 - b * 8));
    }
    slc.AddFile("/sys/rights/sys/title.list", std::move(tlist), 0xC1, 0, 0);
    for (auto& [tpath, tdata] : ticketBuckets) {
        slc.AddFile(tpath, std::move(tdata), 0xC1, 0, 0);
    }
    if (!slc.WriteImage((consoleDir / "slc.bin").string(), error)) return false;

    report(0.97, "Building SLCCMPT NAND",
           vwiiTitles.empty() ? "Writing blank vWii ISFS image" : "Writing vWii ISFS image with 38 system titles");
    if (!slccmpt.WriteImage((consoleDir / "slccmpt.bin").string(), error)) return false;

    report(1.0, "Complete", "System software provisioned successfully");
    return true;
}

} // namespace provision
