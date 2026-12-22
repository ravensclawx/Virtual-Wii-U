#include "host/radio/softap.h"
#include "host/platform.h"
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <pthread.h>

namespace host::radio {

namespace crypto {

// Exact Nintendo Wii U RSN IE verified from Wii U GamePad Wi-Fi firmware (OUI A4:C0:E1)
const uint8_t kNintendoRsnIe[22] = {
    0x30, 0x14,
    0x01, 0x00,                   // RSN version 1
    0xA4, 0xC0, 0xE1, 0x04,       // Group cipher: Nintendo CCMP
    0x01, 0x00,                   // Pairwise count: 1
    0xA4, 0xC0, 0xE1, 0x04,       // Pairwise cipher: Nintendo CCMP
    0x01, 0x00,                   // AKM count: 1
    0xA4, 0xC0, 0xE1, 0x02,       // AKM: Nintendo PSK
    0x00, 0x00                    // RSN capabilities
};

const uint8_t kNintendoOui[3] = { 0xA4, 0xC0, 0xE1 };

namespace {

int HexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

void BuildCcmpAadAndNonce(const uint8_t* hdr, size_t hdrLen, uint64_t pn,
                          uint8_t aad[24], size_t& aadLen, uint8_t nonce[13]) {
    const bool isQos = ((hdr[0] & 0x8C) == 0x88) && hdrLen >= 26;

    // IEEE 802.11-2012 11.4.3.3.3 AAD
    aad[0] = uint8_t(hdr[0] & 0x8Fu);               // mask subtype bits 4..6 (keep QoS bit 7)
    // Mask Retry/PwrMgt/MoreData (and Order bit 7 for QoS Data frames per 802.11n), force Protected=1
    aad[1] = uint8_t((hdr[1] & (isQos ? 0x47u : 0xC7u)) | 0x40u);
    std::memcpy(aad + 2, hdr + 4, 18);              // A1 (6), A2 (6), A3 (6)
    aad[20] = uint8_t(hdr[22] & 0x0Fu);             // Sequence Control: fragment only
    aad[21] = 0x00;
    if (isQos) {
        aad[22] = uint8_t(hdr[24] & 0x0Fu);         // QoS TID only
        aad[23] = 0x00;
        aadLen = 24;
    } else {
        aadLen = 22;
    }

    // IEEE 802.11i 8.3.3.3.2 Nonce: priority(1) | A2(6) | PN5..PN0(6)
    nonce[0] = isQos ? uint8_t(hdr[24] & 0x0Fu) : 0x00;
    std::memcpy(nonce + 1, hdr + 10, 6);            // A2
    nonce[7]  = uint8_t((pn >> 40) & 0xFFu);
    nonce[8]  = uint8_t((pn >> 32) & 0xFFu);
    nonce[9]  = uint8_t((pn >> 24) & 0xFFu);
    nonce[10] = uint8_t((pn >> 16) & 0xFFu);
    nonce[11] = uint8_t((pn >> 8)  & 0xFFu);
    nonce[12] = uint8_t(pn & 0xFFu);
}

} // namespace

bool ParsePmk(const std::string& key, const std::string& ssid, uint8_t outPmk[32]) {
    if (key.empty()) return false;
    // 64 hex chars -> 32-byte raw PMK (DRH's standard WLC_SET_WSEC_PMK format)
    if (key.size() == 64) {
        bool allHex = true;
        for (char c : key) if (HexVal(c) < 0) { allHex = false; break; }
        if (allHex) {
            for (int i = 0; i < 32; i++) {
                outPmk[i] = uint8_t((HexVal(key[i * 2]) << 4) | HexVal(key[i * 2 + 1]));
            }
            return true;
        }
    }
    // 32-byte raw binary PMK if non-printable
    if (key.size() == 32) {
        bool anyNonPrint = false;
        for (unsigned char c : key) if (c < 0x20 || c > 0x7E) { anyNonPrint = true; break; }
        if (anyNonPrint) {
            std::memcpy(outPmk, key.data(), 32);
            return true;
        }
    }
    // Fallback: IEEE 802.11i PBKDF2-HMAC-SHA1 (4096 iterations)
    return PKCS5_PBKDF2_HMAC_SHA1(key.data(), int(key.size()),
                                  reinterpret_cast<const unsigned char*>(ssid.data()), int(ssid.size()),
                                  4096, 32, outPmk) == 1;
}

void DeriveNintendoPtk(const uint8_t pmk[32],
                       const uint8_t aa[6], const uint8_t spa[6],
                       const uint8_t anonce[32], const uint8_t snonce[32],
                       uint8_t outPtk[48]) {
    // IEEE 802.11i PRF-384(PMK, "Pairwise key expansion", min(AA,SPA)||max(AA,SPA)||min(AN,SN)||max(AN,SN))
    static const char kLabel[] = "Pairwise key expansion";
    constexpr size_t kLabelLen = sizeof(kLabel) - 1; // 22 bytes

    uint8_t msg[kLabelLen + 1 + 76 + 1];
    size_t pos = 0;
    std::memcpy(msg + pos, kLabel, kLabelLen); pos += kLabelLen;
    msg[pos++] = 0x00;

    if (std::memcmp(aa, spa, 6) < 0) {
        std::memcpy(msg + pos, aa, 6);  pos += 6;
        std::memcpy(msg + pos, spa, 6); pos += 6;
    } else {
        std::memcpy(msg + pos, spa, 6); pos += 6;
        std::memcpy(msg + pos, aa, 6);  pos += 6;
    }

    if (std::memcmp(anonce, snonce, 32) < 0) {
        std::memcpy(msg + pos, anonce, 32); pos += 32;
        std::memcpy(msg + pos, snonce, 32); pos += 32;
    } else {
        std::memcpy(msg + pos, snonce, 32); pos += 32;
        std::memcpy(msg + pos, anonce, 32); pos += 32;
    }

    uint8_t raw[60];
    for (uint8_t ctr = 0; ctr < 3; ctr++) {
        msg[pos] = ctr;
        unsigned int mdLen = 20;
        HMAC(EVP_sha1(), pmk, 32, msg, pos + 1, raw + ctr * 20, &mdLen);
    }

    // Nintendo Wii U GamePad Wi-Fi PTK quirk (verified from gp_wifi.bin 0x24b78..0x24c38):
    // 48-byte PTK is rotated LEFT by 3 bytes: dst[0..44] = raw[3..47], dst[45..47] = raw[0..2].
    std::memcpy(outPtk, raw + 3, 45);
    std::memcpy(outPtk + 45, raw, 3);
}

bool ComputeEapolMic(const uint8_t kck[16], const uint8_t* eapol, size_t len, uint8_t outMic[16]) {
    if (len < 99) return false;
    std::vector<uint8_t> tmp(eapol, eapol + len);
    std::memset(tmp.data() + 81, 0, 16);
    uint8_t full[20];
    unsigned int mdLen = 20;
    if (!HMAC(EVP_sha1(), kck, 16, tmp.data(), tmp.size(), full, &mdLen)) return false;
    std::memcpy(outMic, full, 16);
    return true;
}

bool AesKeyWrap(const uint8_t kek[16], const uint8_t* plain, size_t plainLen, std::vector<uint8_t>& outWrapped) {
    if (plainLen < 16 || (plainLen % 8) != 0) return false;
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;
    EVP_CIPHER_CTX_set_flags(ctx, EVP_CIPHER_CTX_FLAG_WRAP_ALLOW);
    bool ok = false;
    outWrapped.resize(plainLen + 8);
    int outl = 0, finl = 0;
    if (EVP_EncryptInit_ex(ctx, EVP_aes_128_wrap(), nullptr, kek, nullptr) == 1 &&
        EVP_EncryptUpdate(ctx, outWrapped.data(), &outl, plain, int(plainLen)) == 1 &&
        EVP_EncryptFinal_ex(ctx, outWrapped.data() + outl, &finl) == 1) {
        outWrapped.resize(size_t(outl + finl));
        ok = (outWrapped.size() == plainLen + 8);
    }
    EVP_CIPHER_CTX_free(ctx);
    return ok;
}

bool AesKeyUnwrap(const uint8_t kek[16], const uint8_t* wrapped, size_t wrappedLen, std::vector<uint8_t>& outPlain) {
    if (wrappedLen < 24 || (wrappedLen % 8) != 0) return false;
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;
    EVP_CIPHER_CTX_set_flags(ctx, EVP_CIPHER_CTX_FLAG_WRAP_ALLOW);
    bool ok = false;
    outPlain.resize(wrappedLen);
    int outl = 0, finl = 0;
    if (EVP_DecryptInit_ex(ctx, EVP_aes_128_wrap(), nullptr, kek, nullptr) == 1 &&
        EVP_DecryptUpdate(ctx, outPlain.data(), &outl, wrapped, int(wrappedLen)) == 1 &&
        EVP_DecryptFinal_ex(ctx, outPlain.data() + outl, &finl) == 1) {
        outPlain.resize(size_t(outl + finl));
        ok = (outPlain.size() == wrappedLen - 8);
    }
    EVP_CIPHER_CTX_free(ctx);
    return ok;
}

namespace {

struct ThreadLocalCipherCtx {
    EVP_CIPHER_CTX* ctx = nullptr;
    ThreadLocalCipherCtx() : ctx(EVP_CIPHER_CTX_new()) {}
    ~ThreadLocalCipherCtx() { if (ctx) EVP_CIPHER_CTX_free(ctx); }
};

EVP_CIPHER_CTX* BorrowCcmCtx() {
    thread_local ThreadLocalCipherCtx holder;
    if (holder.ctx) EVP_CIPHER_CTX_reset(holder.ctx);
    return holder.ctx;
}

} // namespace

bool CcmpEncrypt(const uint8_t key[16], uint8_t keyId, uint64_t pn,
                 const uint8_t* dot11Hdr, size_t hdrLen,
                 const uint8_t* plain, size_t plainLen,
                 std::vector<uint8_t>& outFrame) {
    if (hdrLen < 24) return false;
    uint8_t aad[24];
    size_t aadLen = 0;
    uint8_t nonce[13];
    BuildCcmpAadAndNonce(dot11Hdr, hdrLen, pn, aad, aadLen, nonce);

    outFrame.resize(hdrLen + 8 + plainLen + 8);
    std::memcpy(outFrame.data(), dot11Hdr, hdrLen);
    outFrame[1] |= 0x40u; // Protected Frame = 1

    uint8_t* ccmp = outFrame.data() + hdrLen;
    ccmp[0] = uint8_t(pn & 0xFFu);
    ccmp[1] = uint8_t((pn >> 8) & 0xFFu);
    ccmp[2] = 0x00;
    ccmp[3] = uint8_t(0x20u | ((keyId & 0x03u) << 6)); // ExtIV = 1 | KeyID
    ccmp[4] = uint8_t((pn >> 16) & 0xFFu);
    ccmp[5] = uint8_t((pn >> 24) & 0xFFu);
    ccmp[6] = uint8_t((pn >> 32) & 0xFFu);
    ccmp[7] = uint8_t((pn >> 40) & 0xFFu);

    EVP_CIPHER_CTX* ctx = BorrowCcmCtx();
    if (!ctx) return false;
    int outl = 0, finl = 0;
    return EVP_EncryptInit_ex(ctx, EVP_aes_128_ccm(), nullptr, nullptr, nullptr) == 1 &&
           EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_CCM_SET_IVLEN, 13, nullptr) == 1 &&
           EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_CCM_SET_TAG, 8, nullptr) == 1 &&
           EVP_EncryptInit_ex(ctx, nullptr, nullptr, key, nonce) == 1 &&
           EVP_EncryptUpdate(ctx, nullptr, &outl, nullptr, int(plainLen)) == 1 &&
           EVP_EncryptUpdate(ctx, nullptr, &outl, aad, int(aadLen)) == 1 &&
           EVP_EncryptUpdate(ctx, ccmp + 8, &outl, plain, int(plainLen)) == 1 &&
           EVP_EncryptFinal_ex(ctx, ccmp + 8 + outl, &finl) == 1 &&
           EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_CCM_GET_TAG, 8, ccmp + 8 + plainLen) == 1;
}

