#include "host/controller_tables.h"
#include "provision/keys.h"
#include "provision/isfs_builder.h"
#include "provision/manifests.h"
#include "provision/otp_seeprom.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

int main() {
    using namespace provision;
    for (Region region : {Region::USA, Region::EUR, Region::JPN}) {
        auto versions = AvailableFirmwareVersions(region);
        if (versions.empty() || versions.front().id != (region == Region::USA ? "5.5.6" : "5.5.5")) return 1;
        auto latest = BuildFirmwareManifest(region, "latest");
        auto first = BuildFirmwareManifest(region, versions.front().id);
        if (first.empty() || first.size() != latest.size()) return 2;
        for (size_t i = 0; i < first.size(); ++i)
            if (first[i].tid != latest[i].tid || first[i].version != latest[i].version) return 3;
        for (const auto& version : versions) {
            auto manifest = BuildFirmwareManifest(region, version.id);
            if (manifest.empty()) return 4;
            std::set<uint64_t> titles;
            for (auto& item : manifest)
                if (item.version < 0 || !titles.insert(item.tid).second) return 5;
        }
        if (!BuildFirmwareManifest(region, "invalid").empty()) return 6;
        if (!BuildVwiiManifest(region, "1.0.x").empty()) return 11;
        if (!BuildVwiiManifest(region, "invalid").empty()) return 12;
        const int32_t regOff = (region == Region::JPN) ? 0 : (region == Region::EUR) ? 2 : 1;
        auto vwiiLatest = BuildVwiiManifest(region, "latest");
        if (vwiiLatest.size() != 38 || vwiiLatest.front().version != 608 + regOff) return 13;
        auto vwiiLaunch = BuildVwiiManifest(region, "2.1.0");
        if (vwiiLaunch.size() != 38 || vwiiLaunch.front().version != 512 + regOff) return 14;
        auto vwii400 = BuildVwiiManifest(region, "4.0.0");
        if (vwii400.size() != 38 || vwii400.front().version != 544 + regOff) return 15;
        std::set<uint64_t> vwiiTids;
        for (auto& item : vwiiLatest)
            if (item.version < 0 || !vwiiTids.insert(item.tid).second) return 16;
    }

    SystemKeys keys;
    std::string text;
    for (const auto* name : {"Wii U Common Key", "vWii Common Key", "Starbuck Ancast Key", "Espresso Ancast Key", "SSL RSA Key"})
        text += std::string(name) + " = " + std::string(32, '0') + "\n";
    ParseKeysText(text, keys);
    if (!keys.Complete() || ParseHex16("invalid", keys.commonKey)) return 7;

    ParseKeysText("vWii Espresso Ancast Key = " + std::string(32, 'a'), keys);
    if (!keys.hasVwiiAncast || keys.vwiiAncastKey[0] != 0xAA || keys.espressoAncastKey[0] ||
        keys.vwiiCommonKey[0]) return 20;
    ParseKeysText("vWii Ancast Key = " + std::string(32, 'b'), keys);
    if (keys.vwiiAncastKey[0] != 0xBB || keys.vwiiCommonKey[0]) return 21;

    for (int bytes : {0, 63, 64, 65, 512, 1024}) {
        if (ParseEspressoBank(std::string(bytes, 0), keys) || keys.vwiiAncastKey[0] != 0xBB) return 22;
    }

    for (Region region : {Region::USA, Region::EUR, Region::JPN}) {
        const auto id = GenerateConsoleIdentity(region, keys);
        const bool accepted = (id.countryCode == "Q2" && id.countryCodeRev == 7) ||
                              (id.countryCode == "EU" && id.countryCodeRev == 24);
        if (!accepted) return 23;
    }

    for (const std::string country : {"EU", "JP", "Q2"}) {
        const auto id = GenerateConsoleIdentity(Region::EUR, keys);
        const std::string path = "setup_check_slc.bin";
        const std::string xml = "  <5ghz_country_code>" + country + "</5ghz_country_code>\n"
            "  <5ghz_country_code_revision>1</5ghz_country_code_revision>\n  <code_id>FE</code_id>\n";
        IsfsBuilder slc(true, id.slcKey, id.slcHmac);
        slc.AddFile("/sys/config/sys_prod.xml", std::vector<uint8_t>(xml.begin(), xml.end()));
        std::string error;
        if (!slc.WriteImage(path, error)) return 24;
        std::map<uint32_t, std::vector<uint8_t>> written;
        std::ifstream image(path, std::ios::binary);
        auto read = [&](uint32_t page, uint8_t* out) {
            if (auto it = written.find(page); it != written.end()) { std::copy(it->second.begin(), it->second.end(), out); return; }
            image.seekg(std::streamoff(page) * 2112);
            image.read(reinterpret_cast<char*>(out), 2112);
        };
        auto write = [&](uint32_t page, const uint8_t* in) { written[page].assign(in, in + 2112); };
        const bool repaired = RepairWirelessCountry(id.slcKey, id.slcHmac, read, write);
        const bool again = RepairWirelessCountry(id.slcKey, id.slcHmac, read, write);

        bool matches = true;
        if (repaired) {
            const std::string fixed = "  <5ghz_country_code>EU</5ghz_country_code>\n"
                "  <5ghz_country_code_revision>24</5ghz_country_code_revision>\n <code_id>FE</code_id>\n";
            IsfsBuilder expected(true, id.slcKey, id.slcHmac);
            expected.AddFile("/sys/config/sys_prod.xml", std::vector<uint8_t>(fixed.begin(), fixed.end()));
            image.close();
            if (!expected.WriteImage(path, error)) return 25;
            image.open(path, std::ios::binary);
            for (const auto& [page, data] : written) {
                std::vector<uint8_t> want(2112);
                image.seekg(std::streamoff(page) * 2112);
                image.read(reinterpret_cast<char*>(want.data()), 2112);
                matches = matches && want == data;
            }
        }
        image.close();
        std::filesystem::remove(path);
        if (repaired != (country != "Q2") || again || !matches || written.size() != (repaired ? 8u : 0u)) return 26;
    }

    // Synthetic permutations exercise bounds checking and rejection of incomplete tables.
    std::vector<uint8_t> data(0x58 + 9 * 256);
    const uint8_t prefix[] = {0xa8,0x77,0xa6,0xe0,0xf7,0x43,0x5a,0x35,0x85,0xe2};
    std::copy(std::begin(prefix), std::end(prefix), data.begin());
    for (size_t i = 0x58; i < data.size(); ++i) data[i] = uint8_t(i);
    if (host::ControllerTables(data).size() != 42 + 9 * 256) return 8;
    data.back() = data[data.size() - 2];
    if (!host::ControllerTables(data).empty()) return 9;
    data.pop_back();
    if (!host::ControllerTables(data).empty()) return 10;
}
