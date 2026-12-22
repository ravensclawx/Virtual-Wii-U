// Unit tests for 5 GHz IEEE 802.11n SoftAP, Nintendo WPA2-PSK (rotated PTK + A4:C0:E1 RSN/GTK KDE),
// AES-128-CCMP encryption/decryption + replay protection, WPS Open passthrough, ADDBA, and chanspec decoding.
#include "host/radio/radio_device.h"
#include "host/radio/softap.h"
#include "host/radio/usb_air_bridge.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        std::exit(1); \
    } \
} while (0)

using namespace host::radio;

namespace {

class MockRadio : public RadioDevice {
public:
    RadioAdapterInfo info_{"mock", "Mock 5GHz Radio", 0x0846, 0x9055, 1};
    uint8_t mac_[6] = {0x00, 0x90, 0x4C, 0x51, 0xA8, 0xE5};
    uint8_t channel_ = 36, bw_ = 20;
    uint64_t tsf_ = 123456789ULL;
    RxCallback rxCb_;
    mutable std::mutex txMutex_;
    std::vector<std::vector<uint8_t>> txLog_;

    RadioAdapterInfo Info() const override { return info_; }
    bool Open(const std::string&, std::string&) override { return true; }
    bool IsOpen() const override { return true; }
    void Close() override {}
    void GetMacAddress(uint8_t out[6]) const override { std::memcpy(out, mac_, 6); }
    bool SetChannel(uint8_t ch, uint8_t bw) override { channel_ = ch; bw_ = bw; return true; }
    bool SetBssid(const uint8_t bssid[6], const uint8_t*, bool) override { std::memcpy(mac_, bssid, 6); return true; }
    uint64_t ReadTsfUs() override { return tsf_; }
    bool TxFrame(const uint8_t* dot11, size_t len, RadioTxQueue q, bool, bool) override {
        if (q == RadioTxQueue::Beacon) return true; // ignore background periodic beacons in unit assertions
        std::lock_guard<std::mutex> lk(txMutex_);
        txLog_.emplace_back(dot11, dot11 + len);
        return true;
    }
    void SetRxCallback(RxCallback cb) override { rxCb_ = std::move(cb); }

    void ClearTx() { std::lock_guard<std::mutex> lk(txMutex_); txLog_.clear(); }
    std::vector<std::vector<uint8_t>> TakeTx() {
        std::lock_guard<std::mutex> lk(txMutex_);
        auto out = txLog_;
        txLog_.clear();
        return out;
    }