bool CcmpDecrypt(const uint8_t key[16],
                 const uint8_t* dot11Frame, size_t frameLen, size_t hdrLen,
                 uint64_t& outPn, std::vector<uint8_t>& outPlain) {
    if (hdrLen < 24 || frameLen < hdrLen + 16) return false;
    const uint8_t* ccmp = dot11Frame + hdrLen;
    if ((ccmp[3] & 0x20u) == 0) return false; // ExtIV must be 1 for CCMP

    outPn = uint64_t(ccmp[0])
          | (uint64_t(ccmp[1]) << 8)
          | (uint64_t(ccmp[4]) << 16)
          | (uint64_t(ccmp[5]) << 24)
          | (uint64_t(ccmp[6]) << 32)
          | (uint64_t(ccmp[7]) << 40);

    const size_t cipherLen = frameLen - hdrLen - 16;
    const uint8_t* cipher = ccmp + 8;
    const uint8_t* tag = cipher + cipherLen;

    uint8_t aad[24];
    size_t aadLen = 0;
    uint8_t nonce[13];
    BuildCcmpAadAndNonce(dot11Frame, hdrLen, outPn, aad, aadLen, nonce);

    outPlain.resize(cipherLen);
    EVP_CIPHER_CTX* ctx = BorrowCcmCtx();
    if (!ctx) return false;
    int outl = 0;
    return EVP_DecryptInit_ex(ctx, EVP_aes_128_ccm(), nullptr, nullptr, nullptr) == 1 &&
           EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_CCM_SET_IVLEN, 13, nullptr) == 1 &&
           EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_CCM_SET_TAG, 8, const_cast<uint8_t*>(tag)) == 1 &&
           EVP_DecryptInit_ex(ctx, nullptr, nullptr, key, nonce) == 1 &&
           EVP_DecryptUpdate(ctx, nullptr, &outl, nullptr, int(cipherLen)) == 1 &&
           EVP_DecryptUpdate(ctx, nullptr, &outl, aad, int(aadLen)) == 1 &&
           EVP_DecryptUpdate(ctx, outPlain.data(), &outl, cipher, int(cipherLen)) > 0;
}

} // namespace crypto

namespace {

constexpr uint8_t kBcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
constexpr uint8_t kLlcSnap[6] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00 };

// 5 GHz OFDM Supported Rates: 6*, 9, 12*, 18, 24*, 36, 48, 54 Mbps
constexpr uint8_t kRates5g[8] = { 0x8C, 0x12, 0x98, 0x24, 0xB0, 0x48, 0x60, 0x6C };

// WMM Parameter Element (OUI 00:50:F2:02:01:01, BE/BK/VI/VO tuned for low-latency DRC)
constexpr uint8_t kWmmParamIe[26] = {
    0xDD, 0x18,
    0x00, 0x50, 0xF2, 0x02, 0x01, 0x01, 0x80, 0x00,
    0x03, 0xA4, 0x00, 0x00, // AC_BE
    0x27, 0xA4, 0x00, 0x00, // AC_BK
    0x42, 0x43, 0x5E, 0x00, // AC_VI
    0x62, 0x32, 0x2F, 0x00  // AC_VO
};

void AppendLe16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(uint8_t(x & 0xFFu));
    v.push_back(uint8_t((x >> 8) & 0xFFu));
}

void AppendLe64(std::vector<uint8_t>& v, uint64_t x) {
    for (int i = 0; i < 8; i++) v.push_back(uint8_t((x >> (8 * i)) & 0xFFu));
}

void AppendBe16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(uint8_t((x >> 8) & 0xFFu));
    v.push_back(uint8_t(x & 0xFFu));
}

void AppendBe64(std::vector<uint8_t>& v, uint64_t x) {
    for (int i = 7; i >= 0; i--) v.push_back(uint8_t((x >> (8 * i)) & 0xFFu));
}

uint16_t ReadLe16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
uint16_t ReadBe16(const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); }
uint64_t ReadBe64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | p[i];
    return v;
}

void AppendHtIes(std::vector<uint8_t>& out, uint8_t channel, uint8_t bwMhz) {
    // HT Capabilities IE (ID=0x2D, len=26)
    const uint16_t htCap = (bwMhz == 40) ? 0x016Eu : 0x012Cu; // 20/40MHz, SGI20/40, RxSTBC 1SS
    out.push_back(0x2D);
    out.push_back(26);
    AppendLe16(out, htCap);
    out.push_back(0x17); // AMPDU params: max 64K, density 4us
    // Supported MCS set (16 bytes): MCS 0..15 (2SS)
    out.push_back(0xFF);
    out.push_back(0xFF);
    for (int i = 0; i < 14; i++) out.push_back(0x00);
    // HT Extended Caps (2), TxBF Caps (4), ASEL (1)
    for (int i = 0; i < 7; i++) out.push_back(0x00);

    // HT Operation IE (ID=0x3D, len=22)
    out.push_back(0x3D);
    out.push_back(22);
    out.push_back(channel);
    out.push_back(bwMhz == 40 ? 0x05 : 0x00); // secondary channel above + any channel width
    for (int i = 0; i < 20; i++) out.push_back(0x00);
}

