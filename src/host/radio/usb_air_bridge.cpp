#include "host/radio/usb_air_bridge.h"
#include "host/platform.h"
#include "host/radio/rtw8822bu.h"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <pthread.h>

namespace host::radio {

UsbAirBridge& UsbAirBridge::Instance() {
    static UsbAirBridge inst;
    return inst;
}

void UsbAirBridge::RegisterAllDrivers() {
    static std::once_flag once;
    std::call_once(once, [] {
        RegisterRtw8822buDriver();
        // Additional USB Wi-Fi chipset drivers (e.g. RTL8812AU, MT7612U, AR9271) can register here.
    });
}

std::string UsbAirBridge::DefaultFirmwareDir() {
    namespace fs = std::filesystem;
    std::error_code ec;

    // 1. Resolve packaged firmware relative to the executable, independent of the launch directory.
    if (const std::string exePath = host::ExecutablePath(); !exePath.empty()) {
        fs::path p = fs::weakly_canonical(fs::path(exePath), ec);
        if (!ec) {
            const auto packaged = p.parent_path() / "firmware";
            if (fs::is_regular_file(packaged / "rtw8822b_fw.bin", ec)) return packaged.string();

            fs::path bundleFw = p.parent_path().parent_path() / "Resources" / "firmware";
            if (fs::exists(bundleFw / "rtw8822b_fw.bin", ec)) return bundleFw.string();
            fs::path devFw = p.parent_path().parent_path() / "resources" / "firmware";
            if (fs::exists(devFw / "rtw8822b_fw.bin", ec)) return devFw.string();
        }
    }

    // 2. Current working directory fallback (dev / CLI tests)
    for (const char* rel : { "resources/firmware", "../resources/firmware", "Virtual-Wii-U/resources/firmware" }) {
        fs::path p(rel);
        if (fs::exists(p / "rtw8822b_fw.bin", ec)) return fs::weakly_canonical(p, ec).string();
    }
    return "resources/firmware";
}

std::vector<RadioAdapterInfo> UsbAirBridge::ListAdapters() {
    RegisterAllDrivers();
    return ProbeConnectedRadios();
}

void UsbAirBridge::DecodeChanspec(uint32_t chanspec, uint8_t& outChannel, uint8_t& outBwMhz) {
    outChannel = 36;
    outBwMhz = 20;
    if (chanspec == 0) return;

    const uint8_t ch = uint8_t(chanspec & 0xFFu);
    const uint16_t bwBits = uint16_t(chanspec & 0x0C00u);
    const uint16_t sbBits = uint16_t(chanspec & 0x0300u);

    uint8_t primary = ch;
    if (bwBits == 0x0C00u) { // Broadcom WL_CHANSPEC_BW_40
        if (sbBits == 0x0100u && ch >= 38) primary = uint8_t(ch - 2);
        else if (sbBits == 0x0200u && ch >= 36) primary = uint8_t(ch + 2);
    }

    // Validate 5 GHz Wii U channel range (36..177); fall back to non-DFS Ch 36 if 2.4 GHz or invalid
    if (primary >= 36 && primary <= 177) {
        outChannel = primary;
        outBwMhz = 20;
    }
}

bool UsbAirBridge::Start(uint32_t locationId, std::string& error, const std::string& firmwareDir) {
    Stop();
    RegisterAllDrivers();

    const std::string fwDir = firmwareDir.empty() ? DefaultFirmwareDir() : firmwareDir;
    std::unique_ptr<RadioDevice> dev;
    if (locationId != 0) {
        auto list = ProbeConnectedRadios();
        for (const auto& info : list) {
            if (info.locationId == locationId) {
                dev = OpenRadio(info, fwDir, error);
                break;
            }
        }
        if (!dev && error.empty()) {
            // Fallback to first available adapter if saved USB port location changed
            dev = OpenFirstRadio(fwDir, error);
        }
    } else {
        dev = OpenFirstRadio(fwDir, error);
    }

    if (!dev) {
        std::fprintf(stderr, "[USB-WIFI] Failed to open USB Wi-Fi adapter: %s\n", error.c_str());
        return false;
    }

    auto ap = std::make_unique<SoftAp>();
    SoftApCallbacks cbs;
    cbs.onStationJoined = [this](const uint8_t staMac[6], bool wpa2Ready) {
        UsbAirEvent ev;
        ev.type = UsbAirEvent::Type::StationJoined;
        std::memcpy(ev.mac, staMac, 6);
        ev.wpa2Ready = wpa2Ready;
        std::lock_guard<std::mutex> lk(rxMutex_);
        rxQueue_.push_back(std::move(ev));
    };
    cbs.onStationLeft = [this](const uint8_t staMac[6]) {
        UsbAirEvent ev;
        ev.type = UsbAirEvent::Type::StationLeft;
        std::memcpy(ev.mac, staMac, 6);
        std::lock_guard<std::mutex> lk(rxMutex_);
        rxQueue_.push_back(std::move(ev));
    };
    cbs.onEthernetRx = [this](const uint8_t* ethFrame, size_t len) {
        UsbAirEvent ev;
        ev.type = UsbAirEvent::Type::EthernetRx;
        ev.ethFrame.assign(ethFrame, ethFrame + len);
        std::lock_guard<std::mutex> lk(rxMutex_);
        if (rxQueue_.size() < 512) rxQueue_.push_back(std::move(ev));
    };

    if (!ap->Start(dev.get(), std::move(cbs))) {
        error = "Failed to start 5 GHz SoftAP on USB Wi-Fi adapter";
        dev->Close();
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        adapterName_ = dev->Info().displayName;
        radio_ = std::move(dev);
        softAp_ = std::move(ap);
        hasLastCfg_ = false;
    }
    {
        std::lock_guard<std::mutex> lk(rxMutex_);
        rxQueue_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(txMutex_);
        txQueue_.clear();
        txStop_ = false;
        txQueueDrops_ = 0;
    }
    SoftAp* apRaw = softAp_.get();
    tsfCalibrated_.store(false, std::memory_order_release);
    tsfOffsetUs_.store(0, std::memory_order_release);
    lastEstTsfUs_.store(0, std::memory_order_release);
    guestTsfAnchored_.store(false, std::memory_order_release);
    guestTsfOffsetUs_.store(0, std::memory_order_release);
    // Stop joins both workers before closing the radio. A TSF sample takes three
    // USB requests (~9 ms on a VM), so never hold stateMutex_ or block TX for it.
    CalibrateTsf();
    active_.store(true, std::memory_order_release);
    clockThread_ = std::thread([this] {
        host::SetThreadName("USB-WiFi-Clock");
        std::unique_lock<std::mutex> lk(txMutex_);
        while (!clockCv_.wait_for(lk, std::chrono::milliseconds(100), [this] { return txStop_; })) {
            lk.unlock();
            CalibrateTsf();
            lk.lock();
        }
    });
    txThread_ = std::thread([this, apRaw] {
        host::SetThreadName("USB-WiFi-TX");
        host::SetThreadInteractive();
        for (;;) {
            std::vector<uint8_t> pkt;
            {
                std::unique_lock<std::mutex> lk(txMutex_);
                txCv_.wait(lk, [this] { return txStop_ || !txHiQueue_.empty() || !txQueue_.empty(); });
                if (txStop_) break;
                if (!txHiQueue_.empty()) {
                    pkt = std::move(txHiQueue_.front());
                    txHiQueue_.pop_front();
                } else if (!txQueue_.empty()) {
                    pkt = std::move(txQueue_.front());
                    txQueue_.pop_front();
                }
            }
            if (!pkt.empty()) {
                apRaw->SendEthernet(pkt.data(), pkt.size());
            }
        }
    });
    std::printf("[USB-WIFI] Started 5 GHz SoftAP on %s (fw=%s)\n", adapterName_.c_str(), fwDir.c_str());
    return true;
}

void UsbAirBridge::Stop() {
    active_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(txMutex_);
        txStop_ = true;
    }
    txCv_.notify_all();
    clockCv_.notify_all();
    if (clockThread_.joinable()) clockThread_.join();
    if (txThread_.joinable()) txThread_.join();
    {
        std::lock_guard<std::mutex> lk(txMutex_);
        txHiQueue_.clear();
        txQueue_.clear();
    }
    std::unique_ptr<SoftAp> ap;
    std::unique_ptr<RadioDevice> dev;
    {
        std::lock_guard<std::mutex> lk(stateMutex_);
        ap = std::move(softAp_);
        dev = std::move(radio_);
        adapterName_.clear();
        hasLastCfg_ = false;
    }
    if (ap) ap->Stop();
    if (dev) dev->Close();
    {
        std::lock_guard<std::mutex> lk(rxMutex_);
        rxQueue_.clear();
    }
}

