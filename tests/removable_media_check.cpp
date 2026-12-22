// The USB drive at its bulk pipes and the SD card at its command line, each on a scratch image file.
#include "console/sd_card.h"
#include "console/usb_drive.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <filesystem>
#include <random>

using namespace console;

static int g_bad = 0;
#define EXPECT(x) do { if (!(x)) { std::printf("line %d: %s\n", __LINE__, #x); g_bad++; } } while (0)

// One command through the bulk-only transport. Returns the status byte, or -1 when the wrapper is wrong.
static int Bot(UsbDrive& d, std::initializer_list<uint8_t> cdb, uint32_t length, bool in, std::vector<uint8_t>& data) {
    uint8_t cbw[31] = { 'U', 'S', 'B', 'C', 7, 0, 0, 0 };
    cbw[8] = uint8_t(length); cbw[9] = uint8_t(length >> 8); cbw[10] = uint8_t(length >> 16);
    cbw[12] = in ? 0x80 : 0; cbw[14] = uint8_t(cdb.size());
    std::memcpy(cbw + 15, cdb.begin(), cdb.size());
    if (d.Out(2, cbw, 31) != 31) return -1;
    if (in && length) {
        data.assign(length, 0);
        size_t got = 0;
        for (;;) {                                  // 4096 bytes a transfer, until a short one
            const int want = int(std::min<size_t>(4096, length - got));
            if (!want) break;
            const int n = d.In(0x81, data.data() + got, want);
            if (n < 0) return -1;
            got += size_t(n);
            if (n < want) break;
        }
        data.resize(got);
    } else if (length) {
        for (size_t at = 0; at < data.size(); at += 4096)
            d.Out(2, data.data() + at, int(std::min<size_t>(4096, data.size() - at)));
    }
    uint8_t csw[13] = {};
    if (d.In(0x81, csw, 13) != 13 || std::memcmp(csw, "USBS\x07\0\0\0", 8) != 0) return -1;
    return csw[12];
}

static void Drive(const std::string& file) {
    UsbDrive d;
    EXPECT(d.Open(file));
    uint8_t probe[13];
    EXPECT(d.In(0x81, probe, 13) == UsbDevice::kNak);
    std::vector<uint8_t> data;
    EXPECT(Bot(d, { 0x12, 0, 0, 0, 36, 0 }, 36, true, data) == 0 && data.size() == 36 && data[0] == 0);
    EXPECT(Bot(d, { 0x12, 0, 0, 0, 36, 0 }, 255, true, data) == 0 && data.size() == 36);     // more room than answer
    EXPECT(Bot(d, { 0x00, 0, 0, 0, 0, 0 }, 0, false, data) == 0);
    EXPECT(Bot(d, { 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0 }, 8, true, data) == 0 && data.size() == 8 && data[2] == 0x07 && data[3] == 0xFF && data[6] == 2);
    std::vector<uint8_t> w(16 * 512);
    for (size_t i = 0; i < w.size(); i++) w[i] = uint8_t(i * 7 + (i >> 9));
    EXPECT(Bot(d, { 0x2A, 0, 0, 0, 0, 5, 0, 0, 16, 0 }, uint32_t(w.size()), false, w) == 0);
    EXPECT(Bot(d, { 0x28, 0, 0, 0, 0, 5, 0, 0, 16, 0 }, uint32_t(w.size()), true, data) == 0 && data == w);
    EXPECT(Bot(d, { 0x88, 0, 0, 0, 0, 0, 0, 0, 0, 6, 0, 0, 0, 1, 0, 0 }, 512, true, data) == 0 && std::memcmp(data.data(), w.data() + 512, 512) == 0);
    EXPECT(Bot(d, { 0x28, 0, 0, 0, 0x08, 0x00, 0, 0, 1, 0 }, 512, true, data) == 1 && data.empty());   // past the end
    EXPECT(Bot(d, { 0x03, 0, 0, 0, 18, 0 }, 18, true, data) == 0 && data.size() == 18 && data[2] == 5 && data[12] == 0x21);
    EXPECT(Bot(d, { 0x85, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }, 0, false, data) == 1);        // ATA pass-through
    EXPECT(Bot(d, { 0x03, 0, 0, 0, 18, 0 }, 18, true, data) == 0 && data[2] == 5 && data[12] == 0x20);
    EXPECT(Bot(d, { 0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0 }, 0, false, data) == 0);
    uint8_t junk[31] = {};
    EXPECT(d.Out(2, junk, 31) == UsbDevice::kStall);
    const uint8_t reset[8] = { 0x21, 0xFF, 0, 0, 0, 0, 0, 0 };
    EXPECT(d.ClassRequest(reset, data) == 0);
    EXPECT(Bot(d, { 0x00, 0, 0, 0, 0, 0 }, 0, false, data) == 0);
    d.Close();
    // What was written is in the file itself.
    std::ifstream f(file, std::ios::binary);
    std::vector<char> back(512);
    f.seekg(5 * 512); f.read(back.data(), 512);
    EXPECT(std::memcmp(back.data(), w.data(), 512) == 0);
}