void AppendCountry5gIe(std::vector<uint8_t>& out) {
    // Country IE: "US ", UNII-1 (ch 36..48, 4 ch, 20 dBm) + UNII-3 (ch 149..165, 5 ch, 20 dBm)
    static const uint8_t kCountry[] = {
        0x07, 0x0A,
        'U', 'S', ' ',
        36, 4, 20,
        149, 5, 20,
        0x00 // pad to even length
    };
    out.insert(out.end(), std::begin(kCountry), std::end(kCountry));
}

} // namespace

SoftAp::SoftAp() {
    RAND_bytes(gtk_, sizeof(gtk_));
}

SoftAp::~SoftAp() {
    Stop();
}

uint16_t SoftAp::NextSeq() {
    uint16_t s = seqCounter_;
    seqCounter_ = uint16_t((seqCounter_ + 1u) & 0x0FFFu);
    return uint16_t(s << 4);
}

uint16_t SoftAp::NextTidSeq(Station& st, uint8_t tid) {
    uint16_t& ctr = st.txSeq[tid & 0x0Fu];
    const uint16_t s = ctr;
    ctr = uint16_t((ctr + 1u) & 0x0FFFu);
    return uint16_t(s << 4);
}

bool SoftAp::Start(RadioDevice* radio, SoftApCallbacks callbacks) {
    Stop();
    if (!radio || !radio->IsOpen()) return false;
    radio_ = radio;
    cb_ = std::move(callbacks);
    radio_->SetRxCallback([this](const uint8_t* frame, size_t len, const RadioRxMeta& meta) {
        HandleRxFrame(frame, len, meta);
    });
    running_.store(true, std::memory_order_release);
    beaconThread_ = std::thread([this] { BeaconLoop(); });
    return true;
}

void SoftAp::StopWakeTx() {
    wakeTxStop_.store(true, std::memory_order_release);
    if (wakeTxThread_.joinable()) wakeTxThread_.join();
}

void SoftAp::Stop() {
    running_.store(false, std::memory_order_release);
    wakeListen_.store(false, std::memory_order_release);
    StopWakeTx();
    if (beaconThread_.joinable()) beaconThread_.join();
    if (radio_) {
        radio_->SetRxCallback(nullptr);
        radio_ = nullptr;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    stations_.clear();
}

void SoftAp::Configure(const SoftApConfig& cfg) {
    if (!cfg.up) StopWakeTx();
    std::vector<std::array<uint8_t, 6>> leftMacs;
    bool tuneChanged = false;
    bool bssidChanged = false;
    uint8_t newCh = cfg.channel ? cfg.channel : 36;
    uint8_t newBw = (cfg.bwMhz == 40) ? 40 : 20;
    uint8_t newBssid[6];
    std::memcpy(newBssid, cfg.bssid, 6);
    bool newUp = cfg.up;

    std::vector<uint8_t> hwBeaconBuf;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        const bool wasUp = cfg_.up;
        const bool netChanged = (cfg_.ssid != cfg.ssid) || (cfg_.wsec != cfg.wsec) ||
                                (cfg_.key != cfg.key) || (cfg_.channel != newCh) || (cfg_.bwMhz != newBw);
        tuneChanged = (cfg_.channel != newCh) || (cfg_.bwMhz != newBw) || (!wasUp && cfg.up);
        bssidChanged = (std::memcmp(cfg_.bssid, cfg.bssid, 6) != 0) || (wasUp != cfg.up);

        if ((wasUp && !cfg.up) || (wasUp && netChanged)) {
            for (const auto& st : stations_) {
                SendDeauthLocked(st.mac, 3); // Deauth: station leaving / AP reconfiguring
                std::array<uint8_t, 6> m{};
                std::memcpy(m.data(), st.mac, 6);
                leftMacs.push_back(m);
            }
            stations_.clear();
        }

        cfg_ = cfg;
        cfg_.channel = newCh;
        if (newUp) lastChannel_ = newCh;
        cfg_.bwMhz = newBw;
        hasPmk_ = (cfg_.wsec != 0) && crypto::ParsePmk(cfg_.key, cfg_.ssid, pmk_);
        if (cfg_.wsec != 0 && netChanged) {
            RAND_bytes(gtk_, sizeof(gtk_));
            groupTxPn_ = 1;
        }
        if (newUp && !cfg_.ssid.empty()) {
            hwBeaconBuf = BuildBeaconOrProbeResp(false, kBcast, 0);
        } else {
            hwBeaconActive_ = false;
        }
    }

    if (radio_ && radio_->IsOpen()) {
        if (bssidChanged) radio_->SetBssid(newBssid, newBssid, newUp);
        if (tuneChanged && newUp) radio_->SetChannel(newCh, newBw);
        if (!hwBeaconBuf.empty()) {
            const bool hwOk = radio_->UploadBeaconTemplate(hwBeaconBuf.data(), hwBeaconBuf.size());
            std::lock_guard<std::mutex> lk(mutex_);
            hwBeaconActive_ = hwOk;
        }
    }

    for (const auto& m : leftMacs) {
        if (cb_.onStationLeft) cb_.onStationLeft(m.data());
    }

    if (newUp && !cfg.ssid.empty()) {
        std::printf("[SoftAP] AP UP ssid=\"%s\" ch=%u (%u MHz) wsec=0x%x pmk=%s vndr_ies=%zu bcn=%s\n",
                    cfg.ssid.c_str(), newCh, newBw, cfg.wsec,
                    hasPmk_ ? "ready" : "none", cfg.vendorIes.size(),
                    hwBeaconActive_ ? "hw" : "sw");
    } else if (!newUp) {
        std::printf("[SoftAP] AP DOWN\n");
    }
}

SoftAp::Station* SoftAp::FindStationLocked(const uint8_t mac[6]) {
    for (auto& st : stations_) {
        if (std::memcmp(st.mac, mac, 6) == 0) return &st;
    }
    return nullptr;
}

int8_t SoftAp::GetStationRssi(const uint8_t staMac[6]) const {
    std::lock_guard<std::mutex> lk(mutex_);
    for (const auto& st : stations_) {
        if (std::memcmp(st.mac, staMac, 6) == 0) return st.rssi;
    }
    return -40;
}

std::vector<uint8_t> SoftAp::BuildBeaconOrProbeResp(bool isProbeResp, const uint8_t dst[6], uint64_t tsfUs) const {
    std::vector<uint8_t> f;
    f.reserve(256);

    // 24-byte 802.11 Mgmt Header
    AppendLe16(f, isProbeResp ? 0x0050u : 0x0080u);
    AppendLe16(f, 0x0000u);
    f.insert(f.end(), dst, dst + 6);
    f.insert(f.end(), cfg_.bssid, cfg_.bssid + 6);
    f.insert(f.end(), cfg_.bssid, cfg_.bssid + 6);
    AppendLe16(f, 0x0000u); // seq stamped by caller or HW

    // Fixed fields (12 bytes): Timestamp(8), Beacon Interval(2), Capability(2)
    AppendLe64(f, tsfUs);
    AppendLe16(f, 100); // 100 TU = 102.4 ms
    uint16_t cap = 0x0001u | 0x0400u; // ESS | Short Slot Time
    if (cfg_.wsec != 0) cap |= 0x0010u; // Privacy
    AppendLe16(f, cap);

    // SSID IE (0x00)
    const size_t ssidLen = std::min<size_t>(cfg_.ssid.size(), 32);
    f.push_back(0x00);
    f.push_back(uint8_t(ssidLen));
    f.insert(f.end(), cfg_.ssid.begin(), cfg_.ssid.begin() + long(ssidLen));

    // Supported Rates IE (0x01)
    f.push_back(0x01);
    f.push_back(sizeof(kRates5g));
    f.insert(f.end(), std::begin(kRates5g), std::end(kRates5g));

    // DS Parameter Set IE (0x03)
    f.push_back(0x03);
    f.push_back(1);
    f.push_back(cfg_.channel);

    // TIM IE (0x05) for Beacon only
    if (!isProbeResp) {
        f.push_back(0x05);
        f.push_back(4);
        f.push_back(0x00); // DTIM Count
        f.push_back(0x01); // DTIM Period
        f.push_back(0x00); // Bitmap Control
        f.push_back(0x00); // Partial Virtual Bitmap
    }

    // Country IE (5 GHz)
    AppendCountry5gIe(f);

    // Nintendo RSN IE (0x30) when secured
    if (cfg_.wsec != 0) {
        f.insert(f.end(), std::begin(crypto::kNintendoRsnIe), std::end(crypto::kNintendoRsnIe));
    }

    // 802.11n HT Capabilities & HT Operation
    AppendHtIes(f, cfg_.channel, cfg_.bwMhz);

    // WMM Parameter Element
    f.insert(f.end(), std::begin(kWmmParamIe), std::end(kWmmParamIe));

    // DRH Vendor IEs (WPS IEs during pairing, Nintendo DRC vendor IEs during normal operation)
    const uint32_t wantFlag = isProbeResp ? 0x02u : 0x01u;
    for (const auto& vie : cfg_.vendorIes) {
        if (vie.payload.empty() || vie.payload.size() > 255) continue;
        if (vie.pktFlags != 0 && (vie.pktFlags & wantFlag) == 0) continue;
        f.push_back(0xDD);
        f.push_back(uint8_t(vie.payload.size()));
        f.insert(f.end(), vie.payload.begin(), vie.payload.end());
    }

    return f;
}