std::string UsbAirBridge::ActiveAdapterName() const {
    std::lock_guard<std::mutex> lk(stateMutex_);
    return adapterName_;
}

void UsbAirBridge::SyncApState(bool up, bool apMode, const uint8_t bssid[6],
                               const std::string& ssid, uint32_t wsec, uint32_t wpaAuth,
                               const std::string& key, uint32_t chanspec, uint32_t maxAssoc,
                               const std::vector<std::vector<uint8_t>>& vndrIes) {
    if (!Active()) return;
    const bool effUp = up && apMode && !ssid.empty();

    std::lock_guard<std::mutex> lk(stateMutex_);
    if (!softAp_) return;

    if (hasLastCfg_ &&
        lastUp_ == effUp &&
        std::memcmp(lastBssid_, bssid, 6) == 0 &&
        lastSsid_ == ssid &&
        lastWsec_ == wsec &&
        lastWpaAuth_ == wpaAuth &&
        lastKey_ == key &&
        lastChanspec_ == chanspec &&
        lastMaxAssoc_ == maxAssoc &&
        lastVndrIes_ == vndrIes) {
        return;
    }

    hasLastCfg_ = true;
    lastUp_ = effUp;
    std::memcpy(lastBssid_, bssid, 6);
    lastSsid_ = ssid;
    lastWsec_ = wsec;
    lastWpaAuth_ = wpaAuth;
    lastKey_ = key;
    lastChanspec_ = chanspec;
    lastMaxAssoc_ = maxAssoc;
    lastVndrIes_ = vndrIes;

    SoftApConfig cfg;
    cfg.up = effUp;
    std::memcpy(cfg.bssid, bssid, 6);
    cfg.ssid = ssid;
    DecodeChanspec(chanspec, cfg.channel, cfg.bwMhz);
    cfg.wsec = wsec;
    cfg.wpaAuth = wpaAuth;
    cfg.key = key;
    cfg.maxAssoc = maxAssoc ? maxAssoc : 1u;

    for (const auto& e : vndrIes) {
        if (e.size() <= 6) continue;
        VendorIe vie;
        std::memcpy(&vie.pktFlags, e.data(), 4);
        const size_t elen = std::min<size_t>(e[5], e.size() - 6);
        vie.payload.assign(e.begin() + 6, e.begin() + long(6 + elen));
        cfg.vendorIes.push_back(std::move(vie));
    }

    softAp_->Configure(cfg);
}

