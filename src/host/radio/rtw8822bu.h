#pragma once
// Realtek RTL8822BU (5 GHz / 2.4 GHz 802.11ac/n SoftMAC USB Wi-Fi) userspace driver.
// Supports Netgear A6150 (0846:9055) and all standard RTL8822BU USB VID:PIDs over macOS IOKit.
#include "host/radio/radio_device.h"
#include "host/radio/usb_transport.h"
#include <atomic>
#include <mutex>
#include <thread>

namespace host::radio {

class Rtw8822buDevice : public RadioDevice {
public:
    explicit Rtw8822buDevice(RadioAdapterInfo info);
    ~Rtw8822buDevice() override;

    RadioAdapterInfo Info() const override { return info_; }
    bool Open(const std::string& firmwareDir, std::string& error) override;
    void Close() override;
    bool IsOpen() const override { return open_.load(std::memory_order_acquire); }

    void GetMacAddress(uint8_t out[6]) const override;
    bool SetBssid(const uint8_t bssid[6], const uint8_t ownMac[6], bool apMode) override;
    bool SetChannel(uint8_t channel, uint8_t bwMhz) override;
    uint64_t ReadTsfUs() override;

    bool TxFrame(const uint8_t* dot11, size_t len, RadioTxQueue queue,
                 bool noAck = false, bool highRate = false) override;
    bool UploadBeaconTemplate(const uint8_t* dot11Beacon, size_t len) override;
    void SetRxCallback(RxCallback cb) override;

private:
    // Register & RF I/O
    uint8_t  Read8(uint16_t addr);
    uint16_t Read16(uint16_t addr);
    uint32_t Read32(uint16_t addr);
    void     Write8(uint16_t addr, uint8_t v);
    void     Write16(uint16_t addr, uint16_t v);
    void     Write32(uint16_t addr, uint32_t v);
    void     Write8Set(uint16_t addr, uint8_t bits);
    void     Write8Clr(uint16_t addr, uint8_t bits);
    void     Write32Set(uint16_t addr, uint32_t bits);
    void     Write32Clr(uint16_t addr, uint32_t bits);
    uint32_t Read32Mask(uint16_t addr, uint32_t mask);
    void     Write32Mask(uint16_t addr, uint32_t mask, uint32_t data);
    void     Write32sMask(uint16_t addr, uint32_t mask, uint32_t data);
    uint32_t ReadRf(uint8_t path, uint8_t addr, uint32_t mask);
    void     WriteRf(uint8_t path, uint8_t addr, uint32_t mask, uint32_t data);
    void     UsbRegSecWorkaround(uint16_t addr);

    // Hardware bring-up
    bool RunPowerSequence(bool powerOn);
    bool PowerOn(std::string& error);
    void PowerOff();
    bool ReadEfuse();
    bool DownloadFirmware(const std::string& firmwareDir, std::string& error);
    bool WriteRsvdPage(uint16_t pgAddr, const uint8_t* data, uint32_t size);
    bool IddmaDownload(uint32_t src, uint32_t dst, uint32_t len, bool first);
    bool MacInit();
    void PhyLoadTables();
    void ParseCondTable(const uint32_t* tbl, size_t count, int kind, uint8_t rfPath);
    void PhyInit();
    void ConfigTrxMode(uint8_t txPath, uint8_t rxPath);
    void SetTxPower(uint8_t channel);
    void SetChannelBb(uint8_t channel, uint8_t bw, uint8_t priIdx);
    void SetChannelMac(uint8_t channel, uint8_t bw, uint8_t priIdx);
    void SetChannelRf(uint8_t channel, uint8_t bw);
    void SetChannelRxDfir(uint8_t bw);
    void ToggleIgi();
    void SetChannelCca(uint8_t channel, uint8_t bw);
    void SetChannelRfe(uint8_t channel);
    bool SendH2cPacket(const uint8_t h2c[32]);
    void SendFwInitInfo();
    void DoIqk();

    void RxLoop();
    uint8_t PipeForQsel(uint8_t qsel) const;

    RadioAdapterInfo info_;
    UsbTransport usb_;
    std::atomic<bool> open_{false};
    std::atomic<bool> stopRx_{false};
    std::thread rxThread_;

    std::mutex rxCbMutex_;
    RxCallback rxCb_;

    // USB pipes (1-based IOKit pipeRef)
    uint8_t pipeIn_ = 0;
    uint8_t outPipes_[4] = {};
    int numOutPipes_ = 0;

    // Chip identity & eFuse fields
    uint8_t cutVersion_ = 2;   // Cut C default
    uint8_t pkgType_ = 0;
    uint8_t rfeOption_ = 2;
    uint8_t crystalCap_ = 0x20;
    uint8_t macAddr_[6] = {0x00, 0xE0, 0x4C, 0x88, 0x22, 0xB0};
    uint8_t txPwr5gBase_[2] = {0x26, 0x26}; // Path A/B 5GHz base power index
    uint8_t curChannel_ = 36;
    uint8_t curBw_ = 0; // 0=20M, 1=40M
    uint16_t rsvdBoundary_ = 0;
    uint16_t h2cSeq_ = 0;
    bool fwInitSent_ = false;
    bool iqkDone_ = false;
    std::atomic<uint16_t> swSeq_{0};
};

} // namespace host::radio