void SoftAp::SendAuthRespLocked(const uint8_t dst[6], uint16_t status) {
    if (!radio_) return;
    std::vector<uint8_t> f;
    f.reserve(32);
    AppendLe16(f, 0x00B0u); // Authentication
    AppendLe16(f, 0x0000u);
    f.insert(f.end(), dst, dst + 6);
    f.insert(f.end(), cfg_.bssid, cfg_.bssid + 6);
    f.insert(f.end(), cfg_.bssid, cfg_.bssid + 6);
    AppendLe16(f, NextSeq());
    AppendLe16(f, 0x0000u); // Open System
    AppendLe16(f, 0x0002u); // Seq 2
    AppendLe16(f, status);
    radio_->TxFrame(f.data(), f.size(), RadioTxQueue::Mgmt, false, false);
}

void SoftAp::SendAssocRespLocked(const uint8_t dst[6], bool reassoc, uint16_t aid, uint16_t status) {
    if (!radio_) return;
    std::vector<uint8_t> f;
    f.reserve(160);
    AppendLe16(f, reassoc ? 0x0030u : 0x0010u); // Reassoc Resp / Assoc Resp
    AppendLe16(f, 0x0000u);
    f.insert(f.end(), dst, dst + 6);
    f.insert(f.end(), cfg_.bssid, cfg_.bssid + 6);
    f.insert(f.end(), cfg_.bssid, cfg_.bssid + 6);
    AppendLe16(f, NextSeq());

    uint16_t cap = 0x0001u | 0x0400u;
    if (cfg_.wsec != 0) cap |= 0x0010u;
    AppendLe16(f, cap);
    AppendLe16(f, status);
    AppendLe16(f, uint16_t(0xC000u | (aid & 0x3FFFu)));

    f.push_back(0x01);
    f.push_back(sizeof(kRates5g));
    f.insert(f.end(), std::begin(kRates5g), std::end(kRates5g));
    AppendHtIes(f, cfg_.channel, cfg_.bwMhz);
    f.insert(f.end(), std::begin(kWmmParamIe), std::end(kWmmParamIe));

    for (const auto& vie : cfg_.vendorIes) {
        if (vie.payload.empty() || vie.payload.size() > 255) continue;
        if ((vie.pktFlags & 0x04u) == 0) continue; // AssocResp vendor IEs
        f.push_back(0xDD);
        f.push_back(uint8_t(vie.payload.size()));
        f.insert(f.end(), vie.payload.begin(), vie.payload.end());
    }

    radio_->TxFrame(f.data(), f.size(), RadioTxQueue::Mgmt, false, false);
}

void SoftAp::SendDeauthLocked(const uint8_t dst[6], uint16_t reason) {
    if (!radio_) return;
    std::vector<uint8_t> f;
    f.reserve(28);
    AppendLe16(f, 0x00C0u); // Deauthentication
    AppendLe16(f, 0x0000u);
    f.insert(f.end(), dst, dst + 6);
    f.insert(f.end(), cfg_.bssid, cfg_.bssid + 6);
    f.insert(f.end(), cfg_.bssid, cfg_.bssid + 6);
    AppendLe16(f, NextSeq());
    AppendLe16(f, reason);
    radio_->TxFrame(f.data(), f.size(), RadioTxQueue::Mgmt, true, false);
}

void SoftAp::SendAddbaRespLocked(const uint8_t dst[6], uint8_t dialogToken, uint8_t tid, uint16_t paramSet) {
    if (!radio_) return;
    std::vector<uint8_t> f;
    f.reserve(36);
    AppendLe16(f, 0x00D0u); // Action
    AppendLe16(f, 0x0000u);
    f.insert(f.end(), dst, dst + 6);
    f.insert(f.end(), cfg_.bssid, cfg_.bssid + 6);
    f.insert(f.end(), cfg_.bssid, cfg_.bssid + 6);
    AppendLe16(f, NextSeq());

    f.push_back(0x03); // Category: Block Ack
    f.push_back(0x01); // Action: ADDBA Response
    f.push_back(dialogToken);
    AppendLe16(f, 0x0000u); // Status: Success
    // BA Parameter Set: AMSDU=0, Policy=1 (Immediate BA), TID, BufferSize=32 (or requested if smaller)
    uint16_t reqBuf = (paramSet >> 6) & 0x3FFu;
    uint16_t bufSz = (reqBuf > 0 && reqBuf < 32) ? reqBuf : 32u;
    uint16_t respParam = uint16_t((1u << 1) | ((tid & 0x0Fu) << 2) | (bufSz << 6));
    AppendLe16(f, respParam);
    AppendLe16(f, 0x0000u); // BA Timeout = 0 (never)
    radio_->TxFrame(f.data(), f.size(), RadioTxQueue::Mgmt, false, false);
}

bool SoftAp::SendEapolFrameLocked(const uint8_t dst[6], const uint8_t* eapol, size_t len) {
    if (!radio_) return false;
    std::vector<uint8_t> f;
    f.reserve(26 + 8 + len);
    // QoS Data, FromDS=1, Protected=0
    AppendLe16(f, 0x0288u);
    AppendLe16(f, 0x0000u);
    f.insert(f.end(), dst, dst + 6);               // A1 = STA
    f.insert(f.end(), cfg_.bssid, cfg_.bssid + 6); // A2 = BSSID
    f.insert(f.end(), cfg_.bssid, cfg_.bssid + 6); // A3 = SA (AP)
    AppendLe16(f, NextSeq());
    AppendLe16(f, 0x0006u);                        // QoS TID 6 (VO)
    f.insert(f.end(), std::begin(kLlcSnap), std::end(kLlcSnap));
    f.push_back(0x88);
    f.push_back(0x8E);
    f.insert(f.end(), eapol, eapol + len);
    return radio_->TxFrame(f.data(), f.size(), RadioTxQueue::Vo, false, false);
}

void SoftAp::SendEapolM1Locked(Station& st) {
    std::vector<uint8_t> eapol;
    eapol.reserve(99);
    eapol.push_back(0x02);        // 802.1X-2004
    eapol.push_back(0x03);        // EAPOL-Key
    AppendBe16(eapol, 95);        // Body length
    eapol.push_back(0x02);        // Descriptor Type: RSN
    AppendBe16(eapol, 0x008Au);   // Key Info: Ver=2 (AES/HMAC-SHA1), Pairwise=1, Ack=1
    AppendBe16(eapol, 16);        // Key Length: 16 (AES-128-CCMP)
    AppendBe64(eapol, st.replayCounter);
    eapol.insert(eapol.end(), st.anonce, st.anonce + 32);
    eapol.insert(eapol.end(), 16, 0x00); // Key IV
    eapol.insert(eapol.end(), 8, 0x00);  // Key RSC
    eapol.insert(eapol.end(), 8, 0x00);  // Reserved
    eapol.insert(eapol.end(), 16, 0x00); // Key MIC (0 in M1)
    AppendBe16(eapol, 0);                // Key Data Length: 0

    SendEapolFrameLocked(st.mac, eapol.data(), eapol.size());
    st.lastRetry = std::chrono::steady_clock::now();
}