static void Card(const std::string& file) {
    using R = Emmc::Reply;
    SdCard c;
    EXPECT(c.Open(file));
    EXPECT(c.Sectors() == 2048 && !c.HighCapacity());
    // A legacy reader skips CMD8 and does not set HCS.
    c.Command(55, 0);
    EXPECT(c.Command(41, 0x00FF8000).r[0] == 0x80FF8000);
    c.Command(2, 0);
    const auto address = c.Command(3, 0).r[0] & 0xFFFF0000;
    const auto csd = c.Command(9, address);
    EXPECT(csd.r[3] >> 16 == 0 && ((csd.r[1] >> 22) & 1023) == 3);
    c.Command(7, address);
    EXPECT(c.Command(16, 512).r[0] == 0x900);
    EXPECT(c.Command(17, 1).r[0] & (1u << 30));
    EXPECT(c.Command(17, 2048*512).r[0] & (1u << 31));
    EXPECT(c.Command(17, 2047*512).data == Emmc::Data::ReadOne);
    EXPECT(c.SectorAddress(2047*512) == 2047);
    c.Close();
    // A sparse image larger than 2 GiB uses SDHC block addressing.
    std::filesystem::resize_file(file, 4ull << 30);
    EXPECT(c.Open(file));
    EXPECT(c.Sectors() == 8388608 && c.HighCapacity() && c.SectorAddress(100) == 100);
    EXPECT(c.Command(0, 0).reply == R::None);
    EXPECT(c.Command(1, 0).reply == R::Silent);                    // not an MMC card
    EXPECT(c.Command(8, 0x1AA).r[0] == 0x1AA);
    EXPECT(c.Command(55, 0).r[0] == 0x120);
    EXPECT(c.Command(41, 0).r[0] == 0x00FF8000u);                  // inquiry
    c.Command(55, 0);
    EXPECT(c.Command(41, 0x00300000).r[0] == 0x00FF8000u);         // a host that does not know high capacity: busy
    c.Command(55, 0);
    EXPECT(c.Command(41, 0x40300000).r[0] == 0xC0FF8000u);
    Emmc::Answer a = c.Command(2, 0);
    EXPECT(a.reply == R::R2 && (a.r[3] & 0xFFFFu) == (uint32_t('C') << 8 | 'E'));
    a = c.Command(3, 0);
    const uint32_t rca = a.r[0] & 0xFFFF0000u;
    EXPECT(rca != 0 && (a.r[0] & 0xFFFFu) == 0x0500);
    a = c.Command(9, rca);
    EXPECT(a.reply == R::R2 && (a.r[3] >> 16) == 0x40 && ((a.r[1] >> 8) & 0x3FFFFFu) == 8191);   // 4 GiB
    EXPECT(c.Command(9, rca ^ 0x10000u).reply == R::Silent);
    EXPECT(c.Command(17, 0).reply == R::Silent);                   // not selected yet
    a = c.Command(7, rca);
    EXPECT(a.reply == R::R1b && a.r[0] == 0x00400700u);            // the refused read is reported once
    EXPECT(c.Command(13, rca).r[0] == 0x900);
    c.Command(55, rca);
    a = c.Command(51, 0);
    EXPECT(a.data == Emmc::Data::Bytes && c.Bytes().size() == 8 && c.Bytes()[1] == 0x35);
    c.Command(55, rca);
    EXPECT(c.Command(6, 2).r[0] == 0x920);
    a = c.Command(6, 0x00FFFFF1u);                                 // may it run at high speed?
    EXPECT(a.data == Emmc::Data::Bytes && c.Bytes().size() == 64 && c.Bytes()[13] == 0x03 && c.Bytes()[16] == 0x01);
    c.Command(6, 0x80FFFFF1u);
    uint8_t in[1024], out[1024];
    for (int i = 0; i < 1024; i++) in[i] = uint8_t(i * 3);
    a = c.Command(25, 100);
    EXPECT(a.data == Emmc::Data::WriteMany && c.Write(100, 2, in));
    EXPECT(c.Command(12, 0).r[0] == 0xD00);                        // was receiving
    a = c.Command(18, 100);
    EXPECT(a.data == Emmc::Data::ReadMany && c.Read(100, 2, out) && std::memcmp(in, out, 1024) == 0);
    EXPECT(c.Command(17, 0).reply == R::Silent);                   // still sending
    EXPECT(c.Command(12, 0).r[0] == 0x00400B00u);
    a = c.Command(17, c.Sectors());
    EXPECT(a.data == Emmc::Data::None && (a.r[0] & 0x80000000u));  // past the end
    c.Command(7, 0);
    a = c.Command(9, rca);
    EXPECT(a.reply == R::R2 && (a.r[2] >> 24) == 0x5A);            // 50 MHz now
}

int main() {
    namespace fs = std::filesystem;
    const std::string name = (fs::temp_directory_path() / ("virtual_wii_u_media_check_" + std::to_string(std::random_device{}()))).string();
    std::error_code ec;
    { std::ofstream f(name, std::ios::binary); }
    fs::resize_file(name, 1024 * 1024, ec);
    if (ec) { std::printf("no scratch file\n"); return 1; }
    Drive(name.c_str());
    Card(name.c_str());
    fs::remove(name, ec);
    if (g_bad) std::printf("%d failed\n", g_bad);
    return g_bad ? 1 : 0;
}
