#pragma once
// IEEE 802.11n 5 GHz SoftAP + Nintendo WPA2-PSK (AES-128-CCMP) + WPS passthrough
// Runs in userspace on top of any host::radio::RadioDevice.
#include "host/radio/radio_device.h"
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace host::radio {

namespace crypto {

// Nintendo Wii U RSN IE (22 bytes, OUI A4:C0:E1, CCMP group/pairwise, PSK AKM)
extern const uint8_t kNintendoRsnIe[22];
extern const uint8_t kNintendoOui[3]; // A4:C0:E1

// Convert DRH WLC_SET_WSEC_PMK key (64-hex PMK, 32-byte raw PMK, or ASCII passphrase) into 32-byte PMK.
bool ParsePmk(const std::string& key, const std::string& ssid, uint8_t outPmk[32]);

// Derive 48-byte PTK (16B KCK | 16B KEK | 16B TK) using IEEE 802.11i PRF-384
// followed by Nintendo's 3-byte left rotation (verified from Wii U GamePad Wi-Fi firmware).
void DeriveNintendoPtk(const uint8_t pmk[32],
                       const uint8_t aa[6], const uint8_t spa[6],
                       const uint8_t anonce[32], const uint8_t snonce[32],
                       uint8_t outPtk[48]);

// Standard IEEE 802.11i EAPOL-Key HMAC-SHA1-128 MIC (over EAPOL frame with MIC bytes 81..96 zeroed).
bool ComputeEapolMic(const uint8_t kck[16], const uint8_t* eapol, size_t len, uint8_t outMic[16]);

// RFC 3394 AES-128 Key Wrap / Unwrap (used for M3 Key Data encryption with KEK).
bool AesKeyWrap(const uint8_t kek[16], const uint8_t* plain, size_t plainLen, std::vector<uint8_t>& outWrapped);
bool AesKeyUnwrap(const uint8_t kek[16], const uint8_t* wrapped, size_t wrappedLen, std::vector<uint8_t>& outPlain);

// IEEE 802.11i AES-128-CCMP encryption/decryption (8-byte CCMP header + 8-byte MIC).
// dot11Hdr must be the 24-byte (non-QoS) or 26-byte (QoS) 802.11 header; Protected bit is forced on in outFrame.
bool CcmpEncrypt(const uint8_t key[16], uint8_t keyId, uint64_t pn,
                 const uint8_t* dot11Hdr, size_t hdrLen,
                 const uint8_t* plain, size_t plainLen,
                 std::vector<uint8_t>& outFrame);

bool CcmpDecrypt(const uint8_t key[16],
                 const uint8_t* dot11Frame, size_t frameLen, size_t hdrLen,
                 uint64_t& outPn, std::vector<uint8_t>& outPlain);

} // namespace crypto

struct VendorIe {
    uint32_t pktFlags = 0;       // bit0=Beacon, bit1=ProbeResp, bit2=AssocResp (0 = Beacon|ProbeResp)
    std::vector<uint8_t> payload; // bytes after (0xDD, length)
};

struct SoftApConfig {
    bool up = false;
    uint8_t bssid[6] = {};
    std::string ssid;
    uint8_t channel = 36;        // 5 GHz primary channel (default 36 = 5180 MHz)
    uint8_t bwMhz = 20;          // 20 or 40 MHz
    uint32_t wsec = 0;           // 0 = Open (WPS pairing), non-zero = Nintendo WPA2-PSK CCMP
    uint32_t wpaAuth = 0;
    std::string key;             // 64-hex PMK or passphrase
    std::vector<VendorIe> vendorIes;
    uint32_t maxAssoc = 1;
};

struct SoftApCallbacks {
    std::function<void(const uint8_t staMac[6], bool wpa2Ready)> onStationJoined;
    std::function<void(const uint8_t staMac[6])> onStationLeft;
    std::function<void(const uint8_t* ethFrame, size_t len)> onEthernetRx;
};

class SoftAp {
public:
    SoftAp();
    ~SoftAp();

    SoftAp(const SoftAp&) = delete;
    SoftAp& operator=(const SoftAp&) = delete;

    // Attach to an open RadioDevice and start the SoftAP beacon/handshake loop.
    bool Start(RadioDevice* radio, SoftApCallbacks callbacks);
    void Stop();

    // Apply updated AP configuration from DRH (thread-safe).
    void Configure(const SoftApConfig& cfg);

    // Transmit an Ethernet frame from DRH (DA[6] SA[6] EtherType[2] payload) to associated station(s).
    bool SendEthernet(const uint8_t* ethFrame, size_t len);

    // Feed a raw 802.11 RX frame directly (used by RadioDevice RX callback and by unit tests).
    void HandleRxFrame(const uint8_t* frame, size_t len, const RadioRxMeta& meta);

    // Query current RSSI of a connected station (returns -40 if unknown).
    int8_t GetStationRssi(const uint8_t staMac[6]) const;

    // Wake-on-wireless (Broadcom 4319/43237 wowl_pkt): SendWakePacket transmits a dense burst of
    // CCMP-encrypted QoS Data frames (FC=0x4188/0x4988, TID=7, PN=1) to wake a sleeping peer.
    // ListenForWake watches for the paired GamePad's wake frame while the console is off (AP down).
    bool SendWakePacket(const uint8_t* ethFrame, size_t len, const uint8_t key[16]);
    void ListenForWake(const uint8_t own[6], const uint8_t from[6], const uint8_t key[16]);
    void StopWakeListen() { wakeListen_.store(false, std::memory_order_release); }
    bool TakeWakeHeard() { return wakeHeard_.exchange(false, std::memory_order_acq_rel); }

    // Build a Beacon or Probe Response frame for the current config (exposed for unit tests).
    std::vector<uint8_t> BuildBeaconOrProbeResp(bool isProbeResp, const uint8_t dst[6], uint64_t tsfUs) const;

private:
    enum class HandshakeState { None, WaitM2, WaitM4, Authorized };

    struct Station {
        uint8_t mac[6] = {};
        uint16_t aid = 1;
        HandshakeState hs = HandshakeState::None;
        uint8_t anonce[32] = {};
        uint8_t snonce[32] = {};
        uint8_t ptk[48] = {}; // KCK[0..15], KEK[16..31], TK[32..47]
        uint64_t replayCounter = 1;
        uint64_t txPn = 1;
        uint16_t txSeq[16] = {}; // Per-TID IEEE 802.11e QoS sequence counters (0..4095)
        uint64_t rxPn[17] = {}; // Per-TID (0..15 QoS + 16 non-QoS) IEEE 802.11i replay counters
        bool hasRxPn[17] = {};
        int retries = 0;
        int8_t rssi = -45;
        std::chrono::steady_clock::time_point lastRetry;
        std::chrono::steady_clock::time_point lastSeen;
    };

    void BeaconLoop();
    void StopWakeTx();
    static bool BuildWakeFrame(const uint8_t da[6], const uint8_t sa[6], const uint8_t key[16],
                               const std::vector<uint8_t>& plain, int frameIndex,
                               std::vector<uint8_t>& outFrame);
    uint16_t NextSeq();
    static uint16_t NextTidSeq(Station& st, uint8_t tid);
    Station* FindStationLocked(const uint8_t mac[6]);
    void SendAuthRespLocked(const uint8_t dst[6], uint16_t status);
    void SendAssocRespLocked(const uint8_t dst[6], bool reassoc, uint16_t aid, uint16_t status);
    void SendDeauthLocked(const uint8_t dst[6], uint16_t reason);
    void SendAddbaRespLocked(const uint8_t dst[6], uint8_t dialogToken, uint8_t tid, uint16_t paramSet);
    void SendEapolM1Locked(Station& st);
    void SendEapolM3Locked(Station& st);
    bool SendEapolFrameLocked(const uint8_t dst[6], const uint8_t* eapol, size_t len);
    void HandleEapolKeyLocked(Station& st, const uint8_t* eapol, size_t len,
                              bool& fireJoined, uint8_t joinedMac[6]);

    RadioDevice* radio_ = nullptr;
    SoftApCallbacks cb_;

    mutable std::mutex mutex_;
    SoftApConfig cfg_;
    uint8_t pmk_[32] = {};
    bool hasPmk_ = false;
    uint8_t gtk_[16] = {};
    uint64_t groupTxPn_ = 1;
    std::vector<Station> stations_;
    uint16_t seqCounter_ = 0;
    bool hwBeaconActive_ = false;

    std::atomic<bool> running_{false};
    std::thread beaconThread_;

    std::atomic<bool> wakeListen_{false}, wakeHeard_{false};
    uint8_t wakeOwn_[6] = {}, wakeFrom_[6] = {}, wakeKey_[16] = {};
    uint8_t lastChannel_ = 0;

    std::atomic<bool> wakeTxStop_{false};
    uint8_t wakeTxTarget_[6] = {};
    std::thread wakeTxThread_;
};

} // namespace host::radio