void SoftAp::SendEapolM3Locked(Station& st) {
    // Key Data plaintext: Nintendo RSN IE (22B) + Nintendo GTK KDE (24B) + 0xDD padding to multiple of 8 bytes
    std::vector<uint8_t> kd;
    kd.reserve(56);
    kd.insert(kd.end(), std::begin(crypto::kNintendoRsnIe), std::end(crypto::kNintendoRsnIe));
    // GTK KDE: DD 16 <Nintendo OUI A4:C0:E1> 01 <KeyID=1, Tx=0> 00 <16B GTK>
    kd.push_back(0xDD);
    kd.push_back(22);
    kd.insert(kd.end(), std::begin(crypto::kNintendoOui), std::end(crypto::kNintendoOui));
    kd.push_back(0x01); // Data Type: GTK KDE
    kd.push_back(0x01); // KeyID = 1, Tx = 0
    kd.push_back(0x00); // Reserved
    kd.insert(kd.end(), gtk_, gtk_ + 16);

    if ((kd.size() % 8) != 0) {
        kd.push_back(0xDD);
        while ((kd.size() % 8) != 0) kd.push_back(0x00);
    }

    std::vector<uint8_t> wrapped;
    if (!crypto::AesKeyWrap(st.ptk + 16, kd.data(), kd.size(), wrapped)) return;

    std::vector<uint8_t> eapol;
    eapol.reserve(99 + wrapped.size());
    eapol.push_back(0x02);        // 802.1X-2004
    eapol.push_back(0x03);        // EAPOL-Key
    AppendBe16(eapol, uint16_t(95 + wrapped.size()));
    eapol.push_back(0x02);        // Descriptor Type: RSN
    AppendBe16(eapol, 0x13CAu);   // Ver=2 | Pairwise | Install | Ack | MIC | Secure | EncryptedKeyData
    AppendBe16(eapol, 16);        // Key Length: 16
    AppendBe64(eapol, st.replayCounter);
    eapol.insert(eapol.end(), st.anonce, st.anonce + 32);
    eapol.insert(eapol.end(), 16, 0x00); // Key IV
    // Key RSC: last transmitted group PN (0 before first GTK frame so PN=1 > RSC=0 passes replay check)
    const uint64_t groupRsc = (groupTxPn_ > 0) ? (groupTxPn_ - 1) : 0;
    for (int i = 0; i < 6; i++) eapol.push_back(uint8_t((groupRsc >> (8 * i)) & 0xFFu));
    eapol.push_back(0x00);
    eapol.push_back(0x00);
    eapol.insert(eapol.end(), 8, 0x00);  // Reserved
    eapol.insert(eapol.end(), 16, 0x00); // MIC placeholder
    AppendBe16(eapol, uint16_t(wrapped.size()));
    eapol.insert(eapol.end(), wrapped.begin(), wrapped.end());

    uint8_t mic[16];
    if (!crypto::ComputeEapolMic(st.ptk, eapol.data(), eapol.size(), mic)) return;
    std::memcpy(eapol.data() + 81, mic, 16);

    SendEapolFrameLocked(st.mac, eapol.data(), eapol.size());
    st.lastRetry = std::chrono::steady_clock::now();
}

void SoftAp::HandleEapolKeyLocked(Station& st, const uint8_t* eapol, size_t len,
                                  bool& fireJoined, uint8_t joinedMac[6]) {
    if (len < 99) return;
    if (eapol[1] != 0x03 || eapol[4] != 0x02) return; // Must be EAPOL-Key RSN

    const uint16_t bodyLen = ReadBe16(eapol + 2);
    if (size_t(4 + bodyLen) > len) return;
    const size_t eapolLen = 4 + bodyLen;

    const uint16_t keyInfo = ReadBe16(eapol + 5);
    const uint64_t rc = ReadBe64(eapol + 9);
    const uint8_t* nonce = eapol + 17;
    const uint8_t* rxMic = eapol + 81;

    if (st.hs == HandshakeState::WaitM2) {
        // Expect MIC=1, Pairwise=1, Ack=0, Secure=0
        if ((keyInfo & 0x0108u) != 0x0108u || (keyInfo & 0x0080u) != 0) return;
        if (rc != st.replayCounter || !hasPmk_) return;

        uint8_t candPtk[48];
        crypto::DeriveNintendoPtk(pmk_, cfg_.bssid, st.mac, st.anonce, nonce, candPtk);

        uint8_t calcMic[16];
        if (!crypto::ComputeEapolMic(candPtk, eapol, eapolLen, calcMic)) return;
        if (std::memcmp(calcMic, rxMic, 16) != 0) {
            std::printf("[SoftAP] M2 MIC mismatch from %02x:%02x:%02x:%02x:%02x:%02x (wrong PMK?)\n",
                        st.mac[0], st.mac[1], st.mac[2], st.mac[3], st.mac[4], st.mac[5]);
            return;
        }

        std::memcpy(st.snonce, nonce, 32);
        std::memcpy(st.ptk, candPtk, 48);
        st.replayCounter++;
        st.hs = HandshakeState::WaitM4;
        st.retries = 0;
        SendEapolM3Locked(st);
    } else if (st.hs == HandshakeState::WaitM4) {
        // Expect MIC=1, Pairwise=1, Secure=1, Ack=0
        if ((keyInfo & 0x0308u) != 0x0308u || (keyInfo & 0x0080u) != 0) return;
        if (rc != st.replayCounter) return;

        uint8_t calcMic[16];
        if (!crypto::ComputeEapolMic(st.ptk, eapol, eapolLen, calcMic)) return;
        if (std::memcmp(calcMic, rxMic, 16) != 0) {
            std::printf("[SoftAP] M4 MIC mismatch from %02x:%02x:%02x:%02x:%02x:%02x\n",
                        st.mac[0], st.mac[1], st.mac[2], st.mac[3], st.mac[4], st.mac[5]);
            return;
        }

        st.hs = HandshakeState::Authorized;
        st.txPn = 1;
        std::memset(st.txSeq, 0, sizeof(st.txSeq));
        std::memset(st.rxPn, 0, sizeof(st.rxPn));
        std::memset(st.hasRxPn, 0, sizeof(st.hasRxPn));
        fireJoined = true;
        std::memcpy(joinedMac, st.mac, 6);
        std::printf("[SoftAP] Nintendo WPA2-CCMP 4-way handshake complete for %02x:%02x:%02x:%02x:%02x:%02x!\n",
                    st.mac[0], st.mac[1], st.mac[2], st.mac[3], st.mac[4], st.mac[5]);
    }
}

bool SoftAp::BuildWakeFrame(const uint8_t da[6], const uint8_t sa[6], const uint8_t key[16],
                            const std::vector<uint8_t>& plain, int frameIndex,
                            std::vector<uint8_t>& outFrame) {
    // Broadcom 4319/43237 wowl_pkt 802.11 frame format:
    // QoS Data (0x88), ToDS=1 (0x01) + Protected=1 (0x40) [+ Retry=1 (0x08) on retries],
    // Duration=0x003c, A1=DA, A2=SA, A3=DA, QoS TID=7, CCMP KeyID=0, PN=1.
    constexpr int kTxPerSeq = 16;
    constexpr uint16_t kSeqStart = 0x02C0u;
    constexpr uint16_t kDuration = 0x003Cu;
    constexpr uint64_t kWakePn = 1u;

    uint8_t hdr[26] = {};
    hdr[0] = 0x88u;
    hdr[1] = uint8_t(0x01u | ((frameIndex % kTxPerSeq) != 0 ? 0x08u : 0x00u));
    hdr[2] = uint8_t(kDuration & 0xFFu);
    hdr[3] = uint8_t(kDuration >> 8);
    std::memcpy(hdr + 4, da, 6);
    std::memcpy(hdr + 10, sa, 6);
    std::memcpy(hdr + 16, da, 6);
    const uint16_t seqCtl = uint16_t(kSeqStart + ((frameIndex / kTxPerSeq) << 4));
    hdr[22] = uint8_t(seqCtl & 0xFFu);
    hdr[23] = uint8_t(seqCtl >> 8);
    hdr[24] = 0x07u; // QoS TID 7
    hdr[25] = 0x00u;

    return crypto::CcmpEncrypt(key, 0u, kWakePn, hdr, sizeof(hdr),
                               plain.data(), plain.size(), outFrame);
}

