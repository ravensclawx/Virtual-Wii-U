#pragma once
#include <array>
#include <cstdint>
#include <deque>
#include <vector>
#include "host/network/network.h"

namespace console {

class Bus;

// STAND-IN: the console's Broadcom BCM43362 Wi-Fi chip at its SDIO interface (SD1 @ 0x0D080000,
// IRQ0 bit 8). The chip's firmware is not run: its answers are written by hand. This class holds the
// SD host controller the chip is addressed through, SDIO F0 (CCCR/FBR/CIS), F1 (SiliconBackplane/
// ChipCommon/SOCRAM) and F2 (SDPCM: control messages, events, Ethernet frames). The network behind
// the chip is host::Network.
class BcmSdio {
public:
    explicit BcmSdio(Bus& bus);

    uint32_t Read32(uint32_t offset);
    // Returns true if SD1 IRQ (IRQ0 bit 8) should be raised
    bool Write32(uint32_t offset, uint32_t val);
    // Lets the network behind the chip look at its sockets; returns true if incoming packets raised SD1 IRQ
    bool PollNetwork();

    // Ethernet frame totals at the guest boundary, including local traffic.
    struct Traffic { uint64_t sent = 0, received = 0; };
    Traffic FrameBytes() const { return traffic_; }

    bool HasIRQ() const { return (intStatus_ & intStatusEn_ & intSignalEn_) != 0; }
    void SetCustomNetwork(bool on) { network_.SetCustomNetwork(on); }

private:
    Traffic traffic_;
    void ExecuteCommand(uint16_t cmdReg, uint16_t xferMode);
    uint8_t ReadFunc0(uint32_t addr);
    void    WriteFunc0(uint32_t addr, uint8_t val);
    uint8_t ReadFunc1(uint32_t addr);
    void    WriteFunc1(uint32_t addr, uint8_t val);
    uint32_t ReadBackplane32(uint32_t bpAddr);
    void     WriteBackplane32(uint32_t bpAddr, uint32_t val);

    void HandleSdpcmTx(const std::vector<uint8_t>& frame);
    void HandleEthTx(const uint8_t* eth, size_t len, uint8_t hostSeq);
    void QueueBrcmEvent(uint32_t eventType, uint32_t status, uint16_t flags, uint8_t hostSeq);
    void QueueEthRx(const std::vector<uint8_t>& eth, uint8_t hostSeq);
    void QueueSdpcmRx(const std::vector<uint8_t>& frame);

    Bus& bus_;
    host::Network network_; // the network the chip finds and joins; reached by whole Ethernet frames only

    // SDHCI Host registers
    uint32_t sdmaAddr_ = 0;
    uint32_t blkSizeCount_ = 0;
    uint32_t arg_ = 0;
    uint32_t xferCmd_ = 0;
    uint32_t resp_[4] = {};
    uint32_t hostCtrl_ = 0;
    uint32_t clkCtrl_ = 0;
    uint32_t intStatus_ = 0;
    uint32_t intStatusEn_ = 0;
    uint32_t intSignalEn_ = 0;

    // SDIO F0 state
    std::array<uint8_t, 0x300> f0_{};
    std::array<uint8_t, 0x200> cis_{};

    // SDIO F1 backplane state
    uint32_t sbWindow_ = 0x18000000u; // 32KB backplane window (F1 regs 0x1000A..0x1000C)
    uint8_t  clkCsr_ = 0xC0;          // SBSDIO_ALP_AVAIL (0x40) | SBSDIO_HT_AVAIL (0x80)
    uint32_t coreResetCtrl_[8] = {};
    uint32_t coreIoCtrl_[8] = {};
    uint32_t intHostMask_ = 0;
    uint32_t intHostStatus_ = 0;
    uint32_t sdpcmSharedPtr_ = 0x0003FC00u; // sdpcm_shared_t pointer written at top of SOCRAM
    std::vector<uint8_t> socram_;           // the chip's memory, 240 KiB

    // SDPCM F2 RX queue
    std::deque<std::vector<uint8_t>> rxQueue_;
    uint8_t rxSeq_ = 0;
    uint8_t lastHostSeq_ = 0;
    bool    up_ = false;
    bool    linked_ = false;
    uint32_t cmdLogCount_ = 0;

    uint32_t pollDivider_ = 0;

    // SDHCI PIO Buffer Data Port (offset 0x20)
    std::vector<uint8_t> pioBuf_;
    uint32_t pioPos_ = 0;
    bool     pioWriteActive_ = false;
    uint32_t pioFunc_ = 0;
    uint32_t pioAddr_ = 0;
    bool     pioIncr_ = false;
    uint32_t pioTotal_ = 0;
    uint32_t pioBlkSize_ = 64;
};

} // namespace console