bool UsbAirBridge::SendEthernet(const uint8_t* ethFrame, size_t len) {
    if (!Active() || !ethFrame || len < 14) return false;
    // Prioritize GamePad audio (UDP 50121) and control ahead of queued video bursts BEFORE CCMP PN assignment
    // so big 3D video scene changes never delay audio packets or cause audio choppiness.
    const bool isVideo = (len >= 42 && ethFrame[12] == 0x08 && ethFrame[13] == 0x00 &&
                          ethFrame[23] == 17 && ((uint16_t(ethFrame[36]) << 8) | ethFrame[37]) == 50120);
    {
        std::lock_guard<std::mutex> lk(txMutex_);
        if (txStop_) return false;
        if (txHiQueue_.size() + txQueue_.size() >= 256) {
            txQueueDrops_++;
            return false;
        }
        if (isVideo) {
            txQueue_.emplace_back(ethFrame, ethFrame + len);
        } else {
            txHiQueue_.emplace_back(ethFrame, ethFrame + len);
        }
    }
    txCv_.notify_one();
    return true;
}

bool UsbAirBridge::PollEvent(UsbAirEvent& out) {
    std::lock_guard<std::mutex> lk(rxMutex_);
    if (rxQueue_.empty()) return false;
    out = std::move(rxQueue_.front());
    rxQueue_.pop_front();
    return true;
}