bool SoftAp::SendWakePacket(const uint8_t* eth, size_t len, const uint8_t key[16]) {
    if (!eth || len < 14 || !key) return false;
    StopWakeTx();

    std::vector<uint8_t> plain;
    const uint16_t type = ReadBe16(eth + 12);
    if (type >= 0x0600u) {
        plain.insert(plain.end(), kLlcSnap, kLlcSnap + 6);
        plain.push_back(eth[12]);
        plain.push_back(eth[13]);
    }
    plain.insert(plain.end(), eth + 14, eth + len);

    RadioDevice* radio = nullptr;
    uint8_t tuneCh = 0;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!radio_ || !radio_->IsOpen()) return false;
        radio = radio_;
        if (!cfg_.up) tuneCh = lastChannel_ ? lastChannel_ : 36;
        std::memcpy(wakeTxTarget_, eth, 6);
    }

    if (tuneCh) radio->SetChannel(tuneCh, 20);

    std::array<uint8_t, 6> da{}, sa{};
    std::array<uint8_t, 16> k{};
    std::memcpy(da.data(), eth, 6);
    std::memcpy(sa.data(), eth + 6, 6);
    std::memcpy(k.data(), key, 16);

    std::vector<uint8_t> first;
    if (!BuildWakeFrame(da.data(), sa.data(), k.data(), plain, 0, first)) return false;
    const bool ok = radio->TxFrame(first.data(), first.size(), RadioTxQueue::Vo, true, false);

    std::printf("[SoftAP] wake burst to %02x:%02x:%02x:%02x:%02x:%02x (pat=%02x:%02x:%02x:%02x:%02x:%02x type=0x%02x, %zu B -> %zu on air)%s\n",
                da[0], da[1], da[2], da[3], da[4], da[5],
                plain.size() >= 7 ? plain[1] : 0, plain.size() >= 7 ? plain[2] : 0,
                plain.size() >= 7 ? plain[3] : 0, plain.size() >= 7 ? plain[4] : 0,
                plain.size() >= 7 ? plain[5] : 0, plain.size() >= 7 ? plain[6] : 0,
                plain.size() >= 8 ? plain[7] : 0,
                len, first.size(), ok ? "" : ": not sent");

    // Dense bursts (~352 frames spaced ~400 us apart, repeated across <=1.8 s until the peer responds)
    // so the sleeping GamePad's isobit=1 receive window reliably catches the wake frame without
    // saturating airtime or overflowing the USB bulk-OUT FIFO.
    wakeTxStop_.store(false, std::memory_order_release);
    wakeTxThread_ = std::thread([this, radio, da, sa, k, plain = std::move(plain)] {
        host::SetThreadName("USB-WiFi-Wake");
        std::vector<uint8_t> frame;
        constexpr int kBurstFrames = 352;
        constexpr int kNumBursts = 8;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1800);
        int consecFail = 0;
        for (int burst = 0; burst < kNumBursts && !wakeTxStop_.load(std::memory_order_acquire) && running_.load(std::memory_order_acquire); burst++) {
            if (std::chrono::steady_clock::now() >= deadline) break;
            const int start = (burst == 0) ? 1 : 0;
            for (int i = start; i < kBurstFrames && !wakeTxStop_.load(std::memory_order_acquire) && running_.load(std::memory_order_acquire); i++) {
                if (std::chrono::steady_clock::now() >= deadline) break;
                std::this_thread::sleep_for(std::chrono::microseconds(400));
                if (!BuildWakeFrame(da.data(), sa.data(), k.data(), plain, i, frame)) break;
                if (radio->TxFrame(frame.data(), frame.size(), RadioTxQueue::Vo, true, false)) {
                    consecFail = 0;
                } else {
                    if (++consecFail >= 8) return;
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            }
            if (burst + 1 < kNumBursts) {
                for (int w = 0; w < 10 && !wakeTxStop_.load(std::memory_order_acquire) && running_.load(std::memory_order_acquire); w++) {
                    if (std::chrono::steady_clock::now() >= deadline) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            }
        }
    });
    return ok;
}

void SoftAp::ListenForWake(const uint8_t own[6], const uint8_t from[6], const uint8_t key[16]) {
    wakeListen_.store(false, std::memory_order_release);
    StopWakeTx();
    RadioDevice* radio = nullptr;
    uint8_t tuneCh = 0;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        std::memcpy(wakeKey_, key, 16);
        std::memcpy(wakeOwn_, own, 6);
        std::memcpy(wakeFrom_, from, 6);
        if (!cfg_.up && radio_ && radio_->IsOpen()) {
            radio = radio_;
            tuneCh = lastChannel_ ? lastChannel_ : 36;
        }
    }
    if (radio && tuneCh) radio->SetChannel(tuneCh, 20);
    wakeHeard_.store(false, std::memory_order_release);
    wakeListen_.store(true, std::memory_order_release);
    std::printf("[SoftAP] listening for a wake packet from %02x:%02x:%02x:%02x:%02x:%02x\n",
                from[0], from[1], from[2], from[3], from[4], from[5]);
}

