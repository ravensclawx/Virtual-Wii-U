// SPDX-License-Identifier: BSD-3-Clause
// Realtek RTL8822BU userspace USB Wi-Fi driver for macOS (IOKit), derived from Realtek's
// BSD-3-Clause rtw88 hardware specification.
#include "host/radio/rtw8822bu.h"
#include "host/radio/rtw8822b_tables.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <pthread.h>
#include <thread>
#include <vector>

namespace host::radio {

namespace {

constexpr uint8_t  kUsbCmdReq   = 0x05;
constexpr uint8_t  kUsbReqRead  = 0xC0; // IN | Vendor | Device
constexpr uint8_t  kUsbReqWrite = 0x40; // OUT | Vendor | Device

// Register addresses (RTL8822B)
constexpr uint16_t REG_SYS_FUNC_EN            = 0x0002;
constexpr uint16_t REG_SYS_CLK_CTRL           = 0x0008;
constexpr uint16_t REG_RSV_CTRL               = 0x001C;
constexpr uint16_t REG_RF_CTRL                = 0x001F;
constexpr uint16_t REG_AFE_CTRL1              = 0x0024;
constexpr uint16_t REG_EFUSE_CTRL             = 0x0030;
constexpr uint16_t REG_LDO_EFUSE_CTRL         = 0x0034;
constexpr uint16_t REG_GPIO_MUXCFG            = 0x0040;
constexpr uint16_t REG_LED_CFG                = 0x004C;
constexpr uint16_t REG_PAD_CTRL1              = 0x0064;
constexpr uint16_t REG_MCUFW_CTRL             = 0x0080;
constexpr uint16_t REG_WLRF1                  = 0x00EC;
constexpr uint16_t REG_SYS_CFG1               = 0x00F0;
constexpr uint16_t REG_SYS_STATUS1            = 0x00F4;
constexpr uint16_t REG_CR                     = 0x0100;
constexpr uint16_t REG_TXDMA_PQ_MAP           = 0x010C;
constexpr uint16_t REG_TRXFF_BNDY             = 0x0114;
constexpr uint16_t REG_RXFF_BNDY              = 0x011C;
constexpr uint16_t REG_FIFOPAGE_CTRL_2        = 0x0204;
constexpr uint16_t REG_AUTO_LLT_V1            = 0x0208;
constexpr uint16_t REG_TXDMA_OFFSET_CHK       = 0x020C;
constexpr uint16_t REG_TXDMA_STATUS           = 0x0210;
constexpr uint16_t REG_RQPN_CTRL_2            = 0x022C;
constexpr uint16_t REG_FIFOPAGE_INFO_1        = 0x0230;
constexpr uint16_t REG_FIFOPAGE_INFO_2        = 0x0234;
constexpr uint16_t REG_FIFOPAGE_INFO_3        = 0x0238;
constexpr uint16_t REG_FIFOPAGE_INFO_4        = 0x023C;
constexpr uint16_t REG_FIFOPAGE_INFO_5        = 0x0240;
constexpr uint16_t REG_H2C_HEAD               = 0x0244;
constexpr uint16_t REG_H2C_TAIL               = 0x0248;
constexpr uint16_t REG_H2C_READ_ADDR          = 0x024C;
constexpr uint16_t REG_H2C_INFO               = 0x0254;
constexpr uint16_t REG_RXDMA_AGG_PG_TH        = 0x0280;
constexpr uint16_t REG_RXDMA_MODE             = 0x0290;
constexpr uint16_t REG_FWHW_TXQ_CTRL          = 0x0420;
constexpr uint16_t REG_BCNQ_BDNY_V1           = 0x0424;
constexpr uint16_t REG_BCNQ1_BDNY_V1          = 0x0426;
constexpr uint16_t REG_CCK_CHECK              = 0x0454;
constexpr uint16_t REG_AMPDU_MAX_TIME_V1      = 0x0455;
constexpr uint16_t REG_TX_HANG_CTRL           = 0x045E;
constexpr uint16_t REG_DATA_SC                = 0x0483;
constexpr uint16_t REG_SW_AMPDU_BURST_MODE    = 0x04BC;
constexpr uint16_t REG_PROT_MODE_CTRL         = 0x04C8;
constexpr uint16_t REG_BAR_MODE_CTRL          = 0x04CC;
constexpr uint16_t REG_EDCA_VO_PARAM          = 0x0500;
constexpr uint16_t REG_EDCA_VI_PARAM          = 0x0504;
constexpr uint16_t REG_EDCA_BE_PARAM          = 0x0508;
constexpr uint16_t REG_EDCA_BK_PARAM          = 0x050C;
constexpr uint16_t REG_PIFS                   = 0x0512;
constexpr uint16_t REG_SIFS                   = 0x0514;
constexpr uint16_t REG_SLOT                   = 0x051B;
constexpr uint16_t REG_TX_PTCL_CTRL           = 0x0520;
constexpr uint16_t REG_TXPAUSE                = 0x0522;
constexpr uint16_t REG_TBTT_PROHIBIT          = 0x0540;
constexpr uint16_t REG_RD_NAV_NXT             = 0x0544;
constexpr uint16_t REG_BCN_CTRL               = 0x0550;
constexpr uint16_t REG_DRVERLYINT             = 0x0558;
constexpr uint16_t REG_BCNDMATIM              = 0x0559;
constexpr uint16_t REG_BCN_INTERVAL           = 0x055A;
constexpr uint16_t REG_USTIME_TSF             = 0x055C;
constexpr uint16_t REG_RXTSF_OFFSET_CCK       = 0x055E;
constexpr uint16_t REG_TSFTR                  = 0x0560;
constexpr uint16_t REG_TIMER0_SRC_SEL         = 0x05B4;
constexpr uint16_t REG_TCR                    = 0x0604;
constexpr uint16_t REG_RCR                    = 0x0608;
constexpr uint16_t REG_RX_PKT_LIMIT           = 0x060C;
constexpr uint16_t REG_RX_DRVINFO_SZ          = 0x060F;
constexpr uint16_t REG_MACID                  = 0x0610;
constexpr uint16_t REG_BSSID                  = 0x0618;
constexpr uint16_t REG_USTIME_EDCA            = 0x0638;
constexpr uint16_t REG_WMAC_TRXPTCL_CTL       = 0x0668;
constexpr uint16_t REG_SECCFG                 = 0x0680;
constexpr uint16_t REG_RXFLTMAP0              = 0x06A0;
constexpr uint16_t REG_RXFLTMAP1              = 0x06A2;
constexpr uint16_t REG_RXFLTMAP2              = 0x06A4;
constexpr uint16_t REG_SND_PTCL_CTRL          = 0x0718;
constexpr uint16_t REG_WMAC_OPTION_FUNCTION   = 0x07D0;
constexpr uint16_t REG_CPU_DMEM_CON           = 0x1080;
constexpr uint16_t REG_CR_EXT                 = 0x1100;
constexpr uint16_t REG_DDMA_CH0SA             = 0x1200;
constexpr uint16_t REG_DDMA_CH0DA             = 0x1204;
constexpr uint16_t REG_DDMA_CH0CTRL           = 0x1208;
constexpr uint16_t REG_H2CQ_CSR               = 0x1330;
constexpr uint16_t REG_FAST_EDCA_VOVI         = 0x1448;
constexpr uint16_t REG_FAST_EDCA_BEBK         = 0x144C;
constexpr uint16_t REG_LTECOEX_CTRL           = 0x0070;
constexpr uint16_t REG_LTECOEX_WRITE_DATA     = 0x0074;
constexpr uint16_t REG_LTECOEX_READ_DATA      = 0x0078;

// BB/RF registers (RTL8822B)
constexpr uint16_t REG_HTSTFWT   = 0x0800;
constexpr uint16_t REG_RXPSEL    = 0x0808;
constexpr uint16_t REG_TXPSEL    = 0x080C;
constexpr uint16_t REG_RXCCAMSK  = 0x0814;
constexpr uint16_t REG_CCASEL    = 0x082C;
constexpr uint16_t REG_PDMFTH    = 0x0830;
constexpr uint16_t REG_CCA2ND    = 0x0838;
constexpr uint16_t REG_MRC       = 0x0850;
constexpr uint16_t REG_CLKTRK    = 0x0860;
constexpr uint16_t REG_ADCCLK    = 0x08AC;
constexpr uint16_t REG_ADC160    = 0x08C4;
constexpr uint16_t REG_CDDTXP    = 0x093C;
constexpr uint16_t REG_TXPSEL1   = 0x0940;
constexpr uint16_t REG_ACBB0     = 0x0948;
constexpr uint16_t REG_ACBBRXFIR = 0x094C;
constexpr uint16_t REG_ACGG2TBL  = 0x0958;
constexpr uint16_t REG_RXSB      = 0x0A00;
constexpr uint16_t REG_ADCINI    = 0x0A04;
constexpr uint16_t REG_TXSF2     = 0x0A24;
constexpr uint16_t REG_TXSF6     = 0x0A28;
constexpr uint16_t REG_RXDESC    = 0x0A2C;
constexpr uint16_t REG_ENTXCCK   = 0x0A80;
constexpr uint16_t REG_AGCTR_A   = 0x0C08;
constexpr uint16_t REG_TXDFIR    = 0x0C20;
constexpr uint16_t REG_RXIGI_A   = 0x0C50;
constexpr uint16_t REG_TRSW      = 0x0CA0;
constexpr uint16_t REG_RFESEL0   = 0x0CB0;
constexpr uint16_t REG_RFESEL8   = 0x0CB4;
constexpr uint16_t REG_RFECTL    = 0x0CB8;
constexpr uint16_t REG_RFEINV    = 0x0CBC;
constexpr uint16_t REG_AGCTR_B   = 0x0E08;
constexpr uint16_t REG_RXIGI_B   = 0x0E50;
constexpr uint16_t REG_ANTWT     = 0x1904;

constexpr uint32_t OCPBASE_TXBUF_88XX = 0x18780000;
constexpr uint32_t OCPBASE_DMEM_88XX  = 0x00200000;
constexpr uint32_t kTxDescSize        = 48;
constexpr uint32_t kRxDescSize        = 24;
constexpr uint32_t kTxPageSize        = 128;
constexpr uint32_t kTxffSize          = 262144;
constexpr uint32_t kFwHdrSize         = 64;
constexpr uint32_t kFwChksumSize      = 8;

constexpr uint8_t QSEL_TID0   = 0;
constexpr uint8_t QSEL_TID4   = 4;
constexpr uint8_t QSEL_TID6   = 6;
constexpr uint8_t QSEL_TID7   = 7;
constexpr uint8_t QSEL_BEACON = 16;
constexpr uint8_t QSEL_HIGH   = 17;
constexpr uint8_t QSEL_MGMT   = 18;
constexpr uint8_t QSEL_H2C    = 19;

// Rate indices for TX descriptor W4
constexpr uint8_t DESC_RATE6M    = 0x04;
constexpr uint8_t DESC_RATE24M   = 0x08;
constexpr uint8_t DESC_RATEMCS3  = 0x0F;
constexpr uint8_t DESC_RATEMCS4  = 0x10;

struct PwrCmd {
    uint16_t offset;
    uint8_t cutMask;
    uint8_t intfMask;
    uint8_t cmd;   // 0=READ, 1=WRITE, 2=POLL, 3=DELAY, 4=END
    uint8_t mask;
    uint8_t value;
};
constexpr uint8_t PWR_CMD_WRITE = 1, PWR_CMD_POLL = 2, PWR_CMD_DELAY = 3, PWR_CMD_END = 4;
constexpr uint8_t PWR_CUT_ALL = 0xFF, PWR_CUT_C = (1u << 3);
constexpr uint8_t PWR_INTF_USB = 0x02, PWR_INTF_ALL = 0x0F;

static const PwrCmd kPwrOnSeq[] = {
    {0x004A, PWR_CUT_ALL, PWR_INTF_USB, PWR_CMD_WRITE, 0x01, 0x00},
    {0x0005, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0x98, 0x00},
    {0x0012, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0x02, 0x00},
    {0x0012, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0x01, 0x01},
    {0x0020, PWR_CUT_ALL, PWR_INTF_USB, PWR_CMD_WRITE, 0x01, 0x01},
    {0x0001, PWR_CUT_ALL, PWR_INTF_USB, PWR_CMD_DELAY, 0x00, 0x01}, // 1 ms
    {0x0000, PWR_CUT_ALL, PWR_INTF_USB, PWR_CMD_WRITE, 0x20, 0x00},
    {0x0005, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0x1C, 0x00},
    {0x0006, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_POLL,  0x02, 0x02},
    {0xFF1A, PWR_CUT_ALL, PWR_INTF_USB, PWR_CMD_WRITE, 0xFF, 0x00},
    {0x0006, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0x01, 0x01},
    {0x0005, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0x80, 0x00},
    {0x0005, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0x18, 0x00},
    {0x10C3, PWR_CUT_ALL, PWR_INTF_USB, PWR_CMD_WRITE, 0x01, 0x01},
    {0x0005, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0x01, 0x01},
    {0x0005, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_POLL,  0x01, 0x00},
    {0x0020, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0x08, 0x08},
    {0x10A8, PWR_CUT_C,   PWR_INTF_ALL, PWR_CMD_WRITE, 0xFF, 0x00},
    {0x10A9, PWR_CUT_C,   PWR_INTF_ALL, PWR_CMD_WRITE, 0xFF, 0xEF},
    {0x10AA, PWR_CUT_C,   PWR_INTF_ALL, PWR_CMD_WRITE, 0xFF, 0x0C},
    {0x0029, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0xFF, 0xF9},
    {0x0024, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0x04, 0x00},
    {0x00AF, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0x20, 0x20},
    {0xFFFF, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_END,   0x00, 0x00},
};

static const PwrCmd kPwrOffSeq[] = {
    // trans_act_to_cardemu_8822b (USB + ALL)
    {0x0093, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0x08, 0x00},
    {0x001F, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0xFF, 0x00},
    {0x00EF, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0xFF, 0x00},
    {0xFF1A, PWR_CUT_ALL, PWR_INTF_USB, PWR_CMD_WRITE, 0xFF, 0x30},
    {0x0049, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0x02, 0x00},
    {0x0006, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0x01, 0x01},
    {0x0002, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0x02, 0x00},
    {0x10C3, PWR_CUT_ALL, PWR_INTF_USB, PWR_CMD_WRITE, 0x01, 0x00},
    {0x0005, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0x02, 0x02},
    {0x0005, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_POLL,  0x02, 0x00},
    {0x0020, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0x08, 0x00},
    {0x0000, PWR_CUT_ALL, PWR_INTF_USB, PWR_CMD_WRITE, 0x20, 0x20},
    // trans_cardemu_to_carddis_8822b (USB + ALL)
    {0x0007, PWR_CUT_ALL, PWR_INTF_USB, PWR_CMD_WRITE, 0xFF, 0x20},
    {0x0067, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0x20, 0x00},
    {0x004A, PWR_CUT_ALL, PWR_INTF_USB, PWR_CMD_WRITE, 0x01, 0x00},
    {0x0081, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_WRITE, 0xC0, 0x00},
    {0x0005, PWR_CUT_ALL, PWR_INTF_USB, PWR_CMD_WRITE, 0x18, 0x08},
    {0x0090, PWR_CUT_ALL, PWR_INTF_USB, PWR_CMD_WRITE, 0x02, 0x00},
    {0xFFFF, PWR_CUT_ALL, PWR_INTF_ALL, PWR_CMD_END,   0x00, 0x00},
};

struct VidPidEntry {
    uint16_t vid, pid;
    const char* name;
};

static const VidPidEntry kRtw8822buDevices[] = {
    {0x0846, 0x9055, "Netgear A6150 (RTL8822BU)"},
    {0x0BDA, 0xB812, "Realtek RTL8822BU"},
    {0x0BDA, 0xB82C, "Realtek RTL8822BU"},
    {0x0BDA, 0xB81A, "Realtek RTL8822BU"},
    {0x2357, 0x012D, "TP-Link Archer T3U (RTL8822BU)"},
    {0x2357, 0x0138, "TP-Link Archer T3U Plus (RTL8822BU)"},
    {0x2357, 0x0115, "TP-Link Archer T4U v3 (RTL8822BU)"},
    {0x0B05, 0x1841, "ASUS USB-AC55 B1 (RTL8822BU)"},
    {0x0B05, 0x184C, "ASUS USB-AC53 Nano (RTL8822BU)"},
    {0x0B05, 0x19AA, "ASUS USB-AC58 (RTL8822BU)"},
    {0x13B1, 0x0043, "Linksys WUSB6400M (RTL8822BU)"},
    {0x2001, 0x331C, "D-Link DWA-182 D1 (RTL8822BU)"},
    {0x2001, 0x331E, "D-Link DWA-181 (RTL8822BU)"},
    {0x7392, 0xB822, "Edimax EW-7822ULC (RTL8822BU)"},
    {0x7392, 0xC822, "Edimax EW-7822UTC (RTL8822BU)"},
    {0x20F4, 0x808A, "TRENDnet TEW-808UBM (RTL8822BU)"},
};

uint32_t MaskShift(uint32_t mask) {
    return mask ? uint32_t(__builtin_ctz(mask)) : 0u;
}

void SleepUs(uint32_t us) {
    std::this_thread::sleep_for(std::chrono::microseconds(us));
}
void SleepMs(uint32_t ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

uint32_t ReadLe32(const uint8_t* p) {
    uint32_t v; std::memcpy(&v, p, 4); return v;
}
void WriteLe32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }
void WriteLe16(uint8_t* p, uint16_t v) { std::memcpy(p, &v, 2); }

void FillTxDescChecksum(uint8_t* txdesc) {
    // Clear checksum field in w7[15:0] (bytes 28..29), XOR 16 halfwords (32 bytes)
    txdesc[28] = 0; txdesc[29] = 0;
    uint16_t sum = 0;
    for (int i = 0; i < 16; i++) {
        uint16_t w = uint16_t(txdesc[i * 2] | (txdesc[i * 2 + 1] << 8));
        sum ^= w;
    }
    WriteLe16(txdesc + 28, sum);
}

} // namespace

Rtw8822buDevice::Rtw8822buDevice(RadioAdapterInfo info) : info_(std::move(info)) {}
Rtw8822buDevice::~Rtw8822buDevice() { Close(); }

void Rtw8822buDevice::UsbRegSecWorkaround(uint16_t addr) {
    if (addr <= 0x00FF || (addr >= 0x1000 && addr <= 0x10FF)) {
        uint8_t z = 0;
        usb_.ControlWrite(kUsbReqWrite, kUsbCmdReq, 0x04E0, 0, &z, 1);
    }
}

uint8_t Rtw8822buDevice::Read8(uint16_t addr) {
    uint8_t v = 0;
    usb_.ControlRead(kUsbReqRead, kUsbCmdReq, addr, 0, &v, 1);
    UsbRegSecWorkaround(addr);
    return v;
}
uint16_t Rtw8822buDevice::Read16(uint16_t addr) {
    uint16_t v = 0;
    usb_.ControlRead(kUsbReqRead, kUsbCmdReq, addr, 0, &v, 2);
    UsbRegSecWorkaround(addr);
    return v;
}
uint32_t Rtw8822buDevice::Read32(uint16_t addr) {
    uint32_t v = 0;
    usb_.ControlRead(kUsbReqRead, kUsbCmdReq, addr, 0, &v, 4);
    UsbRegSecWorkaround(addr);
    return v;
}
void Rtw8822buDevice::Write8(uint16_t addr, uint8_t v) {
    usb_.ControlWrite(kUsbReqWrite, kUsbCmdReq, addr, 0, &v, 1);
    UsbRegSecWorkaround(addr);
}
void Rtw8822buDevice::Write16(uint16_t addr, uint16_t v) {
    usb_.ControlWrite(kUsbReqWrite, kUsbCmdReq, addr, 0, &v, 2);
    UsbRegSecWorkaround(addr);
}
void Rtw8822buDevice::Write32(uint16_t addr, uint32_t v) {
    usb_.ControlWrite(kUsbReqWrite, kUsbCmdReq, addr, 0, &v, 4);
    UsbRegSecWorkaround(addr);
}
void Rtw8822buDevice::Write8Set(uint16_t addr, uint8_t bits) { Write8(addr, uint8_t(Read8(addr) | bits)); }
void Rtw8822buDevice::Write8Clr(uint16_t addr, uint8_t bits) { Write8(addr, uint8_t(Read8(addr) & ~bits)); }
void Rtw8822buDevice::Write32Set(uint16_t addr, uint32_t bits) { Write32(addr, Read32(addr) | bits); }
void Rtw8822buDevice::Write32Clr(uint16_t addr, uint32_t bits) { Write32(addr, Read32(addr) & ~bits); }

uint32_t Rtw8822buDevice::Read32Mask(uint16_t addr, uint32_t mask) {
    return (Read32(addr) & mask) >> MaskShift(mask);
}
void Rtw8822buDevice::Write32Mask(uint16_t addr, uint32_t mask, uint32_t data) {
    uint32_t v = Read32(addr);
    v = (v & ~mask) | ((data << MaskShift(mask)) & mask);
    Write32(addr, v);
}
void Rtw8822buDevice::Write32sMask(uint16_t addr, uint32_t mask, uint32_t data) {
    Write32Mask(addr, mask, data);
    Write32Mask(uint16_t(addr + 0x200), mask, data);
}

uint32_t Rtw8822buDevice::ReadRf(uint8_t path, uint8_t addr, uint32_t mask) {
    const uint16_t base = path == 0 ? 0x2800 : 0x2C00;
    const uint32_t v = Read32(uint16_t(base + (addr << 2)));
    return (v & mask) >> MaskShift(mask);
}
void Rtw8822buDevice::WriteRf(uint8_t path, uint8_t addr, uint32_t mask, uint32_t data) {
    // RTL8822B requires SIPI write via 0x0C90 (Path A) / 0x0E90 (Path B)
    const uint16_t sipiReg = (path == 0) ? 0x0C90u : 0x0E90u;
    mask &= 0xFFFFFu;
    uint32_t val = data;
    if (mask != 0xFFFFFu) {
        const uint32_t old = ReadRf(path, addr, 0xFFFFFu);
        val = (old & ~mask) | ((data << MaskShift(mask)) & mask);
    }
    const uint32_t word = ((uint32_t(addr) << 20) | (val & 0xFFFFFu)) & 0x0FFFFFFFu;
    Write32(sipiReg, word);
    SleepUs(13);
}

bool Rtw8822buDevice::RunPowerSequence(bool powerOn) {
    const PwrCmd* seq = powerOn ? kPwrOnSeq : kPwrOffSeq;
    const uint8_t cutBit = uint8_t(1u << (cutVersion_ + 1));
    for (const PwrCmd* c = seq; c->cmd != PWR_CMD_END; ++c) {
        if (!(c->intfMask & PWR_INTF_USB) || !(c->cutMask & cutBit)) continue;
        if (c->cmd == PWR_CMD_WRITE) {
            uint8_t v = Read8(c->offset);
            v = uint8_t((v & ~c->mask) | (c->value & c->mask));
            Write8(c->offset, v);
        } else if (c->cmd == PWR_CMD_POLL) {
            bool ok = false;
            for (int i = 0; i < 1000; i++) {
                if ((Read8(c->offset) & c->mask) == (c->value & c->mask)) { ok = true; break; }
                SleepUs(50);
            }
            if (!ok) {
                std::fprintf(stderr, "[RTW8822BU] power poll timeout reg=0x%04x mask=0x%02x want=0x%02x got=0x%02x\n",
                             c->offset, c->mask, c->value, Read8(c->offset));
                return false;
            }
        } else if (c->cmd == PWR_CMD_DELAY) {
            SleepMs(c->offset);
        }
    }
    return true;
}

bool Rtw8822buDevice::PowerOn(std::string& error) {
    auto preCfg = [&]() {
        Write8(REG_RSV_CTRL, 0);
        Write32Set(REG_PAD_CTRL1, (1u << 28) | (1u << 29)); // PAPE_WLBT_SEL | LNAON_WLBT_SEL
        Write32Clr(REG_LED_CFG, (1u << 25) | (1u << 26));
        Write32Set(REG_GPIO_MUXCFG, (1u << 2));             // WLRFE_4_5_EN
        Write8Clr(REG_SYS_FUNC_EN, 0x03);                   // Disable BB_RSTB | BB_GLB_RST
        Write8Clr(REG_RF_CTRL, 0x07);                       // Disable RF_EN | RF_RSTB | RF_SDM_RSTB
        Write32Clr(REG_WLRF1, 0x07000000u);                 // BIT_WLRF1_BBRF_EN (bits 24..26)
    };

    preCfg();
    const bool alreadyOn = (Read8(REG_CR) != 0xEA) && !(Read8(REG_SYS_STATUS1 + 1) & 0x01);
    if (alreadyOn) {
        RunPowerSequence(false);
        SleepMs(5);
        preCfg();
    }
    if (!RunPowerSequence(true)) {
        error = "RTL8822BU MAC power-on sequence timed out";
        return false;
    }
    Write8Clr(REG_SYS_STATUS1 + 1, 0x01);

    // Init system config (WCPU 3081)
    Write32Set(REG_CPU_DMEM_CON, (1u << 16) | (1u << 8)); // WL_PLATFORM_RST | DDMA_EN
    Write8Set(REG_SYS_FUNC_EN + 1, 0xDC);
    Write8(REG_CR_EXT + 3, uint8_t((Read8(REG_CR_EXT + 3) & 0xF0) | 0x0C));
    uint32_t fwCtrl = Read32(REG_MCUFW_CTRL);
    if (fwCtrl & (1u << 20)) {
        Write32(REG_MCUFW_CTRL, fwCtrl & ~(1u << 20));
        Write32Clr(REG_GPIO_MUXCFG, (1u << 19));
    }
    return true;
}

void Rtw8822buDevice::PowerOff() {
    if (!usb_.IsOpen()) return;
    Write8(REG_TXPAUSE, 0xFF);
    Write8(REG_BCN_CTRL, 0x10);
    RunPowerSequence(false);
}

bool Rtw8822buDevice::ReadEfuse() {
    // Switch to Wi-Fi eFuse bank 0 and disable 2.5V LDO during read
    Write32Mask(REG_LDO_EFUSE_CTRL, 0x00030000u, 0);
    Write8Clr(REG_LDO_EFUSE_CTRL + 3, 0x80);

    std::vector<uint8_t> phy(1024, 0xFF);
    uint32_t ctl = Read32(REG_EFUSE_CTRL);
    for (uint32_t addr = 0; addr < 928; addr++) {
        ctl &= ~(0x0003FFFFu);
        ctl |= (addr & 0x3FFu) << 8;
        Write32(REG_EFUSE_CTRL, ctl & ~0x80000000u);
        bool ok = false;
        for (int tries = 0; tries < 200; tries++) {
            ctl = Read32(REG_EFUSE_CTRL);
            if (ctl & 0x80000000u) { ok = true; break; }
            SleepUs(20);
        }
        if (!ok) break;
        phy[addr] = uint8_t(ctl & 0xFFu);
        if (addr > 8 && phy[addr] == 0xFF && phy[addr - 1] == 0xFF && phy[addr - 2] == 0xFF && phy[addr - 3] == 0xFF) {
            // Remaining physical eFuse is blank
            break;
        }
    }

    // Parse logical eFuse map (768 bytes)
    std::vector<uint8_t> log(768, 0xFF);
    for (uint32_t idx = 0; idx + 1 < 928;) {
        uint8_t h1 = phy[idx];
        uint8_t h2 = phy[idx + 1];
        if (h1 == 0xFF || ((h1 & 0x1F) == 0x0F && h2 == 0xFF)) break;
        uint8_t blk = 0, wen = 0;
        if ((h1 & 0x1F) == 0x0F) {
            blk = uint8_t(((h2 & 0xF0) >> 1) | ((h1 >> 5) & 0x07));
            wen = h2 & 0x0F;
            idx += 2;
        } else {
            blk = uint8_t((h1 & 0xF0) >> 4);
            wen = h1 & 0x0F;
            idx += 1;
        }
        for (int w = 0; w < 4; w++) {
            if (wen & (1u << w)) continue;
            uint32_t loff = (uint32_t(blk) << 3) + (uint32_t(w) << 1);
            if (idx + 1 >= 928 || loff + 1 >= 768) break;
            log[loff] = phy[idx];
            log[loff + 1] = phy[idx + 1];
            idx += 2;
        }
    }

    if (log[0x107] != 0xFF || log[0x108] != 0xFF) {
        std::memcpy(macAddr_, &log[0x107], 6);
    }
    if (log[0xCA] != 0xFF) rfeOption_ = log[0xCA];
    if (log[0xB9] != 0xFF) crystalCap_ = log[0xB9];
    // 5 GHz BW40 base power index for path A (offset 0x10 + 11) and path B (offset 0x3A + 11)
    if (log[0x10 + 11] >= 0x10 && log[0x10 + 11] <= 0x3F) txPwr5gBase_[0] = log[0x10 + 11];
    if (log[0x3A + 11] >= 0x10 && log[0x3A + 11] <= 0x3F) txPwr5gBase_[1] = log[0x3A + 11];

    // Clamp rfeOption to supported RTL8822B profiles (2, 3, or 5)
    if (rfeOption_ != 2 && rfeOption_ != 3 && rfeOption_ != 5) rfeOption_ = 2;

    std::printf("[RTW8822BU] eFuse: MAC=%02x:%02x:%02x:%02x:%02x:%02x rfe=%u xtal=0x%02x pwr5g=%u/%u\n",
                macAddr_[0], macAddr_[1], macAddr_[2], macAddr_[3], macAddr_[4], macAddr_[5],
                rfeOption_, crystalCap_, txPwr5gBase_[0], txPwr5gBase_[1]);
    return true;
}

uint8_t Rtw8822buDevice::PipeForQsel(uint8_t qsel) const {
    // 3 Bulk-OUT pipes on RTL8822BU USB 2.0/3.0:
    // rqpn_table[3]: VO=NORMAL(1), VI=NORMAL(1), BE=LOW(2), BK=LOW(2), MGMT=HIGH(0), HI/BCN/H2C=HIGH(0)
    if (numOutPipes_ <= 1) return outPipes_[0];
    if (numOutPipes_ == 2) {
        if (qsel == QSEL_BEACON || qsel == QSEL_HIGH || qsel == QSEL_MGMT || qsel == QSEL_H2C || qsel == QSEL_TID6 || qsel == QSEL_TID7)
            return outPipes_[0];
        return outPipes_[1];
    }
    // 3 or 4 pipes: outPipes_[0]=HIGH, outPipes_[1]=NORMAL, outPipes_[2]=LOW
    switch (qsel) {
        case QSEL_BEACON:
        case QSEL_HIGH:
        case QSEL_MGMT:
        case QSEL_H2C:
            return outPipes_[0];
        case QSEL_TID6:
        case QSEL_TID7:
        case QSEL_TID4:
            return outPipes_[1];
        default:
            return outPipes_[2];
    }
}

bool Rtw8822buDevice::WriteRsvdPage(uint16_t pgAddr, const uint8_t* data, uint32_t size) {
    const uint8_t bckBcn = Read8(REG_BCN_CTRL);
    const uint8_t bckCr1 = Read8(REG_CR + 1);

    Write16(REG_FIFOPAGE_CTRL_2, uint16_t((pgAddr & 0x0FFFu) | 0x8000u));
    Write8(REG_CR + 1, uint8_t(bckCr1 | 0x01u)); // BIT_ENSWBCN >> 8
    Write8(REG_BCN_CTRL, uint8_t((bckBcn & ~0x08u) | 0x10u));

    uint32_t sendSize = size;
    if (((sendSize + kTxDescSize) & 511u) == 0) sendSize += 1; // match rtw88 mac.c send_firmware_pkt

    std::vector<uint8_t> pkt(kTxDescSize + sendSize, 0);
    // W0: txpktsize[15:0] | offset[23:16]=48 | LS=bit26
    WriteLe32(pkt.data() + 0, (sendSize & 0xFFFFu) | (kTxDescSize << 16) | (1u << 26));
    // W1: QSEL_BEACON (16) << 8
    WriteLe32(pkt.data() + 4, uint32_t(QSEL_BEACON) << 8);
    FillTxDescChecksum(pkt.data());
    std::memcpy(pkt.data() + kTxDescSize, data, size);

    const uint8_t pipe = PipeForQsel(QSEL_BEACON);
    const int wr = usb_.BulkWrite(pipe, pkt.data(), uint32_t(pkt.size()), 500);
    bool ok = (wr == int(pkt.size()));
    if (!ok) {
        std::fprintf(stderr, "[RTW8822BU] WriteRsvdPage BulkWrite pipe=%u size=%zu ret=%d\n", pipe, pkt.size(), wr);
    } else {
        ok = false;
        for (int i = 0; i < 1000; i++) {
            if (Read16(REG_FIFOPAGE_CTRL_2) & 0x8000u) { ok = true; break; }
            SleepUs(50);
        }
        if (!ok) std::fprintf(stderr, "[RTW8822BU] WriteRsvdPage BCN_VALID timeout, FIFOPAGE_CTRL_2=0x%04x\n", Read16(REG_FIFOPAGE_CTRL_2));
    }

    Write16(REG_FIFOPAGE_CTRL_2, uint16_t((rsvdBoundary_ & 0x0FFFu) | 0x8000u));
    Write8(REG_BCN_CTRL, bckBcn);
    Write8(REG_CR + 1, bckCr1);
    return ok;
}

bool Rtw8822buDevice::IddmaDownload(uint32_t src, uint32_t dst, uint32_t len, bool first) {
    auto waitOwn = [&]() {
        for (int i = 0; i < 1000; i++) {
            if ((Read32(REG_DDMA_CH0CTRL) & 0x80000000u) == 0) return true;
            SleepUs(50);
        }
        return false;
    };
    if (!waitOwn()) return false;
    uint32_t ctrl = 0x80000000u | (1u << 29) | (len & 0x3FFFFu); // OWN | CHKSUM_EN | DLEN
    if (!first) ctrl |= (1u << 24); // BIT_DDMACH0_CHKSUM_CONT
    Write32(REG_DDMA_CH0SA, src);
    Write32(REG_DDMA_CH0DA, dst);
    Write32(REG_DDMA_CH0CTRL, ctrl);
    return waitOwn();
}

bool Rtw8822buDevice::DownloadFirmware(const std::string& firmwareDir, std::string& error) {
    std::string fwPath = firmwareDir + "/rtw8822b_fw.bin";
    std::ifstream ifs(fwPath, std::ios::binary);
    if (!ifs) {
        error = "Missing Realtek firmware file: " + fwPath;
        return false;
    }
    std::vector<uint8_t> fw((std::istreambuf_iterator<char>(ifs)), {});
    if (fw.size() < kFwHdrSize + 32) {
        error = "Invalid rtw8822b_fw.bin (too small)";
        return false;
    }

    const uint16_t sig = uint16_t(fw[0] | (fw[1] << 8));
    if ((sig & 0xFFF0u) != 0x8820u) {
        error = "Unexpected firmware signature in rtw8822b_fw.bin";
        return false;
    }
    const uint8_t memUsage = fw[0x18];
    const uint32_t dmemAddr = ReadLe32(&fw[0x20]) & ~0x80000000u;
    const uint32_t dmemSize = ReadLe32(&fw[0x24]) + kFwChksumSize;
    const uint32_t imemSize = ReadLe32(&fw[0x30]) + kFwChksumSize;
    const uint32_t ememSize = (memUsage & (1u << 4)) ? (ReadLe32(&fw[0x34]) + kFwChksumSize) : 0;
    const uint32_t ememAddr = ReadLe32(&fw[0x38]) & ~0x80000000u;
    const uint32_t imemAddr = ReadLe32(&fw[0x3C]) & ~0x80000000u;

    if (kFwHdrSize + dmemSize + imemSize + ememSize != fw.size()) {
        error = "rtw8822b_fw.bin section sizes do not match file length";
        return false;
    }

    // Disable WLAN CPU
    Write8Clr(REG_SYS_FUNC_EN + 1, 0x04);
    Write8Clr(REG_RSV_CTRL + 1, 0x01);

    // Backup 6 registers as in rtw88 mac.c
    const uint8_t  bckPqMap = Read8(REG_TXDMA_PQ_MAP + 1);
    const uint8_t  bckCr    = Read8(REG_CR);
    const uint16_t bckFifo1 = Read16(REG_FIFOPAGE_INFO_1);
    const uint32_t bckRqpn2 = Read32(REG_RQPN_CTRL_2) | 0x80000000u;
    const uint8_t  bckBcn   = Read8(REG_BCN_CTRL);

    Write8(REG_TXDMA_PQ_MAP + 1, uint8_t(3u << 6)); // HIQ -> HIGH
    Write8(REG_CR, 0x05);                           // HCI_TXDMA_EN | TXDMA_EN
    Write32(REG_H2CQ_CSR, 0x80000000u);
    Write16(REG_FIFOPAGE_INFO_1, 0x200);
    Write32(REG_RQPN_CTRL_2, bckRqpn2);
    Write8(REG_BCN_CTRL, uint8_t((bckBcn & ~0x08u) | 0x10u));

    // Reset platform clock
    Write8Clr(REG_CPU_DMEM_CON + 2, 0x01);
    Write8Clr(REG_SYS_CLK_CTRL + 1, 0x40);
    Write8Set(REG_CPU_DMEM_CON + 2, 0x01);
    Write8Set(REG_SYS_CLK_CTRL + 1, 0x40);

    uint16_t fwCtrl = uint16_t((Read16(REG_MCUFW_CTRL) & 0x3800u) | 0x0001u); // MCUFWDL_EN
    Write16(REG_MCUFW_CTRL, fwCtrl);

    auto dlSection = [&](const uint8_t* ptr, uint32_t dst, uint32_t sz) -> bool {
        Write32Set(REG_DDMA_CH0CTRL, 1u << 25); // RESET_CHKSUM_STS
        uint32_t off = 0;
        bool first = true;
        while (off < sz) {
            const uint32_t chunk = std::min<uint32_t>(0x1000u, sz - off);
            if (!WriteRsvdPage(0, ptr + off, chunk)) {
                std::fprintf(stderr, "[RTW8822BU] dlSection dst=0x%x off=0x%x WriteRsvdPage failed\n", dst, off);
                return false;
            }
            if (!IddmaDownload(OCPBASE_TXBUF_88XX + kTxDescSize, dst + off, chunk, first)) {
                std::fprintf(stderr, "[RTW8822BU] dlSection dst=0x%x off=0x%x IDDMA failed ctrl=0x%08x\n", dst, off, Read32(REG_DDMA_CH0CTRL));
                return false;
            }
            first = false;
            off += chunk;
        }
        const uint32_t ddmaSt = Read32(REG_DDMA_CH0CTRL);
        const bool bad = (ddmaSt & (1u << 27)) != 0; // BIT_DDMACH0_CHKSUM_STS
        if (bad) std::fprintf(stderr, "[RTW8822BU] dlSection dst=0x%x sz=%u BAD CHECKSUM ddma=0x%08x\n", dst, sz, ddmaSt);
        uint8_t c8 = Read8(REG_MCUFW_CTRL);
        if (dst < OCPBASE_DMEM_88XX) {
            c8 |= (1u << 3); // BIT_IMEM_DW_OK
            if (!bad) c8 |= (1u << 4); else c8 &= ~(1u << 4); // BIT_IMEM_CHKSUM_OK
        } else {
            c8 |= (1u << 5); // BIT_DMEM_DW_OK
            if (!bad) c8 |= (1u << 6); else c8 &= ~(1u << 6); // BIT_DMEM_CHKSUM_OK
        }
        Write8(REG_MCUFW_CTRL, c8);
        return !bad;
    };

    const uint8_t* p = fw.data() + kFwHdrSize;
    bool ok = dlSection(p, dmemAddr, dmemSize);
    if (ok) ok = dlSection(p + dmemSize, imemAddr, imemSize);
    if (ok && ememSize) ok = dlSection(p + dmemSize + imemSize, ememAddr, ememSize);

    // Restore 6 registers
    Write8(REG_TXDMA_PQ_MAP + 1, bckPqMap);
    Write8(REG_CR, bckCr);
    Write32(REG_H2CQ_CSR, 0x80000000u);
    Write16(REG_FIFOPAGE_INFO_1, bckFifo1);
    Write32(REG_RQPN_CTRL_2, bckRqpn2);
    Write8(REG_BCN_CTRL, bckBcn);

    if (!ok) {
        Write8Clr(REG_MCUFW_CTRL, 0x01);
        Write8Set(REG_SYS_FUNC_EN + 1, 0x04);
        error = "RTL8822BU firmware checksum or DMA upload failed";
        return false;
    }

    Write32(REG_TXDMA_STATUS, 0x00000004u); // BTI_PAGE_OVF (BIT(2))
    fwCtrl = Read16(REG_MCUFW_CTRL);
    if ((fwCtrl & 0x0050u) == 0x0050u) {
        fwCtrl = uint16_t((fwCtrl | (1u << 14)) & ~0x0001u); // BIT_FW_DW_RDY, clear BIT_MCUFWDL_EN
        Write16(REG_MCUFW_CTRL, fwCtrl);
    }

    // Enable WLAN CPU
    Write8Set(REG_RSV_CTRL + 1, 0x01);
    Write8Set(REG_SYS_FUNC_EN + 1, 0x04);

    // Wait for FW_READY (0xC078 = BIT_FW_INIT_RDY | BIT_FW_DW_RDY | DMEM/IMEM DW+CHKSUM OK)
    bool ready = false;
    for (int i = 0; i < 1000; i++) {
        uint16_t st = Read16(REG_MCUFW_CTRL);
        if ((st & 0xC078u) == 0xC078u) { ready = true; break; }
        SleepMs(1);
    }
    if (!ready) {
        std::fprintf(stderr, "[RTW8822BU] FW_READY timeout, REG_MCUFW_CTRL=0x%04x\n", Read16(REG_MCUFW_CTRL));
        error = "RTL8822BU firmware did not reach FW_READY";
        return false;
    }
    std::printf("[RTW8822BU] Firmware loaded OK (v%u.%u, REG_MCUFW_CTRL=0x%04x)\n",
                uint16_t(fw[4] | (fw[5] << 8)), fw[6], Read16(REG_MCUFW_CTRL));
    return true;
}

bool Rtw8822buDevice::MacInit() {
    // 1. TXDMA queue mapping for 3 Bulk-OUT endpoints (VO/VI=NORMAL(2), BE/BK=LOW(1), MG/HI=HIGH(3))
    uint16_t pqMap = 0;
    if (numOutPipes_ == 2) {
        pqMap = uint16_t((3u << 14) | (3u << 12) | (3u << 10) | (2u << 8) | (2u << 6) | (2u << 4));
    } else {
        // 3 or 4 endpoints: HI=3, MG=3, BK=1, BE=1, VI=2, VO=2
        pqMap = uint16_t((3u << 14) | (3u << 12) | (1u << 10) | (1u << 8) | (2u << 6) | (2u << 4));
    }
    Write16(REG_TXDMA_PQ_MAP, pqMap);
    Write8(REG_CR, 0);
    Write8(REG_CR, 0xFF); // MAC_TRX_ENABLE
    Write32(REG_H2CQ_CSR, 0x80000000u);
    Write8Set(REG_TXDMA_PQ_MAP, 0x01); // BIT_RXDMA_ARBBW_EN (BIT(0))

    // 2. Priority queue & FIFO pages (2048 total TX pages; reserve 48 pages at top for FW/H2C/beacon)
    const uint16_t txffPages = kTxffSize / kTxPageSize; // 2048
    const uint16_t rsvdPages = 8 + 24 + 8 + 8 + 4;      // 52
    rsvdBoundary_ = uint16_t(txffPages - rsvdPages);    // 1996
    const uint16_t pgH = 64, pgN = 64, pgL = (numOutPipes_ >= 3 ? 64 : 0), pgE = 0, pgGap = 1;
    const uint16_t pgPub = uint16_t(rsvdBoundary_ - (pgH + pgN + pgL + pgE + pgGap));

    Write16(REG_FIFOPAGE_INFO_1, pgH);
    Write16(REG_FIFOPAGE_INFO_2, pgL);
    Write16(REG_FIFOPAGE_INFO_3, pgN);
    Write16(REG_FIFOPAGE_INFO_4, pgE);
    Write16(REG_FIFOPAGE_INFO_5, pgPub);
    Write32Set(REG_RQPN_CTRL_2, 0x80000000u); // LD_RQPN

    Write16(REG_FIFOPAGE_CTRL_2, rsvdBoundary_);
    Write8Set(REG_FWHW_TXQ_CTRL + 2, 0x80); // BIT_EN_WR_FREE_TAIL >> 16

    Write16(REG_BCNQ_BDNY_V1, rsvdBoundary_);
    Write16(REG_FIFOPAGE_CTRL_2 + 2, rsvdBoundary_);
    Write16(REG_BCNQ1_BDNY_V1, rsvdBoundary_);
    // RTL8822B (WCPU 3081) uses 32-bit REG_RXFF_BNDY (0x011C) = rxff_size - C2H_PKT_BUF(256) - 1
    Write32(REG_RXFF_BNDY, 24576u - 256u - 1u);

    // USB TX aggregation descriptor limit & drop-data enable
    Write8(REG_AUTO_LLT_V1, uint8_t((Read8(REG_AUTO_LLT_V1) & 0x0Fu) | (3u << 4)));
    Write8(REG_AUTO_LLT_V1 + 3, 3u);
    Write8Set(REG_TXDMA_OFFSET_CHK + 1, 0x02);

    // Init LLT table
    Write8Set(REG_AUTO_LLT_V1, 0x01);
    for (int i = 0; i < 1000; i++) {
        if ((Read8(REG_AUTO_LLT_V1) & 1u) == 0) break;
        SleepUs(50);
    }
    Write8(REG_CR + 3, 0);

    // Init H2C queue (byte addresses in TX FIFO, matching rtw88 init_h2c)
    const uint32_t h2cqAddr = uint32_t(txffPages - 4 - 8) << 7; // 128-byte pages -> byte offset
    const uint32_t h2cqSize = 8u << 7;                          // 1024 bytes
    Write32(REG_H2C_HEAD, (Read32(REG_H2C_HEAD) & 0xFFFC0000u) | h2cqAddr);
    Write32(REG_H2C_READ_ADDR, (Read32(REG_H2C_READ_ADDR) & 0xFFFC0000u) | h2cqAddr);
    Write32(REG_H2C_TAIL, (Read32(REG_H2C_TAIL) & 0xFFFC0000u) | (h2cqAddr + h2cqSize));
    Write8(REG_H2C_INFO, uint8_t((Read8(REG_H2C_INFO) & 0xFCu) | 0x01u));
    Write8(REG_H2C_INFO, uint8_t((Read8(REG_H2C_INFO) & 0xFBu) | 0x04u));
    Write8(REG_TXDMA_OFFSET_CHK + 1, uint8_t((Read8(REG_TXDMA_OFFSET_CHK + 1) & 0x7Fu) | 0x80u));

    // 3. RTL8822B MAC protocol & EDCA config (from rtw8822b_mac_init)
    Write8Clr(REG_SW_AMPDU_BURST_MODE, 0x04);
    Write8(REG_AMPDU_MAX_TIME_V1, 0x70);
    Write8Set(REG_TX_HANG_CTRL, 0x02);
    Write32(REG_PROT_MODE_CTRL, 0x202008FFu);
    Write16(REG_BAR_MODE_CTRL + 2, 0x0801u);
    Write8(REG_FAST_EDCA_VOVI, 0x06);
    Write8(REG_FAST_EDCA_VOVI + 2, 0x06);
    Write8(REG_FAST_EDCA_BEBK, 0x06);
    Write8(REG_FAST_EDCA_BEBK + 2, 0x06);

    Write8Clr(REG_TIMER0_SRC_SEL, 0x01);
    Write16(REG_TXPAUSE, 0x0000);
    Write8(REG_SLOT, 0x09);
    Write8(REG_PIFS, 0x19);
    Write32(REG_SIFS, 0x10100E0Au);
    Write32(REG_EDCA_VO_PARAM, 0x002F3217u);
    Write32(REG_EDCA_VI_PARAM, 0x005E4322u);
    Write32(REG_EDCA_BE_PARAM, 0x00005EA4u);
    Write32(REG_EDCA_BK_PARAM, 0x0000A44Fu);
    Write32(REG_RD_NAV_NXT, 0x001B0005u);
    Write16(REG_RXTSF_OFFSET_CCK, 0x3030u);

    // Enable TSF & beacon function
    Write8Set(REG_BCN_CTRL, 0x08); // BIT_EN_BCN_FUNCTION
    Write32(REG_TBTT_PROHIBIT, 0x00006404u);
    Write8(REG_DRVERLYINT, 0x04);
    Write8(REG_BCNDMATIM, 0x02);
    Write16(REG_BCN_INTERVAL, 100); // 100 TU = 102.4 ms
    Write8Clr(REG_TX_PTCL_CTRL + 1, 0x10);

    // WMAC RX filters & RCR: accept mgmt, data, probe req, broadcast, multicast, unicast + PHY status
    Write16(REG_RXFLTMAP0, 0xFFFF);
    Write16(REG_RXFLTMAP1, 0x0FFF);
    Write16(REG_RXFLTMAP2, 0xFFFF);
    // RCR: APM|AM|AB|AAP(promisc for SoftAP)|APP_PHYSTS|APP_MIC|APP_ICV|HTC_LOC_CTRL|ADF|ACF|AMF
    Write32(REG_RCR, 0xE400220Fu);
    Write8(REG_RX_PKT_LIMIT, 12288 >> 9);
    Write8(REG_TCR + 2, 0x30);
    Write8(REG_TCR + 1, 0x30);
    Write32(REG_WMAC_OPTION_FUNCTION + 8, 0xB0810041u);
    Write8(REG_WMAC_OPTION_FUNCTION + 4, 0x98);
    Write8Set(REG_SND_PTCL_CTRL, 0x08);

    // Disable hardware CAM encryption so our userspace SoftAP handles Nintendo WPA2-CCMP cleanly
    Write16(REG_SECCFG, 0x0000);

    // Driver info (PHY status = 4 * 8 = 32 bytes)
    Write8(REG_RX_DRVINFO_SZ, 4);
    Write8(REG_TRXFF_BNDY + 1, uint8_t((Read8(REG_TRXFF_BNDY + 1) & 0xF0u) | 0x0Fu));
    Write32Set(REG_RCR, 1u << 28); // BIT_APP_PHYSTS
    Write32Clr(REG_WMAC_OPTION_FUNCTION + 4, (1u << 8) | (1u << 9));

    // USB RX DMA burst length & minimal aggregation timeout (low latency!)
    uint8_t rxdma = 0x0E; // BIT_DMA_BURST_CNT (0x0C) | BIT_DMA_MODE (0x02)
    if (usb_.Speed() == UsbSpeed::Super) rxdma |= (0u << 4);
    else if (usb_.Speed() == UsbSpeed::High) rxdma |= (1u << 4);
    else rxdma |= (2u << 4);
    Write8(REG_RXDMA_MODE, rxdma);
    Write16(REG_TXDMA_OFFSET_CHK, uint16_t(Read16(REG_TXDMA_OFFSET_CHK) | (1u << 9))); // BIT_DROP_DATA_EN

    // Keep RX aggregation minimal (timeout=1, size=0) for ultra-low GamePad HID latency!
    Write8Set(REG_TXDMA_PQ_MAP, 0x04); // BIT_RXDMA_AGG_EN (BIT(2))
    Write8Clr(REG_RXDMA_AGG_PG_TH + 3, 0x80);
    Write16(REG_RXDMA_AGG_PG_TH, 0x0100u); // size=0, timeout=1
    return true;
}

void Rtw8822buDevice::ParseCondTable(const uint32_t* tbl, size_t count, int kind, uint8_t rfPath) {
    // kind: 0=MAC, 1=BB, 2=AGC, 3=RF
    // Condition word matches struct rtw_phy_cond (little-endian):
    //   rfe[7:0], intf[11:8], pkg[15:12], plat[19:16], intf_rsvd[23:20], cut[27:24], branch[29:28], neg[30], pos[31]
    const uint8_t drvIntf = 0x02; // INTF_USB
    const uint8_t drvCut  = cutVersion_ ? cutVersion_ : 15u;
    const uint8_t drvPkg  = pkgType_ ? pkgType_ : 15u;
    uint32_t posCond = 0;
    bool isMatched = true, isSkipped = false;

    auto checkPos = [&](uint32_t c) -> bool {
        uint8_t cRfe  = uint8_t(c & 0xFFu);
        uint8_t cIntf = uint8_t((c >> 8) & 0x0Fu);
        uint8_t cPkg  = uint8_t((c >> 12) & 0x0Fu);
        uint8_t cCut  = uint8_t((c >> 24) & 0x0Fu);
        if (cCut  && cCut  != drvCut)     return false;
        if (cPkg  && cPkg  != drvPkg)     return false;
        if (cIntf && cIntf != drvIntf)    return false;
        if (cRfe  != rfeOption_)          return false;
        return true;
    };

    for (size_t i = 0; i + 1 < count; i += 2) {
        const uint32_t w0 = tbl[i];
        const uint32_t w1 = tbl[i + 1];
        const bool pos = (w0 >> 31) != 0;
        const bool neg = ((w0 >> 30) & 1u) != 0;
        const uint32_t branch = (w0 >> 28) & 3u;
        if (pos) {
            if (branch == 3) { isMatched = true; isSkipped = false; }       // ENDIF
            else if (branch == 2) { isMatched = !isSkipped; }               // ELSE
            else { posCond = w0; }                                          // IF / ELIF
        } else if (neg) {
            if (!isSkipped) {
                if (checkPos(posCond)) { isMatched = true; isSkipped = true; }
                else { isMatched = false; isSkipped = false; }
            } else {
                isMatched = false;
            }
        } else if (isMatched) {
            const uint32_t addr = w0;
            const uint32_t data = w1;
            if (kind == 0) {
                Write8(uint16_t(addr), uint8_t(data));
            } else if (kind == 1) {
                if (addr == 0xFE) SleepMs(50);
                else if (addr == 0xFD) SleepMs(5);
                else if (addr == 0xFC) SleepMs(1);
                else if (addr == 0xFB) SleepUs(50);
                else if (addr == 0xFA) SleepUs(5);
                else if (addr == 0xF9) SleepUs(1);
                else Write32(uint16_t(addr), data);
            } else if (kind == 2) {
                Write32(uint16_t(addr), data);
            } else if (kind == 3) {
                if (addr == 0xFFE) SleepMs(50);
                else if (addr == 0xFE) SleepUs(100);
                else {
                    WriteRf(rfPath, uint8_t(addr), 0xFFFFFu, data);
                    SleepUs(1);
                }
            }
        }
    }
}

void Rtw8822buDevice::PhyLoadTables() {
    using namespace rtw8822b_tables;
    // MAC table (flat pairs, no cond headers)
    for (size_t i = 0; i + 1 < kMacTableSize; i += 2) {
        Write8(uint16_t(kMacTable[i]), uint8_t(kMacTable[i + 1]));
    }
    ParseCondTable(kBbTable, kBbTableSize, 1, 0);
    ParseCondTable(kAgcTable, kAgcTableSize, 2, 0);
    ParseCondTable(kRfATable, kRfATableSize, 3, 0);
    ParseCondTable(kRfBTable, kRfBTableSize, 3, 1);
}

void Rtw8822buDevice::ConfigTrxMode(uint8_t txPath, uint8_t rxPath) {
    constexpr uint8_t BB_PATH_A = 1, BB_PATH_B = 2;
    Write32Mask(REG_AGCTR_A, 0xFFFFu, ((txPath | rxPath) & BB_PATH_A) ? 0x3231 : 0x1111);
    Write32Mask(REG_AGCTR_B, 0xFFFFu, ((txPath | rxPath) & BB_PATH_B) ? 0x3231 : 0x1111);
    Write32Mask(REG_CDDTXP, (1u << 19) | (1u << 18), 0x3);
    Write32Mask(REG_TXPSEL, (1u << 29) | (1u << 28), 0x1);
    Write32Mask(REG_TXPSEL, (1u << 30), 0x1);
    if (txPath & BB_PATH_A) {
        Write32Mask(REG_CDDTXP, 0xFFF00000u, 0x001);
        Write32Mask(REG_ADCINI, 0xF0000000u, 0x8);
    } else if (txPath & BB_PATH_B) {
        Write32Mask(REG_CDDTXP, 0xFFF00000u, 0x002);
        Write32Mask(REG_ADCINI, 0xF0000000u, 0x4);
    }
    Write32Mask(REG_TXPSEL1, 0xFFF0u, (txPath == BB_PATH_A || txPath == BB_PATH_B) ? 0x01 : 0x43);
    Write32Mask(REG_TXPSEL, 0xFFu, uint32_t((txPath << 4) | txPath));
    Write32Mask(REG_RXDESC, (1u << 22), 0x0);
    Write32Mask(REG_RXDESC, (1u << 18), 0x0);
    Write32Mask(REG_ADCINI, 0x0F000000u, (rxPath & BB_PATH_A) ? 0x0 : 0x5);
    Write32Mask(REG_RXPSEL, 0xFFu, uint32_t((rxPath << 4) | rxPath));
    const uint32_t twoRx = (rxPath == BB_PATH_A || rxPath == BB_PATH_B) ? 0u : 1u;
    Write32Mask(REG_ANTWT, (1u << 16), twoRx);
    Write32Mask(REG_HTSTFWT, (1u << 28), twoRx);
    Write32Mask(REG_MRC, (1u << 23), twoRx);

    // Initialize RF mode table (from rtw8822b_config_trx_mode)
    for (int tries = 0; tries < 100; tries++) {
        WriteRf(0, 0xEF, 0xFFFFFu, 0x80000u);
        WriteRf(0, 0x33, 0xFFFFFu, 0x00001u);
        SleepUs(2);
        if (ReadRf(0, 0x33, 0xFFFFFu) == 0x00001u) break;
    }
    WriteRf(0, 0xEF, 0xFFFFFu, 0x80000u);
    WriteRf(0, 0x33, 0xFFFFFu, 0x00001u);
    WriteRf(0, 0x3E, 0xFFFFFu, 0x00034u);
    WriteRf(0, 0x3F, 0xFFFFFu, 0x4080Cu);
    WriteRf(0, 0xEF, 0xFFFFFu, 0x00000u);
    WriteRf(0, 0xEF, 0xFFFFFu, 0x00000u);
}

void Rtw8822buDevice::PhyInit() {
    Write8Set(REG_SYS_FUNC_EN, 0x03);     // BB_RSTB | BB_GLB_RST
    Write8Set(REG_RF_CTRL, 0x07);         // RF_EN | RF_RSTB | RF_SDM_RSTB
    Write32Set(REG_WLRF1, 0x07000000u);   // BIT_WLRF1_BBRF_EN (bits 24..26)

    Write32Clr(REG_RXPSEL, 0x30000000u);  // BIT_RX_PSEL_RST = BIT(28) | BIT(29) (CCK + OFDM)
    PhyLoadTables();

    const uint8_t xtal = crystalCap_ & 0x3Fu;
    Write32Mask(0x0024, 0x7E000000u, xtal);
    Write32Mask(0x0028, 0x0000007Eu, xtal);

    Write32Set(REG_RXPSEL, 0x30000000u);  // Enable CCK + OFDM baseband!
    ConfigTrxMode(3, 3); // 2T2R (Path A + B)

    // RFE pin mux init
    Write32Mask(0x0064, (1u << 29) | (1u << 28), 0x3);
    Write32Mask(0x004C, (1u << 26) | (1u << 25), 0x0);
    Write32Mask(0x0040, (1u << 2), 0x1);
    Write32Mask(0x1990, 0x3Fu, 0x30);
    Write32Mask(0x1990, (1u << 11) | (1u << 10), 0x3);
    Write32Mask(0x0974, 0x3Fu, 0x3F);
    // Route RF front-end DPDT antenna switch to Wi-Fi & disable LTECOEX (from rtw8822b_coex_cfg_*)
    Write8Clr(REG_LED_CFG + 2, 0x80);        // BIT_DPDT_SEL_EN = 0
    Write8Set(REG_LED_CFG + 3, 0x01);        // BIT_DPDT_WL_SEL = 1
    Write8(0x0CB4, 0x77);                    // REG_RFE_CTRL8 = 0x77
    Write8(0x0974, 0xFF);                    // REG_RFE_CTRL_E = 0xFF
    Write8Clr(0x1991, 0x03);                 // REG_RFESEL_CTRL + 1 bits[1:0] = 0
    Write8Clr(0x0CBE, 0x08);                 // REG_RFE_INV16 BIT_RFE_BUF_EN = 0

    // Disable LTECOEX and grant Wi-Fi full RF TRX (indirect regs 0x38, 0xA0, 0xA4 via 0x1700/0x1704)
    auto lteWrite = [&](uint16_t addr, uint32_t mask, uint32_t val) {
        auto waitReady = [&]() {
            for (int i = 0; i < 200; i++) {
                if (Read32(REG_LTECOEX_CTRL) & (1u << 29)) return true;
                SleepUs(50);
            }
            return false;
        };
        if (!waitReady()) return;
        Write32(REG_LTECOEX_CTRL, 0x800F0000u | addr); // read
        if (!waitReady()) return;
        uint32_t cur = Read32(REG_LTECOEX_READ_DATA);
        cur = (cur & ~mask) | ((val << MaskShift(mask)) & mask);
        Write32(REG_LTECOEX_WRITE_DATA, cur);
        Write32(REG_LTECOEX_CTRL, 0xC00F0000u | addr); // write
        waitReady();
    };
    lteWrite(0x38, 1u << 7, 0);
    lteWrite(0xA0, 0xFFFFu, 0xFFFFu);
    lteWrite(0xA4, 0xFFFFu, 0xFFFFu);
}

void Rtw8822buDevice::SetTxPower(uint8_t channel) {
    (void)channel;
    const uint16_t baseRegs[2] = {0x1D00, 0x1D80};
    for (int path = 0; path < 2; path++) {
        uint8_t pwr = std::clamp<uint8_t>(txPwr5gBase_[path], 0x18, 0x36);
        uint32_t packed = uint32_t(pwr) | (uint32_t(pwr) << 8) | (uint32_t(pwr) << 16) | (uint32_t(pwr) << 24);
        // Write TXAGC index for CCK, OFDM, HT 1SS/2SS, VHT 1SS/2SS (rates 0x00..0x3F)
        for (uint16_t off = 0; off < 0x40; off += 4) {
            Write32(uint16_t(baseRegs[path] + off), packed);
        }
    }
}

void Rtw8822buDevice::SetChannelBb(uint8_t channel, uint8_t bw, uint8_t priIdx) {
    const bool is5g = channel > 14;
    if (!is5g) {
        Write32Mask(REG_RXPSEL, (1u << 28), 0x1);
        Write32Mask(REG_CCK_CHECK, (1u << 7), 0x0);
        Write32Mask(REG_ENTXCCK, (1u << 18), 0x0);
        Write32Mask(REG_RXCCAMSK, 0x0000FC00u, 15);
        Write32Mask(REG_ACGG2TBL, 0x1Fu, 0x0);
        Write32Mask(REG_CLKTRK, 0x1FFE0000u, 0x96A);
        Write32(REG_TXSF2, channel == 14 ? 0x00006577u : 0x384F6577u);
        Write32Mask(REG_TXSF6, 0xFFFFu, channel == 14 ? 0x0000u : 0x1525u);
        Write32Mask(REG_RFEINV, 0x300u, 0x2);
    } else {
        Write32Mask(REG_ENTXCCK, (1u << 18), 0x1);
        Write32Mask(REG_CCK_CHECK, (1u << 7), 0x1);
        Write32Mask(REG_RXPSEL, (1u << 28), 0x0);
        Write32Mask(REG_RXCCAMSK, 0x0000FC00u, 34);

        if (channel <= 64)       Write32Mask(REG_ACGG2TBL, 0x1Fu, 0x1);
        else if (channel <= 144) Write32Mask(REG_ACGG2TBL, 0x1Fu, 0x2);
        else                     Write32Mask(REG_ACGG2TBL, 0x1Fu, 0x3);

        if (channel <= 48)       Write32Mask(REG_CLKTRK, 0x1FFE0000u, 0x494);
        else if (channel <= 64)  Write32Mask(REG_CLKTRK, 0x1FFE0000u, 0x453);
        else if (channel <= 116) Write32Mask(REG_CLKTRK, 0x1FFE0000u, 0x452);
        else                     Write32Mask(REG_CLKTRK, 0x1FFE0000u, 0x412);

        Write32Mask(REG_RFEINV, 0x300u, 0x1);
    }

    if (bw == 1) { // 40 MHz (RTW_SC_20_UPPER=1, RTW_SC_20_LOWER=2)
        if (priIdx == 1) Write32Set(REG_RXSB, 1u << 4);
        else             Write32Clr(REG_RXSB, 1u << 4);
        uint32_t v = Read32(REG_ADCCLK);
        v = (v & 0xFF3FF300u) | (uint32_t(priIdx & 0xFu) << 2) | 1u;
        Write32(REG_ADCCLK, v);
        Write32Mask(REG_ADC160, 1u << 30, 0x1);
    } else { // 20 MHz
        uint32_t v = Read32(REG_ADCCLK);
        v = (v & 0xFFCFFC00u) | 0u;
        Write32(REG_ADCCLK, v);
        Write32Mask(REG_ADC160, 1u << 30, 0x1);
    }
}

void Rtw8822buDevice::SetChannelMac(uint8_t channel, uint8_t bw, uint8_t priIdx) {
    Write8(REG_DATA_SC, uint8_t(priIdx & 0x0Fu));
    uint32_t v = Read32(REG_WMAC_TRXPTCL_CTL) & ~0x000000C0u;
    if (bw == 1) v |= 0x00000040u; // RFMOD_40M
    Write32(REG_WMAC_TRXPTCL_CTL, v);

    Write32Mask(REG_AFE_CTRL1, 0x00300000u, 0); // 80M MAC clock
    Write8(REG_USTIME_TSF, 80);
    Write8(REG_USTIME_EDCA, 80);

    uint8_t cck = Read8(REG_CCK_CHECK) & ~0x80u;
    if (channel > 14) cck |= 0x80u;
    Write8(REG_CCK_CHECK, cck);
}

void Rtw8822buDevice::SetChannelRf(uint8_t channel, uint8_t bw) {
    static const uint8_t lowBand[15] = {0x7, 0x6, 0x6, 0x5, 0x0, 0x0, 0x7, 0xFF, 0x6, 0x5, 0x0, 0x0, 0x7, 0x6, 0x6};
    static const uint8_t midBand[23] = {0x6, 0x5, 0x0, 0x0, 0x7, 0x6, 0x6, 0xFF, 0x0, 0x0, 0x7, 0x6, 0x6, 0x5, 0x0, 0xFF, 0x7, 0x6, 0x6, 0x5, 0x0, 0x0, 0x7};
    static const uint8_t hiBand[15]  = {0x5, 0x5, 0x0, 0x7, 0x7, 0x6, 0x5, 0xFF, 0x0, 0x7, 0x7, 0x6, 0x5, 0x5, 0x0};

    uint32_t rf18 = ReadRf(0, 0x18, 0xFFFFFu);
    rf18 &= ~((1u << 16) | (1u << 9) | (1u << 8) | 0xFFu | (1u << 18) | (1u << 17) | (1u << 11) | (1u << 10));
    if (channel > 14) rf18 |= (1u << 16) | (1u << 8);
    rf18 |= channel;
    if (channel > 144)     rf18 |= (1u << 18);
    else if (channel >= 80) rf18 |= (1u << 17);

    if (bw == 1) rf18 |= (1u << 11);                  // BW_40M
    else         rf18 |= (1u << 11) | (1u << 10);     // BW_20M

    uint32_t rfBe = 0;
    if (channel >= 36 && channel <= 64)       rfBe = lowBand[(channel - 36) >> 1];
    else if (channel >= 100 && channel <= 144) rfBe = midBand[(channel - 100) >> 1];
    else if (channel >= 149 && channel <= 177) rfBe = hiBand[(channel - 149) >> 1];

    WriteRf(0, 0xBE, (1u << 17) | (1u << 16) | (1u << 15), rfBe);
    WriteRf(0, 0xDF, (1u << 18), channel == 144 ? 1u : 0u);
    WriteRf(0, 0x18, 0xFFFFFu, rf18);
    WriteRf(1, 0x18, 0xFFFFFu, rf18);
    WriteRf(0, 0xB8, (1u << 19), 0);
    WriteRf(0, 0xB8, (1u << 19), 1);
}

void Rtw8822buDevice::SetChannelRxDfir(uint8_t bw) {
    if (bw == 1) {
        Write32Mask(REG_ACBB0, (1u << 29) | (1u << 28), 0x1);
        Write32Mask(REG_ACBBRXFIR, (1u << 29) | (1u << 28), 0x0);
        Write32sMask(REG_TXDFIR, (1u << 31), 0x0);
    } else {
        Write32Mask(REG_ACBB0, (1u << 29) | (1u << 28), 0x2);
        Write32Mask(REG_ACBBRXFIR, (1u << 29) | (1u << 28), 0x2);
        Write32sMask(REG_TXDFIR, (1u << 31), 0x1);
    }
}

void Rtw8822buDevice::ToggleIgi() {
    uint32_t igi = Read32Mask(REG_RXIGI_A, 0x7Fu);
    if (igi >= 2) {
        Write32Mask(REG_RXIGI_A, 0x7Fu, igi - 2);
        Write32Mask(REG_RXIGI_A, 0x7Fu, igi);
        Write32Mask(REG_RXIGI_B, 0x7Fu, igi - 2);
        Write32Mask(REG_RXIGI_B, 0x7Fu, igi);
    }
    Write32Mask(REG_RXPSEL, 0xFFu, 0x00);
    Write32Mask(REG_RXPSEL, 0xFFu, 0x33);
}

void Rtw8822buDevice::SetChannelCca(uint8_t channel, uint8_t bw) {
    (void)bw;
    const bool isEfem = (rfeOption_ == 2 && channel > 14);
    uint32_t r82c = isEfem ? 0x75B76010u : 0x75DA8010u;
    uint32_t r830 = isEfem ? 0x79A0EAAAu : (rfeOption_ == 5 ? 0x79A0EA28u : 0x79A0EAAAu);
    uint32_t r838 = isEfem ? 0x87766431u : 0x86666361u;
    Write32(REG_CCASEL, r82c);
    Write32(REG_PDMFTH, r830);
    Write32(REG_CCA2ND, r838);
}

void Rtw8822buDevice::SetChannelRfe(uint8_t channel) {
    const bool is5g = channel > 14;
    if (rfeOption_ == 2) {
        Write32sMask(REG_RFESEL0, 0xFFFFFFu, is5g ? 0x177517u : 0x705770u);
        Write32sMask(REG_RFESEL8, 0x0000FF00u, is5g ? 0x75u : 0x57u);
        Write32sMask(REG_RFECTL, is5g ? (1u << 5) : (1u << 4), 0);
        Write32sMask(REG_RFEINV, (1u << 11) | (1u << 10) | 0x3Fu, 0);
        Write32sMask(REG_TRSW, 0xFFFFu, 0xA501u);
    } else {
        Write32sMask(REG_RFESEL0, 0xFFFFFFu, is5g ? 0x477547u : 0x745774u);
        Write32sMask(REG_RFESEL8, 0x0000FF00u, is5g ? 0x75u : 0x57u);
        Write32sMask(REG_RFEINV, (1u << 11) | (1u << 10) | 0x3Fu, 0);
        Write32sMask(REG_TRSW, 0xFFFFu, is5g ? 0xA5A5u : 0xA501u);
    }
}

bool Rtw8822buDevice::SendH2cPacket(const uint8_t h2c[32]) {
    std::vector<uint8_t> pkt(kTxDescSize + 32, 0);
    // W0: txpktsize=32 | offset=0 | ls=0
    WriteLe32(pkt.data() + 0, 32u);
    // W1: QSEL=QSEL_H2C(19)
    WriteLe32(pkt.data() + 4, uint32_t(QSEL_H2C) << 8);
    FillTxDescChecksum(pkt.data());
    std::memcpy(pkt.data() + kTxDescSize, h2c, 32);
    const uint8_t pipe = PipeForQsel(QSEL_H2C);
    return usb_.BulkWrite(pipe, pkt.data(), uint32_t(pkt.size()), 200) == int(pkt.size());
}

void Rtw8822buDevice::SendFwInitInfo() {
    if (fwInitSent_) return;
    fwInitSent_ = true;
    // 1. H2C_PKT_GENERAL_INFO (0x0D)
    {
        uint8_t h2c[32] = {};
        WriteLe32(h2c + 0, 0x01u | (0xFFu << 8) | (0x0Du << 16));
        WriteLe32(h2c + 4, 12u | (uint32_t(h2cSeq_++) << 16));
        WriteLe32(h2c + 8, 8u << 16); // rsvd_fw_txbuf_addr - rsvd_boundary
        SendH2cPacket(h2c);
    }
    // 2. H2C_PKT_PHYDM_INFO (0x11): tells MCU RFE option, 2T2R, cut version, TX/RX antennas
    {
        uint8_t h2c[32] = {};
        WriteLe32(h2c + 0, 0x01u | (0xFFu << 8) | (0x11u << 16));
        WriteLe32(h2c + 4, 16u | (uint32_t(h2cSeq_++) << 16));
        const uint32_t w2 = uint32_t(rfeOption_) | (2u << 8) | (uint32_t(cutVersion_) << 16) |
                            (3u << 24) | (3u << 28); // FW_RF_2T2R=2, BB_PATH_AB=3
        WriteLe32(h2c + 8, w2);
        SendH2cPacket(h2c);
    }
    SleepMs(5);
}

void Rtw8822buDevice::DoIqk() {
    SendFwInitInfo();
    WriteRf(0, 0x08, 0xFFFFFu, 0x0); // Clear RF_DTXLOK before triggering IQK
    uint8_t h2c[32] = {};
    WriteLe32(h2c + 0, 0x01u | (0xFFu << 8) | (0x0Eu << 16)); // H2C_PKT_IQK (0x0E)
    WriteLe32(h2c + 4, 9u | (uint32_t(h2cSeq_++) << 16));
    WriteLe32(h2c + 8, 0u); // clear=0, segment_iqk=0
    if (!SendH2cPacket(h2c)) return;

    int loops = 0;
    bool done = false;
    for (; loops < 80; loops++) {
        if (ReadRf(0, 0x08, 0xFFFFFu) == 0xABCDEu) { done = true; break; }
        SleepMs(10);
    }
    WriteRf(0, 0x08, 0xFFFFFu, 0x0);
    const uint32_t failReg = Read32(0x1BF0);
    const uint8_t failMask = uint8_t(failReg & 0xFFu);
    const bool reload = ((failReg >> 16) & 1u) != 0;
    std::printf("[RTW8822BU] 5 GHz IQK %s in %d ms (fail_mask=0x%02x reload=%d)\n",
                done ? "OK" : "TIMEOUT", loops * 10, failMask, reload ? 1 : 0);
}

bool Rtw8822buDevice::SetChannel(uint8_t channel, uint8_t bwMhz) {
    if (!IsOpen()) return false;
    const uint8_t bw = (bwMhz == 40) ? 1 : 0;
    const uint8_t priIdx = (bw == 1) ? 2 : 0; // RTW_SC_20_LOWER=2 for 40MHz (e.g. ch36+ch40 -> center 38)
    const uint8_t center = (bw == 1) ? uint8_t(channel + 2) : channel;

    SetChannelBb(center, bw, priIdx);
    SetChannelMac(center, bw, priIdx);
    SetChannelRf(center, bw);
    SetChannelRxDfir(bw);
    ToggleIgi();
    SetChannelCca(center, bw);
    SetChannelRfe(center);
    SetTxPower(center);
    if (!iqkDone_ || channel != curChannel_ || bw != curBw_) {
        DoIqk();
        iqkDone_ = true;
    }

    curChannel_ = channel;
    curBw_ = bw;
    std::printf("[RTW8822BU] Tuned to %s channel %u (%u MHz)\n",
                channel > 14 ? "5 GHz" : "2.4 GHz", channel, bw == 1 ? 40 : 20);
    return true;
}

bool Rtw8822buDevice::SetBssid(const uint8_t bssid[6], const uint8_t ownMac[6], bool apMode) {
    if (!IsOpen()) return false;
    for (int i = 0; i < 6; i++) {
        Write8(uint16_t(REG_MACID + i), ownMac[i]);
        Write8(uint16_t(REG_BSSID + i), bssid[i]);
    }
    // Port 0 NET_TYPE: REG_CR+2 bits[1:0] -> 3 = AP, 0 = NO_LINK
    uint8_t cr2 = Read8(REG_CR + 2);
    cr2 = uint8_t((cr2 & ~0x03u) | (apMode ? 0x03u : 0x00u));
    Write8(REG_CR + 2, cr2);

    // Enable/disable hardware AP beacon engine & TSF master mode (from rtw88 mac80211.c):
    // In AP mode BIT_DIS_TSF_UDT (bit 4) MUST be SET so neighboring AP beacons never overwrite our TSF!
    uint8_t bcn = Read8(REG_BCN_CTRL);
    if (apMode) {
        Write16(REG_BCN_INTERVAL, 100);                 // 100 TU = 102.4 ms
        Write16(0x055A, 0x000Au);                       // REG_ATIMWND = ATIMWND_AP
        Write32Set(REG_TCR, (1u << 4) | (1u << 5));     // BIT_TCR_UPDATE_HGQMD | BIT_TCR_UPDATE_TIMIE
        Write8(0x05A8, 0);                              // REG_DTIM_COUNTER_ROOT (DTIM period 1 -> 0)
        Write16(REG_BCNQ_BDNY_V1, rsvdBoundary_);
        bcn = uint8_t(bcn | 0x08u | 0x10u);             // BIT_EN_BCN_FUNCTION | BIT_DIS_TSF_UDT
        Write8(REG_BCN_CTRL, bcn);
        Write32Set(REG_FWHW_TXQ_CTRL, 1u << 22);        // BIT_EN_BCNQ_DL (enable HW beacon TX)
    } else {
        Write32Clr(REG_FWHW_TXQ_CTRL, 1u << 22);        // Disable HW beacon TX
        bcn = uint8_t((bcn & ~0x08u) | 0x10u);          // Clear EN_BCN_FUNCTION, keep DIS_TSF_UDT
        Write8(REG_BCN_CTRL, bcn);
        Write32Clr(REG_TCR, (1u << 4) | (1u << 5));
    }
    return true;
}

uint64_t Rtw8822buDevice::ReadTsfUs() {
    if (!IsOpen()) return 0;
    // Read lo/hi/lo to guard against 32-bit wrap between USB reads
    uint32_t hi1 = Read32(REG_TSFTR + 4);
    uint32_t lo  = Read32(REG_TSFTR);
    uint32_t hi2 = Read32(REG_TSFTR + 4);
    if (hi2 != hi1 && lo < 0x80000000u) hi1 = hi2;
    return (uint64_t(hi1) << 32) | uint64_t(lo);
}

bool Rtw8822buDevice::UploadBeaconTemplate(const uint8_t* dot11Beacon, size_t len) {
    if (!IsOpen() || !dot11Beacon || len < 36 || len > 1024) return false;

    // Locate TIM IE (ID=0x05) so hardware can update DTIM count if needed (offset relative to frame body at byte 24)
    uint8_t timOff = 0;
    for (size_t p = 36; p + 2 <= len; ) {
        const uint8_t id = dot11Beacon[p], el = dot11Beacon[p + 1];
        if (p + 2 + el > len) break;
        if (id == 0x05 && p >= 24 && (p - 24) < 128) {
            timOff = uint8_t(p - 24);
            break;
        }
        p += 2 + el;
    }

    const uint8_t bckBcn = Read8(REG_BCN_CTRL);
    const uint8_t bckCr1 = Read8(REG_CR + 1);

    Write16(REG_FIFOPAGE_CTRL_2, uint16_t((rsvdBoundary_ & 0x0FFFu) | 0x8000u));
    Write8(REG_CR + 1, uint8_t(bckCr1 | 0x01u)); // BIT_ENSWBCN >> 8
    Write8(REG_BCN_CTRL, uint8_t((bckBcn & ~0x08u) | 0x10u));

    std::vector<uint8_t> pkt(kTxDescSize + len, 0);
    // Hardware Beacon TX descriptor (from rtw88 rtw_tx_rsvd_page_pkt_info_update):
    // W0: txpktsize | offset=48 | BMC=1 | LS=1 | DISQSELSEQ=1
    WriteLe32(pkt.data() + 0, uint32_t(len & 0xFFFFu) | (kTxDescSize << 16) | (1u << 24) | (1u << 26) | (1u << 31));
    // W1: QSEL_BEACON(16) | RATE_ID=7 (RTW_RATEID_G, 5 GHz OFDM)
    WriteLe32(pkt.data() + 4, (uint32_t(QSEL_BEACON) << 8) | (7u << 16));
    // W3: USE_RATE=1 | DISDATAFB=1
    WriteLe32(pkt.data() + 12, (1u << 8) | (1u << 10));
    // W4: DATARATE = DESC_RATE6M (5 GHz mandatory basic rate)
    WriteLe32(pkt.data() + 16, DESC_RATE6M);
    // W8: EN_HWSEQ=1 (hardware increments beacon sequence number & stamps exact TSF at air TX!)
    WriteLe32(pkt.data() + 32, 1u << 15);
    // W9: TIM_EN | TIM_OFFSET
    if (timOff > 0) WriteLe32(pkt.data() + 36, (1u << 7) | uint32_t(timOff & 0x7Fu));

    FillTxDescChecksum(pkt.data());
    std::memcpy(pkt.data() + kTxDescSize, dot11Beacon, len);

    const uint8_t pipe = PipeForQsel(QSEL_BEACON);
    const int wr = usb_.BulkWrite(pipe, pkt.data(), uint32_t(pkt.size()), 500);
    bool ok = (wr == int(pkt.size()));
    if (ok) {
        ok = false;
        for (int i = 0; i < 1000; i++) {
            if (Read16(REG_FIFOPAGE_CTRL_2) & 0x8000u) { ok = true; break; }
            SleepUs(50);
        }
    }

    Write16(REG_FIFOPAGE_CTRL_2, uint16_t((rsvdBoundary_ & 0x0FFFu) | 0x8000u));
    Write8(REG_BCN_CTRL, bckBcn);
    Write8(REG_CR + 1, bckCr1);
    if (ok) {
        Write32Set(REG_FWHW_TXQ_CTRL, 1u << 22); // Ensure BIT_EN_BCNQ_DL is enabled
    }
    return ok;
}

bool Rtw8822buDevice::TxFrame(const uint8_t* dot11, size_t len, RadioTxQueue queue,
                              bool noAck, bool highRate) {
    if (!IsOpen() || !dot11 || len < 16 || len > 2400) return false;

    uint8_t qsel = QSEL_TID0;
    switch (queue) {
        // Software-timed beacons transmit immediately over the air via QSEL_MGMT (QSEL_BEACON writes RSVD SRAM only)
        case RadioTxQueue::Beacon: qsel = QSEL_MGMT; break;
        case RadioTxQueue::Mgmt:   qsel = QSEL_MGMT; break;
        case RadioTxQueue::Vo:
            qsel = (len >= 26 && (dot11[0] & 0x8Cu) == 0x88u && (dot11[24] & 0x0Fu) == 7u)
                ? QSEL_TID7 : QSEL_TID6;
            break;
        case RadioTxQueue::Vi:     qsel = QSEL_TID4; break;
        case RadioTxQueue::Be:     qsel = QSEL_TID0; break;
        case RadioTxQueue::Bk:     qsel = QSEL_TID0; break;
    }

    const bool bmc = (dot11[4] & 0x01u) != 0; // Addr1 multicast/broadcast bit
    const bool isMgmt = (queue == RadioTxQueue::Beacon || queue == RadioTxQueue::Mgmt);
    const uint8_t rate = (isMgmt || bmc || (noAck && !highRate))
        ? DESC_RATE6M
        : (highRate ? (curBw_ == 1 ? DESC_RATEMCS3 : DESC_RATEMCS4) : DESC_RATE24M);
    // Use 5 GHz RATE_IDs (7 = RTW_RATEID_G legacy OFDM, 5 = RTW_RATEID_GN_N1SS 1SS HT+OFDM)
    // so hardware never falls back into 2.4 GHz CCK rates (RATE_ID 0).
    const uint8_t rateId = (highRate && !isMgmt && !bmc) ? 5u : 7u;
    const uint16_t seq = (len >= 24)
        ? uint16_t((uint16_t(dot11[22]) | (uint16_t(dot11[23]) << 8)) >> 4)
        : uint16_t(swSeq_.fetch_add(1, std::memory_order_relaxed) & 0x0FFFu);

    std::vector<uint8_t> pkt(kTxDescSize + len, 0);
    // W0: txpktsize[15:0] | offset[23:16]=48 | bmc/noAck[24] | LS[26]=1 | DISQSELSEQ[31]=1 (SW manages seq)
    uint32_t w0 = uint32_t(len & 0xFFFFu) | (kTxDescSize << 16) | (1u << 26) | (1u << 31);
    if (bmc || noAck) w0 |= (1u << 24);
    WriteLe32(pkt.data() + 0, w0);

    // W1: MACID[6:0]=0 | QSEL[12:8] | RATE_ID[20:16] | SEC_TYPE[23:22]=0 (SW CCMP)
    WriteLe32(pkt.data() + 4, (uint32_t(qsel & 0x1Fu) << 8) | (uint32_t(rateId & 0x1Fu) << 16));

    // W3: USE_RATE[8]=1 | DISDATAFB[10]=(noAck/bmc?1:0)
    uint32_t w3 = (1u << 8);
    if (noAck || bmc) w3 |= (1u << 10);
    WriteLe32(pkt.data() + 12, w3);

    // W4: DATARATE[6:0] | RTY_LMT_EN[17] | DATA_RTY_LMT[23:18]
    // For noAck unicast frames (e.g. WoWL wake bursts to a sleeping peer that cannot ACK),
    // cap hardware retries to 0 via RTY_LMT_EN=1, DATA_RTY_LMT=0 so the chip never stalls
    // retrying 48x (REG_RETRY_LIMIT=0x3030) and overflowing the VO USB bulk pipe.
    uint32_t w4 = uint32_t(rate & 0x7Fu);
    if (noAck) w4 |= (1u << 17);
    WriteLe32(pkt.data() + 16, w4);

    // W5: DATA_BW[6:5] = curBw_ (for HT highRate frames)
    if (highRate && curBw_ == 1) WriteLe32(pkt.data() + 20, 1u << 5);

    // W8: EN_HWSEQ[15]=0 (we manage 802.11 seq numbers cleanly in SoftAP / SW)
    WriteLe32(pkt.data() + 32, 0);
    // W9: SW_SEQ[23:12]
    WriteLe32(pkt.data() + 36, uint32_t(seq) << 12);

    FillTxDescChecksum(pkt.data());
    std::memcpy(pkt.data() + kTxDescSize, dot11, len);

    const uint8_t pipe = PipeForQsel(qsel);
    return usb_.BulkWrite(pipe, pkt.data(), uint32_t(pkt.size()), 100) == int(pkt.size());
}

void Rtw8822buDevice::SetRxCallback(RxCallback cb) {
    std::lock_guard<std::mutex> lk(rxCbMutex_);
    rxCb_ = std::move(cb);
}

void Rtw8822buDevice::RxLoop() {
    pthread_setname_np("USB-WiFi-RX");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    std::vector<uint8_t> buf(16384);
    while (!stopRx_.load(std::memory_order_acquire) && usb_.IsOpen()) {
        const int n = usb_.BulkRead(pipeIn_, buf.data(), uint32_t(buf.size()), 50);
        if (n <= 0) continue;

        size_t pos = 0;
        while (pos + kRxDescSize <= size_t(n)) {
            const uint8_t* desc = buf.data() + pos;
            const uint32_t w0 = ReadLe32(desc + 0);
            const uint32_t w2 = ReadLe32(desc + 8);
            const uint32_t w3 = ReadLe32(desc + 12);
            const uint32_t w5 = ReadLe32(desc + 20);

            const uint32_t pktLen    = w0 & 0x3FFFu;
            const bool     crcErr    = ((w0 >> 14) & 1u) != 0;
            const uint32_t drvInfoSz = ((w0 >> 16) & 0x0Fu) * 8u;
            const uint32_t shift     = (w0 >> 24) & 0x03u;
            const bool     phySt     = ((w0 >> 26) & 1u) != 0;
            const bool     isC2h     = ((w2 >> 28) & 1u) != 0;
            const uint8_t  rate      = uint8_t(w3 & 0x7Fu);
            const uint32_t tsfl      = w5;

            const size_t pktOff = kRxDescSize + drvInfoSz + shift;
            const size_t total  = pktOff + pktLen;
            if (pktLen == 0 || pos + total > size_t(n)) break;

            if (!isC2h && !crcErr && pktLen > 14) {
                RadioRxMeta meta;
                meta.rate = rate;
                meta.tsfl = tsfl;
                meta.crcErr = crcErr;
                if (phySt && drvInfoSz >= 8) {
                    const uint8_t pwdb = desc[kRxDescSize + shift + 1];
                    meta.rssi = int8_t(int(pwdb) - 110);
                }
                RxCallback cb;
                {
                    std::lock_guard<std::mutex> lk(rxCbMutex_);
                    cb = rxCb_;
                }
                // Strip trailing 4-byte 802.11 FCS if present (pktLen includes 4-byte FCS on RTL8822B)
                const size_t frameLen = pktLen > 4 ? pktLen - 4 : pktLen;
                if (cb && frameLen >= 10) cb(desc + pktOff, frameLen, meta);
            }

            pos += (total + 7u) & ~size_t(7u); // 8-byte aligned aggregation boundary
        }
    }
}

bool Rtw8822buDevice::Open(const std::string& firmwareDir, std::string& error) {
    Close();
    fwInitSent_ = false;
    iqkDone_ = false;
    h2cSeq_ = 0;
    if (!usb_.Open(info_.vid, info_.pid, info_.locationId, error)) return false;

    // Discover Bulk IN & Bulk OUT pipes
    pipeIn_ = 0;
    numOutPipes_ = 0;
    for (const auto& p : usb_.Pipes()) {
        if (p.xferType != 2) continue; // kUSBBulk
        if (p.isIn && pipeIn_ == 0) pipeIn_ = p.pipeRef;
        else if (!p.isIn && numOutPipes_ < 4) outPipes_[numOutPipes_++] = p.pipeRef;
    }
    if (pipeIn_ == 0 || numOutPipes_ == 0) {
        error = "RTL8822BU missing expected USB bulk endpoints";
        usb_.Close();
        return false;
    }

    // Read chip cut version from REG_SYS_CFG1[15:12]
    const uint32_t cfg1 = Read32(REG_SYS_CFG1);
    cutVersion_ = uint8_t((cfg1 >> 12) & 0x0Fu);
    std::printf("[RTW8822BU] Opened %s (0x%04x:0x%04x), CFG1=0x%08x cut=%u pipes: IN=%u OUT=%d [",
                info_.displayName.c_str(), info_.vid, info_.pid, cfg1, cutVersion_, pipeIn_, numOutPipes_);
    for (const auto& p : usb_.Pipes()) {
        std::printf("p%u(0x%02x,t%u) ", p.pipeRef, p.epAddr, p.xferType);
    }
    std::printf("]\n");

    if (!PowerOn(error)) { usb_.Close(); return false; }
    ReadEfuse();
    if (!DownloadFirmware(firmwareDir, error)) { PowerOff(); usb_.Close(); return false; }
    if (!MacInit()) { error = "RTL8822BU MAC init failed"; PowerOff(); usb_.Close(); return false; }
    PhyInit();
    // Re-apply RCR, RX filters, and TX retry limit after kMacTable (which resets 0x0608..0x0609 to 0x220E)
    // Accept Mgmt (RXFLTMAP0=0xFFFF), PS-Poll/BAR Control (RXFLTMAP1=0x0480), Data (RXFLTMAP2=0xFFFF)
    Write16(0x042A, 0x3030u); // REG_RETRY_LIMIT: SRL=48, LRL=48 (standard AP retry budget for lossless streaming)
    Write32(REG_RCR, 0xF4006A0Fu);
    Write16(REG_RXFLTMAP0, 0xFFFF);
    Write16(REG_RXFLTMAP1, 0x0480);
    Write16(REG_RXFLTMAP2, 0xFFFF);

    open_.store(true, std::memory_order_release);
    // Default to 5 GHz non-DFS Channel 36 (5180 MHz, 20 MHz) until DRH selects a channel
    SetChannel(36, 20);
    SetBssid(macAddr_, macAddr_, false);

    stopRx_.store(false, std::memory_order_release);
    rxThread_ = std::thread([this] { RxLoop(); });
    return true;
}

void Rtw8822buDevice::Close() {
    open_.store(false, std::memory_order_release);
    stopRx_.store(true, std::memory_order_release);
    if (pipeIn_ != 0) usb_.AbortPipe(pipeIn_);
    if (rxThread_.joinable()) rxThread_.join();
    if (usb_.IsOpen()) {
        PowerOff();
        usb_.Close();
    }
}

void Rtw8822buDevice::GetMacAddress(uint8_t out[6]) const {
    std::memcpy(out, macAddr_, 6);
}

void RegisterRtw8822buDriver() {
    RadioDriverFactory f;
    f.name = "rtw8822bu";
    f.match = [](uint16_t vid, uint16_t pid, std::string& friendly) -> bool {
        for (const auto& d : kRtw8822buDevices) {
            if (d.vid == vid && d.pid == pid) {
                friendly = d.name;
                return true;
            }
        }
        return false;
    };
    f.create = [](const RadioAdapterInfo& info) -> std::unique_ptr<RadioDevice> {
        return std::make_unique<Rtw8822buDevice>(info);
    };
    RegisterRadioDriver(std::move(f));
}

} // namespace host::radio