    void InjectRx(const std::vector<uint8_t>& frame, int8_t rssi = -38) {
        RadioRxMeta m;
        m.rssi = rssi;
        if (rxCb_) rxCb_(frame.data(), frame.size(), m);
    }
};

void AppendLe16(std::vector<uint8_t>& v, uint16_t x) { v.push_back(uint8_t(x)); v.push_back(uint8_t(x >> 8)); }
void AppendBe16(std::vector<uint8_t>& v, uint16_t x) { v.push_back(uint8_t(x >> 8)); v.push_back(uint8_t(x)); }
void AppendBe64(std::vector<uint8_t>& v, uint64_t x) {
    for (int i = 7; i >= 0; i--) v.push_back(uint8_t((x >> (8 * i)) & 0xFFu));
}

void TestChanspecDecode() {
    uint8_t ch = 0, bw = 0;
    UsbAirBridge::DecodeChanspec(0x1B24, ch, bw); // 5G 20MHz ch 36
    CHECK(ch == 36 && bw == 20);
    UsbAirBridge::DecodeChanspec(0x1D26, ch, bw); // 5G 40MHz lower, center 38 -> primary 36, 20MHz
    CHECK(ch == 36 && bw == 20);
    UsbAirBridge::DecodeChanspec(0x1E26, ch, bw); // 5G 40MHz upper, center 38 -> primary 40, 20MHz
    CHECK(ch == 40 && bw == 20);
    UsbAirBridge::DecodeChanspec(0, ch, bw);      // unset -> default 36, 20MHz
    CHECK(ch == 36 && bw == 20);
    std::printf("[PASS] Broadcom chanspec decoding\n");
}

void TestCryptoPrimitives() {
    // 1. 64-hex PMK parsing
    const std::string hexPmk = "00112233445566778899aabbccddeeff0123456789abcdef0123456789abcdef";
    uint8_t pmk[32] = {};
    CHECK(crypto::ParsePmk(hexPmk, "WiiU00904c51a8e5_STA1", pmk));
    CHECK(pmk[0] == 0x00 && pmk[1] == 0x11 && pmk[15] == 0xFF && pmk[16] == 0x01 && pmk[31] == 0xEF);

    // 2. Nintendo rotated PTK symmetry with AA/SPA order
    const uint8_t aa[6]  = {0x00, 0x90, 0x4C, 0x51, 0xA8, 0xE5};
    const uint8_t spa[6] = {0x9C, 0xE6, 0x35, 0x12, 0x34, 0x56};
    uint8_t an[32], sn[32];
    for (int i = 0; i < 32; i++) { an[i] = uint8_t(i + 1); sn[i] = uint8_t(0xF0 - i); }
    uint8_t ptk1[48], ptk2[48];
    crypto::DeriveNintendoPtk(pmk, aa, spa, an, sn, ptk1);
    crypto::DeriveNintendoPtk(pmk, spa, aa, sn, an, ptk2);
    CHECK(std::memcmp(ptk1, ptk2, 48) == 0);

    // 3. RFC 3394 AES-128 Key Wrap/Unwrap round-trip
    std::vector<uint8_t> plainKd(48, 0x5A), wrapped, unwrapped;
    CHECK(crypto::AesKeyWrap(ptk1 + 16, plainKd.data(), plainKd.size(), wrapped));
    CHECK(wrapped.size() == plainKd.size() + 8);
    CHECK(crypto::AesKeyUnwrap(ptk1 + 16, wrapped.data(), wrapped.size(), unwrapped));
    CHECK(unwrapped == plainKd);

    // 4. IEEE 802.11i AES-128-CCMP QoS Data round-trip + tamper detection
    uint8_t hdr[26] = {};
    hdr[0] = 0x88; hdr[1] = 0x02;
    std::memcpy(hdr + 4, spa, 6);
    std::memcpy(hdr + 10, aa, 6);
    std::memcpy(hdr + 16, aa, 6);
    hdr[22] = 0x10; hdr[23] = 0x00;
    hdr[24] = 0x05; // TID 5
    const std::vector<uint8_t> msg = {0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00, 0x08, 0x00, 1, 2, 3, 4, 5, 6, 7, 8};
    std::vector<uint8_t> enc, dec;
    CHECK(crypto::CcmpEncrypt(ptk1 + 32, 0, 0x000012345678ULL, hdr, sizeof(hdr), msg.data(), msg.size(), enc));
    CHECK((enc[1] & 0x40u) != 0);
    CHECK(enc.size() == sizeof(hdr) + 8 + msg.size() + 8);
    uint64_t pnOut = 0;
    CHECK(crypto::CcmpDecrypt(ptk1 + 32, enc.data(), enc.size(), sizeof(hdr), pnOut, dec));
    CHECK(pnOut == 0x000012345678ULL);
    CHECK(dec == msg);

    // Flip 1 bit -> MIC must fail
    enc.back() ^= 0x01;
    CHECK(!crypto::CcmpDecrypt(ptk1 + 32, enc.data(), enc.size(), sizeof(hdr), pnOut, dec));
    std::printf("[PASS] Nintendo PTK, AES Key Wrap, and AES-128-CCMP crypto\n");
}

void TestOpenWpsAndSecuredWpa2Flows() {
    MockRadio radio;
    SoftAp ap;
    const uint8_t bssid[6] = {0x00, 0x90, 0x4C, 0x51, 0xA8, 0xE5};
    const uint8_t sta[6]   = {0x9C, 0xE6, 0x35, 0xAA, 0xBB, 0xCC};

    bool joined = false, joinedWpa2 = false, left = false;
    std::vector<std::vector<uint8_t>> ethRx;
    SoftApCallbacks cbs;
    cbs.onStationJoined = [&](const uint8_t m[6], bool w2) {
        CHECK(std::memcmp(m, sta, 6) == 0);
        joined = true; joinedWpa2 = w2;
    };
    cbs.onStationLeft = [&](const uint8_t m[6]) {
        CHECK(std::memcmp(m, sta, 6) == 0);
        left = true;
    };
    cbs.onEthernetRx = [&](const uint8_t* f, size_t n) {
        ethRx.emplace_back(f, f + n);
    };
    CHECK(ap.Start(&radio, cbs));

    // ---- PART A: Open / WPS Pairing Flow ----
    SoftApConfig cfg;
    cfg.up = true;
    std::memcpy(cfg.bssid, bssid, 6);
    cfg.ssid = "WiiU00904c51a8e5_STA1";
    cfg.channel = 36;
    cfg.bwMhz = 20;
    cfg.wsec = 0;
    VendorIe wpsIe;
    wpsIe.pktFlags = 0x03; // Beacon | ProbeResp
    wpsIe.payload = {0x00, 0x50, 0xF2, 0x04, 0x10, 0x4A, 0x00, 0x01, 0x10};
    cfg.vendorIes.push_back(wpsIe);
    ap.Configure(cfg);

    // Check Beacon carries SSID + DRH WPS vendor IE and no RSN IE
    auto bcn = ap.BuildBeaconOrProbeResp(false, bssid, 99999);
    CHECK(bcn.size() > 60);
    bool foundWps = false;
    for (size_t i = 36; i + 11 <= bcn.size(); i++) {
        if (bcn[i] == 0xDD && bcn[i + 1] == 9 && std::memcmp(&bcn[i + 2], wpsIe.payload.data(), 9) == 0) foundWps = true;
    }
    CHECK(foundWps);

    // STA sends Open Auth + Assoc Req
    std::vector<uint8_t> auth;
    AppendLe16(auth, 0x00B0); AppendLe16(auth, 0);
    auth.insert(auth.end(), bssid, bssid + 6);
    auth.insert(auth.end(), sta, sta + 6);
    auth.insert(auth.end(), bssid, bssid + 6);
    AppendLe16(auth, 0); AppendLe16(auth, 0); AppendLe16(auth, 1); AppendLe16(auth, 0);
    radio.ClearTx();
    radio.InjectRx(auth);
    { auto tx = radio.TakeTx(); CHECK(!tx.empty() && tx.back()[0] == 0xB0); }

    std::vector<uint8_t> assoc;
    AppendLe16(assoc, 0x0000); AppendLe16(assoc, 0);
    assoc.insert(assoc.end(), bssid, bssid + 6);
    assoc.insert(assoc.end(), sta, sta + 6);
    assoc.insert(assoc.end(), bssid, bssid + 6);
    AppendLe16(assoc, 0x0010); AppendLe16(assoc, 0x0001); AppendLe16(assoc, 10);
    radio.ClearTx();
    radio.InjectRx(assoc);
    CHECK(joined && !joinedWpa2);
    { auto tx = radio.TakeTx(); CHECK(!tx.empty() && tx.back()[0] == 0x10); } // Assoc Resp

    // Plain WPS EAPOL Ethernet frame from DRH -> STA
    std::vector<uint8_t> wpsEth(14 + 8, 0);
    std::memcpy(wpsEth.data(), sta, 6);
    std::memcpy(wpsEth.data() + 6, bssid, 6);
    wpsEth[12] = 0x88; wpsEth[13] = 0x8E;
    wpsEth[14] = 0x01; wpsEth[15] = 0x00; // EAP-Packet
    radio.ClearTx();
    CHECK(ap.SendEthernet(wpsEth.data(), wpsEth.size()));
    {
        auto tx = radio.TakeTx();
        CHECK(tx.size() == 1);
        CHECK((tx[0][1] & 0x40u) == 0); // Unencrypted in WPS mode
    }

    // ---- PART B: Secured Nintendo WPA2-PSK 4-Way Handshake + AES-128-CCMP ----
    joined = false; joinedWpa2 = false; left = false; ethRx.clear();
    const std::string pmkHex = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    uint8_t pmk[32];
    CHECK(crypto::ParsePmk(pmkHex, cfg.ssid, pmk));

    cfg.wsec = 4;
    cfg.wpaAuth = 0x80;
    cfg.key = pmkHex;
    cfg.vendorIes.clear();
    ap.Configure(cfg);
    CHECK(left); // Old open-mode station cleanly notified as left

    // Verify Beacon carries Nintendo's exact 22-byte RSN IE (OUI A4:C0:E1)
    auto secBcn = ap.BuildBeaconOrProbeResp(false, bssid, 200000);
    bool foundRsn = false;
    for (size_t i = 36; i + 22 <= secBcn.size(); i++) {
        if (std::memcmp(&secBcn[i], crypto::kNintendoRsnIe, 22) == 0) foundRsn = true;
    }
    CHECK(foundRsn);

    // STA associates -> AP sends Assoc Resp + EAPOL-Key M1
    radio.ClearTx();
    radio.InjectRx(assoc);
    CHECK(!joined); // Must NOT join until 4-way handshake finishes!
    auto txM1 = radio.TakeTx();
    CHECK(txM1.size() >= 2);
    const auto& m1Frame = txM1.back();
    CHECK(m1Frame.size() >= 26 + 8 + 99);
    const uint8_t* m1 = m1Frame.data() + 26 + 8;
    CHECK(m1[1] == 0x03 && m1[4] == 0x02);
    const uint8_t* anonce = m1 + 17;

    // Simulated real GamePad derives Nintendo rotated PTK and builds EAPOL-Key M2
    uint8_t snonce[32];
    for (int i = 0; i < 32; i++) snonce[i] = uint8_t(0xA0 + i);
    uint8_t gpPtk[48];
    crypto::DeriveNintendoPtk(pmk, bssid, sta, anonce, snonce, gpPtk);

    std::vector<uint8_t> m2;
    m2.push_back(0x02); m2.push_back(0x03);
    AppendBe16(m2, uint16_t(95 + 22));
    m2.push_back(0x02);
    AppendBe16(m2, 0x010Au); // MIC | Pairwise | Ver=2
    AppendBe16(m2, 16);
    AppendBe64(m2, 1);       // Replay counter = 1
    m2.insert(m2.end(), snonce, snonce + 32);
    m2.insert(m2.end(), 16, 0); m2.insert(m2.end(), 8, 0); m2.insert(m2.end(), 8, 0);
    m2.insert(m2.end(), 16, 0); // MIC placeholder
    AppendBe16(m2, 22);
    m2.insert(m2.end(), std::begin(crypto::kNintendoRsnIe), std::end(crypto::kNintendoRsnIe));
    uint8_t m2Mic[16];
    CHECK(crypto::ComputeEapolMic(gpPtk, m2.data(), m2.size(), m2Mic));
    std::memcpy(m2.data() + 81, m2Mic, 16);

    auto wrapStaEapol = [&](const std::vector<uint8_t>& eapol) {
        std::vector<uint8_t> f;
        AppendLe16(f, 0x0188); AppendLe16(f, 0); // QoS Data, ToDS=1
        f.insert(f.end(), bssid, bssid + 6);
        f.insert(f.end(), sta, sta + 6);
        f.insert(f.end(), bssid, bssid + 6);
        AppendLe16(f, 0x0020); AppendLe16(f, 0x0006);
        const uint8_t llc[8] = {0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00, 0x88, 0x8E};
        f.insert(f.end(), std::begin(llc), std::end(llc));
        f.insert(f.end(), eapol.begin(), eapol.end());
        return f;
    };

    radio.ClearTx();
    radio.InjectRx(wrapStaEapol(m2));
    CHECK(!joined);
    auto txM3 = radio.TakeTx();
    CHECK(!txM3.empty());

    // Verify M3 MIC and unwrap Key Data -> must contain Nintendo RSN IE + Nintendo A4:C0:E1 GTK KDE!
    const auto& m3Frame = txM3.back();
    const uint8_t* m3 = m3Frame.data() + 26 + 8;
    const size_t m3Len = m3Frame.size() - (26 + 8);
    uint8_t m3MicCheck[16];
    CHECK(crypto::ComputeEapolMic(gpPtk, m3, m3Len, m3MicCheck));
    CHECK(std::memcmp(m3MicCheck, m3 + 81, 16) == 0);
    const uint16_t kdLen = uint16_t((m3[97] << 8) | m3[98]);
    std::vector<uint8_t> kdPlain;
    CHECK(crypto::AesKeyUnwrap(gpPtk + 16, m3 + 99, kdLen, kdPlain));
    CHECK(kdPlain.size() >= 46);
    CHECK(std::memcmp(kdPlain.data(), crypto::kNintendoRsnIe, 22) == 0);
    CHECK(kdPlain[22] == 0xDD && kdPlain[23] == 22);
    CHECK(std::memcmp(kdPlain.data() + 24, crypto::kNintendoOui, 3) == 0); // Nintendo OUI A4:C0:E1!

    // GamePad sends EAPOL-Key M4
    std::vector<uint8_t> m4;
    m4.push_back(0x02); m4.push_back(0x03);
    AppendBe16(m4, 95);
    m4.push_back(0x02);
    AppendBe16(m4, 0x030Au); // Secure | MIC | Pairwise | Ver=2
    AppendBe16(m4, 16);
    AppendBe64(m4, 2);       // Replay counter = 2
    m4.insert(m4.end(), 32 + 16 + 8 + 8 + 16, 0);
    AppendBe16(m4, 0);
    uint8_t m4Mic[16];
    CHECK(crypto::ComputeEapolMic(gpPtk, m4.data(), m4.size(), m4Mic));
    std::memcpy(m4.data() + 81, m4Mic, 16);

    radio.InjectRx(wrapStaEapol(m4));
    CHECK(joined && joinedWpa2);

    // Bidirectional AES-128-CCMP encrypted data TX (DRH -> GamePad)
    std::vector<uint8_t> videoEth(14 + 32, 0x42);
    std::memcpy(videoEth.data(), sta, 6);
    std::memcpy(videoEth.data() + 6, bssid, 6);
    videoEth[12] = 0x08; videoEth[13] = 0x00;
    radio.ClearTx();
    CHECK(ap.SendEthernet(videoEth.data(), videoEth.size()));
    auto txEnc = radio.TakeTx();
    CHECK(txEnc.size() == 1);
    const auto& encTx = txEnc[0];
    CHECK((encTx[1] & 0x40u) != 0);
    uint64_t txPn = 0;
    std::vector<uint8_t> decTx;
    CHECK(crypto::CcmpDecrypt(gpPtk + 32, encTx.data(), encTx.size(), 26, txPn, decTx));
    CHECK(decTx.size() == 8 + 32 && decTx[6] == 0x08 && decTx[7] == 0x00 && decTx[8] == 0x42);

    // Encrypted data RX (GamePad -> DRH) + replay protection
    uint8_t rxHdr[26] = {};
    rxHdr[0] = 0x88; rxHdr[1] = 0x01; // QoS Data, ToDS=1
    std::memcpy(rxHdr + 4, bssid, 6);
    std::memcpy(rxHdr + 10, sta, 6);
    std::memcpy(rxHdr + 16, bssid, 6);
    rxHdr[24] = 0x06;
    const std::vector<uint8_t> hidLlc = {0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00, 0x08, 0x00, 0xDE, 0xAD, 0xBE, 0xEF};
    std::vector<uint8_t> encRx;
    CHECK(crypto::CcmpEncrypt(gpPtk + 32, 0, 1, rxHdr, 26, hidLlc.data(), hidLlc.size(), encRx));
    ethRx.clear();
    radio.InjectRx(encRx);
    CHECK(ethRx.size() == 1);
    CHECK(ethRx[0].size() == 14 + 4 && ethRx[0][14] == 0xDE && ethRx[0][17] == 0xEF);

    // Replaying exact same PN=1 frame MUST be dropped!
    radio.InjectRx(encRx);
    CHECK(ethRx.size() == 1);

    // Block Ack ADDBA Req -> ADDBA Resp
    std::vector<uint8_t> addba;
    AppendLe16(addba, 0x00D0); AppendLe16(addba, 0);
    addba.insert(addba.end(), bssid, bssid + 6);
    addba.insert(addba.end(), sta, sta + 6);
    addba.insert(addba.end(), bssid, bssid + 6);
    AppendLe16(addba, 0x0030);
    addba.push_back(3); addba.push_back(0); addba.push_back(7); // Cat=3, Act=0, Token=7
    AppendLe16(addba, uint16_t((1u << 1) | (5u << 2) | (16u << 6)));
    AppendLe16(addba, 0); AppendLe16(addba, 0);
    radio.ClearTx();
    radio.InjectRx(addba);
    auto txBa = radio.TakeTx();
    CHECK(txBa.size() == 1 && txBa[0][0] == 0xD0 && txBa[0][24] == 3 && txBa[0][25] == 1 && txBa[0][26] == 7);

    // Wildcard ProbeReq while streaming: ignore unrelated neighbors, answer the known GamePad
    auto makeWildcardProbe = [&](const uint8_t srcMac[6]) {
        std::vector<uint8_t> pr;
        AppendLe16(pr, 0x0040); AppendLe16(pr, 0); // Probe Request
        const uint8_t bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        pr.insert(pr.end(), bcast, bcast + 6);
        pr.insert(pr.end(), srcMac, srcMac + 6);
        pr.insert(pr.end(), bcast, bcast + 6);
        AppendLe16(pr, 0x0040);
        pr.push_back(0x00); pr.push_back(0x00); // Wildcard SSID (len 0)
        return pr;
    };
    const uint8_t stranger[6] = {0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC};
    radio.ClearTx();
    radio.InjectRx(makeWildcardProbe(stranger));
    CHECK(radio.TakeTx().empty());
    radio.InjectRx(makeWildcardProbe(sta));
    {
        auto txPr = radio.TakeTx();
        CHECK(txPr.size() == 1 && txPr[0][0] == 0x50); // Probe Response
    }

    // Re-association from an already-authorized station without a prior Disassoc (e.g. GamePad
    // rebooting into vWii display mode 1): must notify DRH of station-left before starting a new
    // 4-way handshake so DRH resets its DHCP/HID/video session cleanly.
    left = false;
    joined = false;
    joinedWpa2 = false;
    radio.ClearTx();
    radio.InjectRx(assoc);
    CHECK(left);
    CHECK(!joined);
    {
        auto txReM1 = radio.TakeTx();
        CHECK(txReM1.size() >= 2 && txReM1.front()[0] == 0x10);
        // Must not transmit encrypted frames using old PTK while handshake is in progress
        CHECK(!ap.SendEthernet(videoEth.data(), videoEth.size()));
    }

    ap.Stop();
    std::printf("[PASS] Open/WPS + Nintendo WPA2-PSK 4-way handshake + CCMP + replay + ADDBA + vWii reassoc\n");
}

void TestWakeListener() {
    MockRadio radio;
    SoftAp ap;
    SoftApCallbacks cbs;
    CHECK(ap.Start(&radio, cbs));

    const uint8_t consoleMac[6] = {0x00, 0x90, 0x4C, 0x51, 0xA8, 0xE5};
    const uint8_t padMac[6]     = {0x40, 0xD2, 0x8A, 0x82, 0x6C, 0x72};
    const uint8_t wakeKey[16]   = {0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87,
                                   0x98, 0xA9, 0xBA, 0xCB, 0xDC, 0xED, 0xFE, 0x0F};
    const uint8_t wrongKey[16]  = {0xFF, 0xEE, 0xDD, 0xCC, 0xBB, 0xAA, 0x99, 0x88,
                                   0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, 0x00};

    // Verify outgoing Broadcom 4319/43237 wowl_pkt frame format (67 bytes, FC=0x4188, Dur=0x003c, TID=7, PN=1)
    std::vector<uint8_t> eth(14 + 25, 0);
    std::memcpy(eth.data(), padMac, 6);
    std::memcpy(eth.data() + 6, consoleMac, 6);
    eth[12] = 0x00; eth[13] = 0x19;
    std::memcpy(eth.data() + 15, consoleMac, 6);
    eth[21] = 0x01; // Wake type = 1 (10 ms GPIO pulse)

    radio.ClearTx();
    CHECK(ap.SendWakePacket(eth.data(), eth.size(), wakeKey));
    auto tx = radio.TakeTx();
    CHECK(!tx.empty());
    const auto& pkt = tx[0];
    CHECK(pkt.size() == 67);
    CHECK(pkt[0] == 0x88 && pkt[1] == 0x41);                 // QoS Data, ToDS=1, Protected=1
    CHECK(pkt[2] == 0x3C && pkt[3] == 0x00);                 // Duration = 0x003c
    CHECK(std::memcmp(pkt.data() + 4, padMac, 6) == 0);      // A1 = DA
    CHECK(std::memcmp(pkt.data() + 10, consoleMac, 6) == 0); // A2 = SA
    CHECK(std::memcmp(pkt.data() + 16, padMac, 6) == 0);     // A3 = DA
    CHECK(pkt[22] == 0xC0 && pkt[23] == 0x02);               // SeqCtl = 0x02c0
    CHECK(pkt[24] == 0x07 && pkt[25] == 0x00);               // QoS TID = 7

    uint64_t pnOut = 0;
    std::vector<uint8_t> dec;
    CHECK(crypto::CcmpDecrypt(wakeKey, pkt.data(), pkt.size(), 26, pnOut, dec));
    CHECK(pnOut == 1);
    CHECK(dec.size() == 25 && dec[0] == 0x00 && std::memcmp(dec.data() + 1, consoleMac, 6) == 0 && dec[7] == 0x01);

    ap.ListenForWake(consoleMac, padMac, wakeKey);
    uint8_t gpHdr[26] = {};
    gpHdr[0] = 0x88; gpHdr[1] = 0x01;
    std::memcpy(gpHdr + 4, consoleMac, 6);
    std::memcpy(gpHdr + 10, padMac, 6);
    std::memcpy(gpHdr + 16, consoleMac, 6);
    gpHdr[24] = 0x07;
    std::vector<uint8_t> gpPlain(25, 0);
    std::memcpy(gpPlain.data() + 1, padMac, 6);

    std::vector<uint8_t> badFrame, goodFrame;
    CHECK(crypto::CcmpEncrypt(wrongKey, 0, 1, gpHdr, 26, gpPlain.data(), gpPlain.size(), badFrame));
    radio.InjectRx(badFrame);
    CHECK(!ap.TakeWakeHeard());

    CHECK(crypto::CcmpEncrypt(wakeKey, 0, 2, gpHdr, 26, gpPlain.data(), gpPlain.size(), goodFrame));
    radio.InjectRx(goodFrame);
    CHECK(ap.TakeWakeHeard());
    CHECK(!ap.TakeWakeHeard());

    ap.Stop();
    std::printf("[PASS] Real GamePad -> console wake-on-wireless listener\n");
}

} // namespace

int main() {
    TestChanspecDecode();
    TestCryptoPrimitives();
    TestOpenWpsAndSecuredWpa2Flows();
    TestWakeListener();
    std::printf("ALL softap_check tests PASSED\n");
    return 0;
}