void SoftAp::HandleRxFrame(const uint8_t* frame, size_t len, const RadioRxMeta& meta) {
    if (len < 24) return;
    const uint16_t fc = ReadLe16(frame);
    if (wakeListen_.load(std::memory_order_acquire) && !std::memcmp(frame + 10, wakeFrom_, 6)) {
        const bool data = ((fc >> 2) & 3u) == 2u, isProt = ((fc >> 14) & 1u) != 0;
        if (data && isProt && !std::memcmp(frame + 4, wakeOwn_, 6)) {
            const size_t hdrLen = (fc & 0x0080u) ? 26 : 24;
            uint64_t pn = 0;
            std::vector<uint8_t> plain;
            if (crypto::CcmpDecrypt(wakeKey_, frame, len, hdrLen, pn, plain)) {
                wakeListen_.store(false, std::memory_order_release);
                wakeHeard_.store(true, std::memory_order_release);
                std::printf("[SoftAP] the GamePad's wake packet\n");
            }
        }
    }
    const uint8_t type = uint8_t((fc >> 2) & 0x03u);
    const uint8_t sub  = uint8_t((fc >> 4) & 0x0Fu);
    const bool toDs    = ((fc >> 8) & 1u) != 0;
    const bool fromDs  = ((fc >> 9) & 1u) != 0;
    const bool prot    = ((fc >> 14) & 1u) != 0;

    const uint8_t* a1 = frame + 4;
    const uint8_t* a2 = frame + 10;
    const uint8_t* a3 = frame + 16;

    bool fireJoined = false;
    bool joinedWpa2 = false;
    uint8_t joinedMac[6] = {};
    bool fireLeft = false;
    uint8_t leftMac[6] = {};
    std::vector<uint8_t> ethOut;

    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!cfg_.up || cfg_.ssid.empty()) return;

        const bool forUs = (std::memcmp(a1, cfg_.bssid, 6) == 0);
        const bool isBcast = (std::memcmp(a1, kBcast, 6) == 0);

        if (!wakeTxStop_.load(std::memory_order_relaxed) && std::memcmp(a2, wakeTxTarget_, 6) == 0) {
            wakeTxStop_.store(true, std::memory_order_release);
        }

        if (type == 0) { // Management
            if (sub == 4 && (forUs || isBcast)) { // Probe Request
                // Check SSID IE (wildcard len 0 or matching our SSID).
                // While a secured GamePad is actively streaming, ignore wildcard ProbeReqs from unrelated neighbors
                // so they don't steal airtime or USB lock time.
                const bool streaming = (cfg_.wsec != 0 && !stations_.empty());
                bool match = false;
                size_t p = 24;
                while (p + 2 <= len) {
                    uint8_t id = frame[p], el = frame[p + 1];
                    if (p + 2 + el > len) break;
                    if (id == 0) {
                        const bool exact = (el == cfg_.ssid.size() && std::memcmp(frame + p + 2, cfg_.ssid.data(), el) == 0);
                        if (exact || (el == 0 && (!streaming || FindStationLocked(a2) != nullptr))) {
                            match = true;
                        }
                        break;
                    }
                    p += 2 + el;
                }
                if (match && radio_) {
                    auto resp = BuildBeaconOrProbeResp(true, a2, radio_->ReadTsfUs());
                    uint16_t seq = NextSeq();
                    resp[22] = uint8_t(seq & 0xFFu);
                    resp[23] = uint8_t((seq >> 8) & 0xFFu);
                    radio_->TxFrame(resp.data(), resp.size(), RadioTxQueue::Mgmt, false, false);
                }
            } else if (sub == 11 && forUs && len >= 30) { // Authentication
                const uint16_t alg = ReadLe16(frame + 24);
                const uint16_t seq = ReadLe16(frame + 26);
                std::printf("[SoftAP] AuthReq from %02x:%02x:%02x:%02x:%02x:%02x alg=%u seq=%u rssi=%d\n",
                            a2[0], a2[1], a2[2], a2[3], a2[4], a2[5], alg, seq, meta.rssi);
                if (alg == 0 && seq == 1) {
                    SendAuthRespLocked(a2, 0);
                } else {
                    SendAuthRespLocked(a2, 13); // Unsupported auth algorithm
                }
            } else if ((sub == 0 || sub == 2) && forUs && len >= 28) { // Assoc / Reassoc Request
                const bool reassoc = (sub == 2);
                Station* st = FindStationLocked(a2);
                if (st && st->hs == HandshakeState::Authorized) {
                    // Station re-associated (e.g. real GamePad rebooted into Wii display mode
                    // without an observed Disassoc): notify DRH of the prior link drop first so
                    // it resets its DHCP/HID/video state cleanly before the new WPA2 handshake.
                    std::memcpy(leftMac, st->mac, 6);
                    fireLeft = true;
                }
                if (!st && stations_.size() >= std::max<uint32_t>(1, cfg_.maxAssoc)) {
                    // Evict oldest if full (e.g. GamePad reconnecting cleanly)
                    if (!stations_.empty()) {
                        std::memcpy(leftMac, stations_.front().mac, 6);
                        fireLeft = true;
                        stations_.erase(stations_.begin());
                    }
                }
                if (!st) {
                    stations_.emplace_back();
                    st = &stations_.back();
                    std::memcpy(st->mac, a2, 6);
                    st->aid = uint16_t(stations_.size());
                }
                st->rssi = meta.rssi;
                st->lastSeen = std::chrono::steady_clock::now();
                st->txPn = 1;
                std::memset(st->txSeq, 0, sizeof(st->txSeq));
                std::memset(st->rxPn, 0, sizeof(st->rxPn));
                std::memset(st->hasRxPn, 0, sizeof(st->hasRxPn));
                st->retries = 0;

                SendAssocRespLocked(a2, reassoc, st->aid, 0);

                if (cfg_.wsec == 0) {
                    // Open mode (WPS pairing): DRH firmware runs WPS natively over plain EAPOL 0x888E!
                    st->hs = HandshakeState::Authorized;
                    fireJoined = true;
                    joinedWpa2 = false;
                    std::memcpy(joinedMac, st->mac, 6);
                    std::printf("[SoftAP] Station %02x:%02x:%02x:%02x:%02x:%02x associated (Open/WPS)\n",
                                st->mac[0], st->mac[1], st->mac[2], st->mac[3], st->mac[4], st->mac[5]);
                } else {
                    // Secured mode: start Nintendo WPA2-PSK 4-way handshake!
                    st->hs = HandshakeState::WaitM2;
                    st->replayCounter = 1;
                    RAND_bytes(st->anonce, 32);
                    SendEapolM1Locked(*st);
                    std::printf("[SoftAP] Station %02x:%02x:%02x:%02x:%02x:%02x associated -> starting Nintendo WPA2 handshake\n",
                                st->mac[0], st->mac[1], st->mac[2], st->mac[3], st->mac[4], st->mac[5]);
                }
            } else if ((sub == 10 || sub == 12) && forUs) { // Disassoc / Deauth
                const uint16_t reason = (len >= 26) ? ReadLe16(frame + 24) : 0;
                std::printf("[SoftAP] %s from %02x:%02x:%02x:%02x:%02x:%02x reason=%u\n",
                            sub == 10 ? "Disassoc" : "Deauth",
                            a2[0], a2[1], a2[2], a2[3], a2[4], a2[5], reason);
                for (auto it = stations_.begin(); it != stations_.end(); ++it) {
                    if (std::memcmp(it->mac, a2, 6) == 0) {
                        std::memcpy(leftMac, it->mac, 6);
                        fireLeft = true;
                        stations_.erase(it);
                        break;
                    }
                }
            } else if (sub == 13 && forUs && len >= 33) { // Action
                const uint8_t cat = frame[24];
                const uint8_t act = frame[25];
                if (cat == 3 && act == 0) { // Block Ack ADDBA Request
                    const uint8_t token = frame[26];
                    const uint16_t paramSet = ReadLe16(frame + 27);
                    const uint8_t tid = uint8_t((paramSet >> 2) & 0x0Fu);
                    SendAddbaRespLocked(a2, token, tid, paramSet);
                }
            }
        } else if (type == 2 && toDs && !fromDs && forUs) { // Data (STA -> AP)
            Station* st = FindStationLocked(a2);
            if (!st) return;
            st->rssi = meta.rssi;
            st->lastSeen = std::chrono::steady_clock::now();

            // Null (4) / QoS-Null (12): keepalive / power-save poll, nothing to forward
            if (sub == 4 || sub == 12) return;
            if (sub != 0 && sub != 8) return; // Only Data (0) and QoS Data (8)

            const bool hasHtc = (sub == 8) && ((fc & 0x8000u) != 0);
            const size_t hdrLen = (sub == 8) ? (hasHtc ? 30u : 26u) : 24u;
            if (len < hdrLen) return;
            const uint8_t rxTid = (sub == 8) ? uint8_t(frame[24] & 0x0Fu) : 16u;

            const uint8_t* payload = frame + hdrLen;
            size_t payloadLen = len - hdrLen;
            std::vector<uint8_t> decrypted;

            if (prot) {
                if (st->hs != HandshakeState::Authorized || cfg_.wsec == 0) return;
                uint64_t pn = 0;
                if (!crypto::CcmpDecrypt(st->ptk + 32, frame, len, hdrLen, pn, decrypted)) {
                    static std::atomic<int> decFailLogs{0};
                    if (decFailLogs.fetch_add(1) < 12) {
                        std::printf("[SoftAP] CCMP decrypt FAIL fc=0x%04x sub=%u tid=%u len=%zu hdr=%zu ccmp=%02x %02x %02x %02x\n",
                                    fc, sub, rxTid, len, hdrLen,
                                    len > hdrLen + 3 ? frame[hdrLen] : 0,
                                    len > hdrLen + 3 ? frame[hdrLen + 1] : 0,
                                    len > hdrLen + 3 ? frame[hdrLen + 2] : 0,
                                    len > hdrLen + 3 ? frame[hdrLen + 3] : 0);
                    }
                    return;
                }
                if (st->hasRxPn[rxTid] && pn <= st->rxPn[rxTid]) return; // Per-TID replay protection
                st->rxPn[rxTid] = pn;
                st->hasRxPn[rxTid] = true;
                payload = decrypted.data();
                payloadLen = decrypted.size();
            }

            // Strip LLC/SNAP (AA AA 03 00 00 00 <ethertype>)
            if (payloadLen < 8 || std::memcmp(payload, kLlcSnap, 6) != 0) return;
            const uint16_t ethType = ReadBe16(payload + 6);
            const uint8_t* body = payload + 8;
            const size_t bodyLen = payloadLen - 8;

            if (ethType == 0x888Eu && cfg_.wsec != 0 && !prot) {
                HandleEapolKeyLocked(*st, body, bodyLen, fireJoined, joinedMac);
                joinedWpa2 = true;
            } else if (st->hs == HandshakeState::Authorized && (cfg_.wsec == 0 || prot)) {
                // Reconstruct Ethernet frame: DA(A3) | SA(A2) | EtherType(2) | body
                ethOut.resize(14 + bodyLen);
                std::memcpy(ethOut.data(), a3, 6);
                std::memcpy(ethOut.data() + 6, a2, 6);
                ethOut[12] = payload[6];
                ethOut[13] = payload[7];
                if (bodyLen) std::memcpy(ethOut.data() + 14, body, bodyLen);
            }
        }
    }

    if (fireLeft && cb_.onStationLeft) cb_.onStationLeft(leftMac);
    if (fireJoined && cb_.onStationJoined) cb_.onStationJoined(joinedMac, joinedWpa2);
    if (!ethOut.empty() && cb_.onEthernetRx) cb_.onEthernetRx(ethOut.data(), ethOut.size());
}