void UsbAirBridge::CalibrateTsf() {
    using namespace std::chrono;
    const auto start = steady_clock::now();
    const uint64_t hwTsf = radio_->ReadTsfUs();
    const auto end = steady_clock::now();
    if (hwTsf == 0 || end - start >= milliseconds(15)) return;
    // The RTL8822BU hardware TSF counter is frozen while SoftAP is DOWN (e.g. during cold boot
    // or fresh console setup before DRH brings the 5 GHz link up). Never calibrate against a
    // stationary TSF, or EstimatedTsfUs() clamps flat and stalls the scheduler at 1% speed.
    if (lastHwTsfUs_ == 0 || hwTsf <= lastHwTsfUs_) {
        lastHwTsfUs_ = hwTsf;
        tsfCalibrated_.store(false, std::memory_order_release);
        lastEstTsfUs_.store(0, std::memory_order_relaxed);
        return;
    }
    lastHwTsfUs_ = hwTsf;
    // RTL8822BU reads high/low/high. The low word is sampled near the
    // midpoint, several milliseconds before the final response on USB passthrough.
    const auto midpoint = start + (end - start) / 2;
    const int64_t sampleOff = int64_t(hwTsf) - duration_cast<microseconds>(midpoint.time_since_epoch()).count();
    if (!tsfCalibrated_.load(std::memory_order_acquire)) {
        tsfOffsetUs_.store(sampleOff, std::memory_order_release);
        lastEstTsfUs_.store(hwTsf, std::memory_order_relaxed);
        tsfCalibrated_.store(true, std::memory_order_release);
    } else {
        const int64_t curOff = tsfOffsetUs_.load(std::memory_order_relaxed);
        const int64_t diff = sampleOff - curOff;
        // Smooth out ~100-300 us USB control-read jitter; snap immediately only if > 5 ms off
        const int64_t nextOff = (diff > 5000 || diff < -5000) ? sampleOff : (curOff + diff / 8);
        tsfOffsetUs_.store(nextOff, std::memory_order_release);
    }
}

uint64_t UsbAirBridge::EstimatedTsfUs() {
    if (!Active()) return 0;
    if (!tsfCalibrated_.load(std::memory_order_acquire)) return 0;
    const int64_t nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const int64_t raw = nowUs + tsfOffsetUs_.load(std::memory_order_acquire);
    uint64_t est = raw > 0 ? uint64_t(raw) : 0ull;
    // Guarantee strict monotonicity (never step backwards across a small calibration adjustment)
    uint64_t prev = lastEstTsfUs_.load(std::memory_order_relaxed);
    while (est < prev) est = prev;
    lastEstTsfUs_.store(est, std::memory_order_relaxed);
    return est;
}

void UsbAirBridge::SetGuestTsfOffsetUs(int64_t offsetUs) {
    guestTsfOffsetUs_.store(offsetUs, std::memory_order_release);
    guestTsfAnchored_.store(true, std::memory_order_release);
}

void UsbAirBridge::ClearGuestTsfOffset() {
    guestTsfAnchored_.store(false, std::memory_order_release);
}

uint64_t UsbAirBridge::GuestTsfUs(uint64_t drhNowUs) {
    if (!Active()) return 0;
    if (!guestTsfAnchored_.load(std::memory_order_acquire)) {
        return EstimatedTsfUs();
    }
    const int64_t t = int64_t(drhNowUs) + guestTsfOffsetUs_.load(std::memory_order_acquire);
    return t > 0 ? uint64_t(t) : 0ull;
}

bool UsbAirBridge::SendWakePacket(const uint8_t* ethFrame, size_t len, const uint8_t key[16]) {
    if (!Active()) return false;
    std::lock_guard<std::mutex> lk(stateMutex_);
    return softAp_ && softAp_->SendWakePacket(ethFrame, len, key);
}

void UsbAirBridge::ListenForWake(const uint8_t own[6], const uint8_t from[6], const uint8_t key[16]) {
    if (!Active()) return;
    std::lock_guard<std::mutex> lk(stateMutex_);
    if (softAp_) softAp_->ListenForWake(own, from, key);
}

void UsbAirBridge::StopWakeListen() {
    if (!Active()) return;
    std::lock_guard<std::mutex> lk(stateMutex_);
    if (softAp_) softAp_->StopWakeListen();
}

bool UsbAirBridge::TakeWakeHeard() {
    if (!Active()) return false;
    std::lock_guard<std::mutex> lk(stateMutex_);
    return softAp_ && softAp_->TakeWakeHeard();
}

int8_t UsbAirBridge::GetStationRssi(const uint8_t staMac[6]) {
    if (!Active()) return -40;
    std::lock_guard<std::mutex> lk(stateMutex_);
    return softAp_ ? softAp_->GetStationRssi(staMac) : -40;
}

} // namespace host::radio