bool SoftAp::SendEthernet(const uint8_t* ethFrame, size_t len) {
    if (!ethFrame || len < 14) return false;
    const uint8_t* dst = ethFrame;
    const uint8_t* src = ethFrame + 6;
    const uint16_t ethType = ReadBe16(ethFrame + 12);
    const uint8_t* body = ethFrame + 14;
    const size_t bodyLen = len - 14;
    const bool isBmc = (dst[0] & 0x01u) != 0;

    // Send all GamePad unicast traffic on a single strict-FIFO WMM queue (TID 6 / AC_VO) so high-priority
    // audio packets can NEVER preempt video packets and invert CCMP PN order across WMM hardware queues.
    const uint8_t tid = 6;
    const RadioTxQueue q = RadioTxQueue::Vo;
    bool highRate = false;
    uint16_t udpDport = 0;
    if (ethType == 0x0800u && bodyLen >= 28 && body[9] == 17) {
        udpDport = ReadBe16(body + 22);
        if (udpDport == 50120) highRate = true;
    }
    if (!isBmc && ethType != 0x888Eu && ethType != 0x0806u && bodyLen > 512) highRate = true;

    // Build LLC/SNAP + payload once
    std::vector<uint8_t> plain(8 + bodyLen);
    std::memcpy(plain.data(), kLlcSnap, 6);
    plain[6] = ethFrame[12];
    plain[7] = ethFrame[13];
    if (bodyLen) std::memcpy(plain.data() + 8, body, bodyLen);

    struct PendingTx {
        std::vector<uint8_t> frame;
        bool noAck = false;
        bool hiRate = false;
    };
    std::vector<PendingTx> batch;

    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!radio_ || !cfg_.up) return false;

        auto buildUnicast = [&](Station& st, bool hi) -> bool {
            uint8_t hdr[26] = {};
            hdr[0] = 0x88u; // QoS Data
            hdr[1] = 0x02u; // FromDS = 1
            std::memcpy(hdr + 4, st.mac, 6);       // A1 = STA (RA/DA)
            std::memcpy(hdr + 10, cfg_.bssid, 6);  // A2 = BSSID
            std::memcpy(hdr + 16, src, 6);         // A3 = SA
            const uint16_t seq = NextTidSeq(st, tid);
            hdr[22] = uint8_t(seq & 0xFFu);
            hdr[23] = uint8_t((seq >> 8) & 0xFFu);
            hdr[24] = tid;

            PendingTx pt;
            pt.noAck = false;
            pt.hiRate = hi;
            if (cfg_.wsec != 0) {
                const uint64_t pn = st.txPn++;
                if (!crypto::CcmpEncrypt(st.ptk + 32, 0u, pn, hdr, sizeof(hdr), plain.data(), plain.size(), pt.frame)) {
                    return false;
                }
            } else {
                pt.frame.resize(sizeof(hdr) + plain.size());
                std::memcpy(pt.frame.data(), hdr, sizeof(hdr));
                std::memcpy(pt.frame.data() + sizeof(hdr), plain.data(), plain.size());
            }
            batch.push_back(std::move(pt));
            return true;
        };

        if (!isBmc) {
            Station* targetSt = FindStationLocked(dst);
            if (!targetSt || targetSt->hs != HandshakeState::Authorized) return false;
            if (!buildUnicast(*targetSt, highRate)) return false;
        } else if (cfg_.wsec != 0) {
            // IEEE 802.11aa Directed Multicast Service (DMS): deliver L2 broadcasts (DHCP Offer/ACK, ARP)
            // directly to each authorized station using its pairwise PTK + 802.11 ACK for rock-solid reliability.
            for (auto& s : stations_) {
                if (s.hs != HandshakeState::Authorized) continue;
                buildUnicast(s, false);
            }
            if (batch.empty()) return false;
        } else {
            bool anyAuth = false;
            for (const auto& s : stations_) if (s.hs == HandshakeState::Authorized) { anyAuth = true; break; }
            if (!anyAuth) return false;
            uint8_t hdr[24] = {};
            hdr[0] = 0x08u; // Non-QoS Data for open broadcast
            hdr[1] = 0x02u;
            std::memcpy(hdr + 4, dst, 6);
            std::memcpy(hdr + 10, cfg_.bssid, 6);
            std::memcpy(hdr + 16, src, 6);
            const uint16_t seq = NextSeq();
            hdr[22] = uint8_t(seq & 0xFFu);
            hdr[23] = uint8_t((seq >> 8) & 0xFFu);
            PendingTx pt;
            pt.noAck = true;
            pt.hiRate = false;
            pt.frame.resize(sizeof(hdr) + plain.size());
            std::memcpy(pt.frame.data(), hdr, sizeof(hdr));
            std::memcpy(pt.frame.data() + sizeof(hdr), plain.data(), plain.size());
            batch.push_back(std::move(pt));
        }
    }

    bool allOk = true;
    for (const auto& pt : batch) {
        if (!radio_->TxFrame(pt.frame.data(), pt.frame.size(), q, pt.noAck, pt.hiRate)) {
            allOk = false;
        }
    }
    return allOk;
}

void SoftAp::BeaconLoop() {
    host::SetThreadName("USB-WiFi-Bcn");
    host::SetThreadInteractive();
    auto nextBeacon = std::chrono::steady_clock::now();
    while (running_.load(std::memory_order_acquire)) {
        const auto now = std::chrono::steady_clock::now();
        std::vector<std::array<uint8_t, 6>> timedOut;
        std::vector<uint8_t> beaconToSend;
        RadioDevice* radioSnap = nullptr;
        bool activeAp = false;

        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (radio_ && radio_->IsOpen() && cfg_.up && !cfg_.ssid.empty()) {
                activeAp = true;
                // 1. Software beacon fallback only when the radio does not offload hardware TBTT/TSF beacons
                if (!hwBeaconActive_ && now >= nextBeacon) {
                    beaconToSend = BuildBeaconOrProbeResp(false, kBcast, 0);
                    const uint16_t seq = NextSeq();
                    beaconToSend[22] = uint8_t(seq & 0xFFu);
                    beaconToSend[23] = uint8_t((seq >> 8) & 0xFFu);
                    radioSnap = radio_;
                    nextBeacon += std::chrono::microseconds(102400);
                    if (nextBeacon < now) nextBeacon = now + std::chrono::microseconds(102400);
                }

                // 2. Retry pending WPA2 4-way handshake frames & expire dead stations
                for (auto it = stations_.begin(); it != stations_.end();) {
                    if (it->hs == HandshakeState::WaitM2 || it->hs == HandshakeState::WaitM4) {
                        if (now - it->lastRetry >= std::chrono::milliseconds(200)) {
                            if (it->retries++ >= 6) {
                                SendDeauthLocked(it->mac, 15); // 4-way handshake timeout
                                it = stations_.erase(it);
                                continue;
                            }
                            if (it->hs == HandshakeState::WaitM2) SendEapolM1Locked(*it);
                            else SendEapolM3Locked(*it);
                        }
                    } else if (now - it->lastSeen >= std::chrono::seconds(20)) {
                        std::array<uint8_t, 6> m{};
                        std::memcpy(m.data(), it->mac, 6);
                        timedOut.push_back(m);
                        it = stations_.erase(it);
                        continue;
                    }
                    ++it;
                }
            } else {
                nextBeacon = now + std::chrono::milliseconds(50);
            }
        }

        if (!beaconToSend.empty() && radioSnap && beaconToSend.size() >= 32) {
            const uint64_t tsf = radioSnap->ReadTsfUs();
            for (int i = 0; i < 8; i++) beaconToSend[24 + i] = uint8_t((tsf >> (8 * i)) & 0xFFu);
            radioSnap->TxFrame(beaconToSend.data(), beaconToSend.size(), RadioTxQueue::Beacon, true, false);
        }

        for (const auto& m : timedOut) {
            if (cb_.onStationLeft) cb_.onStationLeft(m.data());
        }

        if (activeAp) {
            const auto wakeup = std::min(nextBeacon, std::chrono::steady_clock::now() + std::chrono::milliseconds(50));
            std::this_thread::sleep_until(wakeup);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
}

} // namespace host::radio
