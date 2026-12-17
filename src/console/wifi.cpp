// STAND-IN: the console's Broadcom Wi-Fi chip (BCM43362) at its SDIO interface. The chip's firmware
// is not run: its answers (the control messages, the scan result, the events) are written by hand.
// There is no radio behind it; the one network it finds and joins is host::Network
// (src/host/network), which it reaches only by whole Ethernet frames.
#include <algorithm>
#include "console/wifi.h"
#include "console/memory.h"
#include <cstdio>
#include <cstring>
#include <string>

namespace console {

// The chip's own address.
static const uint8_t kStaMac[6] = { 0x40, 0xF4, 0x07, 0x12, 0x34, 0x56 };

BcmSdio::BcmSdio(Bus& bus) : bus_(bus), network_(kStaMac), socram_(240 * 1024, 0) {
    // SDIO F0 CCCR defaults
    f0_[0x00] = 0x32; // CCCR/SDIO rev 2.0
    f0_[0x01] = 0x02; // SD Spec 2.0
    f0_[0x02] = 0x00; // I/O Enable
    f0_[0x03] = 0x06; // I/O Ready (F1 + F2 always ready)
    f0_[0x07] = 0x02; // Bus Interface Control (4-bit)
    f0_[0x08] = 0x17; // Card Capability (SDC, SMB, SRW, SBS)
    // Common CIS pointer = 0x001000
    f0_[0x09] = 0x00;
    f0_[0x0A] = 0x10;
    f0_[0x0B] = 0x00;
    f0_[0x13] = 0x01; // High-Speed support (SHS)

    // FBR1 (0x100): CIS ptr = 0x001040
    f0_[0x109] = 0x40;
    f0_[0x10A] = 0x10;
    f0_[0x10B] = 0x00;
    // FBR2 (0x200): CIS ptr = 0x001080
    f0_[0x209] = 0x80;
    f0_[0x20A] = 0x10;
    f0_[0x20B] = 0x00;

    // Common CIS at 0x1000: CISTPL_MANFID (0x20) = Broadcom (0x02D0) / BCM43362 (0xA962), CISTPL_FUNCID (0x21), CISTPL_FUNCE (0x22), CISTPL_END (0xFF)
    const uint8_t commonCis[] = {
        0x20, 0x04, 0xD0, 0x02, 0x62, 0xA9, // MANFID = 0x02D0, PRODID = 0xA962 (BCM43362)
        0x21, 0x02, 0x0C, 0x00,             // FUNCID = SDIO
        0x22, 0x04, 0x00, 0x00, 0x08, 0x32, // FUNCE: max blksize=2048, max speed=25MHz
        0xFF                                // END
    };
    std::memcpy(cis_.data(), commonCis, sizeof(commonCis));

    // F1 CIS at 0x1040
    const uint8_t f1Cis[] = {
        0x21, 0x02, 0x0C, 0x00,
        0x22, 0x02, 0x01, 0x00,
        0xFF
    };
    std::memcpy(cis_.data() + 0x40, f1Cis, sizeof(f1Cis));

    // F2 CIS at 0x1080
    std::memcpy(cis_.data() + 0x80, f1Cis, sizeof(f1Cis));
}

uint32_t BcmSdio::Read32(uint32_t offset) {
    switch (offset) {
    case 0x00: return sdmaAddr_;
    case 0x04: return blkSizeCount_;
    case 0x08: return arg_;
    case 0x0C: return xferCmd_;
    case 0x10: return resp_[0];
    case 0x14: return resp_[1];
    case 0x18: return resp_[2];
    case 0x1C: return resp_[3];
    case 0x20: { // Buffer Data Port (PIO read)
        uint32_t w = 0;
        for (int i = 0; i < 4; i++) {
            if (pioPos_ < pioBuf_.size()) w |= uint32_t(pioBuf_[pioPos_++]) << (i * 8);
        }
        if (pioPos_ >= pioBuf_.size()) {
            pioBuf_.clear();
            pioPos_ = 0;
            intStatus_ &= ~0x00000020u; // Clear Buffer Read Ready
            intStatus_ |= 0x00000002u;  // Transfer Complete
        } else if (pioBlkSize_ > 0 && (pioPos_ % pioBlkSize_) == 0) {
            intStatus_ |= 0x00000020u;  // Next block ready for PIO read
        }
        return w;
    }
    case 0x24: {
        uint32_t st = 0x01FF0000u; // Card inserted, stable, CMD/DAT idle
        if (!pioBuf_.empty() && pioPos_ < pioBuf_.size()) st |= (1u << 11); // Buffer Read Enable
        if (pioWriteActive_) st |= (1u << 10); // Buffer Write Enable
        return st;
    }
    case 0x28: return hostCtrl_;
    case 0x2C: {
        uint32_t v = clkCtrl_;
        if (v & 1u) v |= 2u; // Internal Clock Stable
        return v;
    }
    case 0x30: return intStatus_;
    case 0x34: return intStatusEn_;
    case 0x38: return intSignalEn_;
    case 0x40: return 0x01E232B2u; // Capabilities (50MHz, 3.3V, HS, SDMA)
    case 0x48: return 0x00000001u;
    case 0xFC: return 0x00010000u | (HasIRQ() ? 1u : 0u); // SDHCI v2.0 + Slot 0 Int
    default:   return 0;
    }
}

bool BcmSdio::Write32(uint32_t offset, uint32_t val) {
    switch (offset) {
    case 0x00: sdmaAddr_ = val; return false;
    case 0x04: blkSizeCount_ = val; return false;
    case 0x08: arg_ = val; return false;
    case 0x0C: {
        xferCmd_ = val;
        ExecuteCommand(uint16_t(val >> 16), uint16_t(val & 0xFFFFu));
        return HasIRQ();
    }
    case 0x20: { // Buffer Data Port (PIO write)
        if (pioWriteActive_) {
            for (int i = 0; i < 4 && pioBuf_.size() < pioTotal_; i++) {
                pioBuf_.push_back(uint8_t(val >> (i * 8)));
            }
            if (pioBuf_.size() >= pioTotal_) {
                if (pioFunc_ == 2) {
                    HandleSdpcmTx(pioBuf_);
                } else if (pioFunc_ == 1) {
                    uint32_t bpBase = sbWindow_ + (pioAddr_ & 0x7FFFu);
                    for (uint32_t i = 0; i + 3 < pioBuf_.size(); i += 4) {
                        uint32_t w = uint32_t(pioBuf_[i]) | (uint32_t(pioBuf_[i + 1]) << 8) |
                                     (uint32_t(pioBuf_[i + 2]) << 16) | (uint32_t(pioBuf_[i + 3]) << 24);
                        WriteBackplane32(bpBase + (pioIncr_ ? i : 0), w);
                    }
                }
                pioBuf_.clear();
                pioWriteActive_ = false;
                intStatus_ &= ~0x00000010u; // Clear Buffer Write Ready
                intStatus_ |= 0x00000002u;  // Transfer Complete
            } else if (pioBlkSize_ > 0 && (pioBuf_.size() % pioBlkSize_) == 0) {
                intStatus_ |= 0x00000010u;  // Next block ready for PIO write
            }
        }
        return HasIRQ();
    }
    case 0x28: hostCtrl_ = val; return false;
    case 0x2C: {
        if (val & 0x01000000u) {
            intStatus_ = 0;
            xferCmd_ = 0;
            blkSizeCount_ = 0;
        }
        val &= ~0x07000000u;
        if (val & 1u) val |= 2u;
        clkCtrl_ = val;
        return false;
    }
    case 0x30:
        intStatus_ &= ~val;
        return false;
    case 0x34: intStatusEn_ = val; return HasIRQ();
    case 0x38: intSignalEn_ = val; return HasIRQ();
    default: return false;
    }
}

uint8_t BcmSdio::ReadFunc0(uint32_t addr) {
    if (addr < f0_.size()) {
        if (addr == 0x03) return f0_[0x02] | 0x06; // I/O Ready mirrors I/O Enable
        return f0_[addr];
    }
    if (addr >= 0x1000 && addr < 0x1000 + cis_.size()) {
        return cis_[addr - 0x1000];
    }
    return 0;
}

void BcmSdio::WriteFunc0(uint32_t addr, uint8_t val) {
    if (addr < f0_.size()) {
        f0_[addr] = val;
    }
}

uint32_t BcmSdio::ReadBackplane32(uint32_t bpAddr) {
    // ChipCommon core @ 0x18000000
    if (bpAddr == 0x18000000u) return 0x1001A962u; // ChipID=0xA962 (BCM43362), Rev=1, Pkg=0, ChipType=AXI(1)
    if (bpAddr == 0x18000004u) return 0x20000000u; // Capabilities (PMU)
    if (bpAddr == 0x180000FCu) return 0x1810F000u; // EROM pointer

    // Minimal AXI EROM @ 0x1810F000 listing ChipCommon(0x800), D11(0x812), SDIO(0x829), ARM_CM3(0x82A), SOCRAM(0x80E)
    // CIB = (REV<<24) | (NSP<<19) | (NMP<<14) | (NSW<<9) | (NMW<<4) | 1  => REV=1, NSP=1, NSW=1 => 0x01080201
    if (bpAddr >= 0x1810F000u && bpAddr < 0x1810F100u) {
        static const uint32_t kErom[] = {
            // CIA = (MFG<<20) | (PART<<8) | (CLASS<<4) | 1  (MFG=0x4BF Broadcom)
            // Core 0: ChipCommon (0x800) @ 0x18000000, swrap @ 0x18100000
            0x4BF80001u, 0x01080201u, 0x18000005u, 0x18100085u,
            // Core 1: D11 (0x812) @ 0x18001000, swrap @ 0x18101000
            0x4BF81201u, 0x01080201u, 0x18001005u, 0x18101085u,
            // Core 2: SDIO Device (0x829, rev 17) @ 0x18002000, swrap @ 0x18102000
            0x4BF82901u, 0x11080201u, 0x18002005u, 0x18102085u,
            // Core 3: ARM CM3 (0x82A) @ 0x18003000, swrap @ 0x18103000
            0x4BF82A01u, 0x01080201u, 0x18003005u, 0x18103085u,
            // Core 4: SOCRAM (0x80E, rev 3) @ 0x18004000, swrap @ 0x18104000
            0x4BF80E01u, 0x03080201u, 0x18004005u, 0x18104085u,
            // End of EROM
            0x0000000Fu
        };
        uint32_t idx = (bpAddr - 0x1810F000u) >> 2;
        return (idx < sizeof(kErom) / sizeof(kErom[0])) ? kErom[idx] : 0x0000000Fu;
    }

    // SOCRAM core information (rev 3), as IOSU's driver decodes it: bits 7..4 = banks (8), bits 3..0 = bank size
    // (1: 32 KiB), bits 23..20 = size of the last bank (1: 16 KiB): 7 x 32 + 16 = 240 KiB, the BCM43362's memory.
    // The size matters to the console: the driver reads the firmware back into a buffer as large as this memory,
    // from a heap of 512 KiB in all, and does not check that it got one. With a larger size here it got none and
    // wrote over the start of MEM1, where Cafe OS may already have its heap.
    // ASSUMPTION: how the 240 KiB are divided into banks; only the total is known.
    if (bpAddr == 0x18004000u) return 0x00100081u;
    if (bpAddr == 0x18004044u) return 0x00000008u;

    // SDIO Core @ 0x18002000
    if (bpAddr == 0x18002020u) return intHostStatus_; // intstatus
    if (bpAddr == 0x18002024u) return intHostMask_;   // hostintmask

    // Wrapper ioctrl (0x1810x408) & resetctrl (0x1810x800) per core
    if ((bpAddr & 0xFFFF0FFFu) == 0x18100408u) return coreIoCtrl_[(bpAddr >> 12) & 7u];
    if ((bpAddr & 0xFFFF0FFFu) == 0x18100800u) return coreResetCtrl_[(bpAddr >> 12) & 7u];

    // SOCRAM memory (0x00000000 .. 0x0003BFFF)
    if (bpAddr < socram_.size() - 3) {
        if (bpAddr == socram_.size() - 4) return sdpcmSharedPtr_;
        return uint32_t(socram_[bpAddr]) | (uint32_t(socram_[bpAddr + 1]) << 8) |
               (uint32_t(socram_[bpAddr + 2]) << 16) | (uint32_t(socram_[bpAddr + 3]) << 24);
    }
    return 0;
}

void BcmSdio::WriteBackplane32(uint32_t bpAddr, uint32_t val) {
    if (bpAddr == 0x18002020u) { intHostStatus_ &= ~val; return; }
    if (bpAddr == 0x18002024u) { intHostMask_ = val; return; }
    if ((bpAddr & 0xFFFF0FFFu) == 0x18100408u) { coreIoCtrl_[(bpAddr >> 12) & 7u] = val; return; }
    if ((bpAddr & 0xFFFF0FFFu) == 0x18100800u) { coreResetCtrl_[(bpAddr >> 12) & 7u] = val; return; }
    if (bpAddr < socram_.size() - 3) {
        socram_[bpAddr + 0] = uint8_t(val);
        socram_[bpAddr + 1] = uint8_t(val >> 8);
        socram_[bpAddr + 2] = uint8_t(val >> 16);
        socram_[bpAddr + 3] = uint8_t(val >> 24);
    }
}

uint8_t BcmSdio::ReadFunc1(uint32_t addr) {
    if (addr == 0x1000A) return uint8_t((sbWindow_ >> 8) & 0xFF);
    if (addr == 0x1000B) return uint8_t((sbWindow_ >> 16) & 0xFF);
    if (addr == 0x1000C) return uint8_t((sbWindow_ >> 24) & 0xFF);
    if (addr == 0x1000E) return clkCsr_ | 0xC0; // ALP + HT always available
    if (addr == 0x1000F) return 0x00;
    if (addr < 0x10000) {
        uint32_t bpAddr = sbWindow_ + (addr & 0x7FFFu);
        uint32_t w = ReadBackplane32(bpAddr & ~3u);
        return uint8_t(w >> (8 * (bpAddr & 3u)));
    }
    return 0;
}

void BcmSdio::WriteFunc1(uint32_t addr, uint8_t val) {
    if (addr == 0x1000A) { sbWindow_ = (sbWindow_ & 0xFFFF00FFu) | (uint32_t(val) << 8); return; }
    if (addr == 0x1000B) { sbWindow_ = (sbWindow_ & 0xFF00FFFFu) | (uint32_t(val) << 16); return; }
    if (addr == 0x1000C) { sbWindow_ = (sbWindow_ & 0x00FFFFFFu) | (uint32_t(val) << 24); return; }
    if (addr == 0x1000E) { clkCsr_ = val | 0xC0; return; }
    if (addr < 0x10000) {
        uint32_t bpAddr = sbWindow_ + (addr & 0x7FFFu);
        uint32_t aligned = bpAddr & ~3u;
        uint32_t w = ReadBackplane32(aligned);
        uint32_t shift = 8 * (bpAddr & 3u);
        w = (w & ~(0xFFu << shift)) | (uint32_t(val) << shift);
        WriteBackplane32(aligned, w);
    }
}

void BcmSdio::HandleSdpcmTx(const std::vector<uint8_t>& frame) {
    if (frame.size() < 28) return;
    // SDPCM header (12 bytes LE): len(2), ~len(2), seq(1), chan_flags(1), nextlen(1), doff(1), flow(1), credit(1), res(2)
    uint16_t sdpcmLen = uint16_t(frame[0]) | (uint16_t(frame[1]) << 8);
    uint8_t  chan     = frame[5] & 0x0Fu;
    size_t   doff     = frame[7];
    if (chan == 0 && doff + 16 <= frame.size()) {
        auto rd32 = [&](size_t o) -> uint32_t {
            return uint32_t(frame[o]) | (uint32_t(frame[o+1]) << 8) |
                   (uint32_t(frame[o+2]) << 16) | (uint32_t(frame[o+3]) << 24);
        };
        uint32_t cmd   = rd32(doff + 0);
        uint32_t len   = rd32(doff + 4);
        uint32_t flags = rd32(doff + 8);
        uint16_t reqId = uint16_t(flags >> 16);
        std::string varName;
        if ((cmd == 262 || cmd == 263) && doff + 16 < frame.size()) {
            size_t maxLen = std::min<size_t>(64, frame.size() - (doff + 16));
            for (size_t i = 0; i < maxLen && frame[doff + 16 + i] != 0; i++)
                varName.push_back((char)frame[doff + 16 + i]);
        }
        static uint32_t s_cdcLog = 0;
        if (s_cdcLog++ < 120) {
            std::printf("[BCM-SDPCM] CDC cmd=%u len=%u id=%u var=\"%s\"\n", cmd, len, reqId, varName.c_str());
        }

        // Build SDPCM + CDC reply frame
        uint32_t payLen = std::min<uint32_t>(len, 1536);
        uint16_t totalLen = uint16_t(12 + 16 + payLen);
        std::vector<uint8_t> rep((totalLen + 3u) & ~3u, 0);
        uint16_t invLen = uint16_t(~totalLen);
        rep[0] = uint8_t(totalLen & 0xFF);
        rep[1] = uint8_t(totalLen >> 8);
        rep[2] = uint8_t(invLen & 0xFF);
        rep[3] = uint8_t(invLen >> 8);
        rep[4] = rxSeq_++;
        rep[5] = 0x00; // chan 0 = CDC control
        rep[6] = 0x00;
        rep[7] = 12;   // doff
        rep[8] = 0x00;
        rep[9] = uint8_t(frame[4] + 32); // rolling tx_max credit window = host_seq + 32
        auto wr32 = [&](size_t o, uint32_t v) {
            rep[o+0] = uint8_t(v); rep[o+1] = uint8_t(v >> 8);
            rep[o+2] = uint8_t(v >> 16); rep[o+3] = uint8_t(v >> 24);
        };
        wr32(12, cmd);
        wr32(16, payLen);
        wr32(20, (uint32_t(reqId) << 16)); // flags: reqId, status=0 (success)
        wr32(24, 0); // status = 0

        if (cmd == 262) { // WLC_GET_VAR
            if (varName == "cur_etheraddr" && payLen >= 6) {
                std::memcpy(rep.data() + 28, kStaMac, 6);
            } else if (varName == "ver" && payLen >= 48) {
                const char* ver = "wl0: Dec  9 2013 03:54:26 version 5.91.153.64\n";
                std::memcpy(rep.data() + 28, ver, std::strlen(ver) + 1);
            } else if (varName == "cap" && payLen >= 32) {
                const char* cap = "ap sta wme 802.11d 802.11h ";
                std::memcpy(rep.data() + 28, cap, std::strlen(cap) + 1);
            } else if (varName == "bss" && payLen >= 4) {
                wr32(28, linked_ ? 1u : 0u); // 0 -> CLASS1 (0x20), 1 -> CLASS3/associated (0x40)
            } else if (varName == "iscanresults" && payLen >= 256) {
                // wl_iscan_results_t (4-byte status + wl_scan_results_t { buflen, version, count, wl_bss_info_t })
                const char* const kSsid = host::Network::kName;
                constexpr uint8_t kSsidLen = sizeof(host::Network::kName) - 1;
                const uint8_t* const kApMac = host::Network::kAccessPointMac;
                // Minimal IEs: SSID IE (2 + kSsidLen) + DS Param Set IE (3)
                std::vector<uint8_t> ies;
                ies.push_back(0x00); ies.push_back(kSsidLen);
                ies.insert(ies.end(), kSsid, kSsid + kSsidLen);
                ies.push_back(0x03); ies.push_back(0x01); ies.push_back(0x06); // Channel 6
                uint32_t bssLen = uint32_t((0x80 + ies.size() + 3u) & ~3u);
                uint32_t scanResLen = 12u + bssLen;

                uint8_t* out = rep.data() + 28;
                auto w16 = [&](size_t o, uint16_t v) { out[o] = uint8_t(v); out[o+1] = uint8_t(v >> 8); };
                auto w32 = [&](size_t o, uint32_t v) {
                    out[o] = uint8_t(v); out[o+1] = uint8_t(v >> 8);
                    out[o+2] = uint8_t(v >> 16); out[o+3] = uint8_t(v >> 24);
                };
                w32(0x00, 0);          // status = WL_SCAN_RESULTS_SUCCESS (0)
                w32(0x04, scanResLen); // results.buflen
                w32(0x08, 109);        // results.version = WL_BSS_INFO_VERSION (109)
                w32(0x0C, 1);          // results.count = 1 AP

                // wl_bss_info_t v109 at offset 0x10
                size_t b = 0x10;
                w32(b + 0x00, 109);    // version = 109
                w32(b + 0x04, bssLen); // length
                std::memcpy(out + b + 0x08, kApMac, 6);
                w16(b + 0x0E, 100);    // beacon_period
                w16(b + 0x10, 0x0401); // capability: ESS | ShortSlot (Open / no encryption)
                out[b + 0x12] = kSsidLen;
                std::memcpy(out + b + 0x13, kSsid, kSsidLen);
                // rateset at +0x34: count=8, 802.11b/g rates
                w32(b + 0x34, 8);
                static const uint8_t kRates[8] = { 0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24 };
                std::memcpy(out + b + 0x38, kRates, 8);
                w16(b + 0x48, 0x2B06); // chanspec: 2.4GHz 20MHz ch 6
                w16(b + 0x4A, 0);      // atim_window
                out[b + 0x4C] = 1;     // dtim_period
                w16(b + 0x4E, uint16_t(int16_t(-35))); // RSSI = -35 dBm (full bars)
                out[b + 0x50] = uint8_t(int8_t(-95));  // phy_noise
                out[b + 0x51] = 1;     // n_cap
                out[b + 0x58] = 6;     // ctl_ch = 6
                out[b + 0x64] = 0xFF;  // basic_mcs[0]
                w16(b + 0x74, 0x80);   // ie_offset
                w32(b + 0x78, uint32_t(ies.size())); // ie_length
                w16(b + 0x7C, 40);     // SNR
                std::memcpy(out + b + 0x80, ies.data(), ies.size());
                std::printf("[BCM-WIFI] iscanresults -> 1 AP (\"%s\", ch6, open, -35dBm)\n", kSsid);
            }
        } else if (cmd == 1 && payLen >= 4) { // WLC_GET_VERSION
            wr32(28, 2);
        } else if (cmd == 98 && payLen >= 64) { // WLC_GET_REVINFO (wlc_rev_info_t, 64 bytes)
            wr32(28 + 0x00, 0x14E4);     // vendorid (Broadcom)
            wr32(28 + 0x04, 0xA962);     // deviceid (BCM43362)
            wr32(28 + 0x08, 0x22050000); // radiorev
            wr32(28 + 0x0C, 1);          // chiprev
            wr32(28 + 0x10, 28);         // corerev
            wr32(28 + 0x14, 0x0580);     // boardid
            wr32(28 + 0x18, 0x14E4);     // boardvendor
            wr32(28 + 0x1C, 0x1100);     // boardrev
            wr32(28 + 0x20, 0x055B9940); // driverrev
            wr32(28 + 0x24, 0x02A00000); // ucoderev
            wr32(28 + 0x28, 1);          // bus (SDIO)
            wr32(28 + 0x2C, 0xA962);     // chipnum (BCM43362)
            wr32(28 + 0x30, 4);          // phytype (N)
            wr32(28 + 0x34, 16);         // phyrev
        } else if (cmd == 29 && payLen >= 12) { // WLC_GET_CHANNEL (channel_info_t: hw_channel, target_channel, scan_channel)
            wr32(28 + 0, 6);
            wr32(28 + 4, 6);
            wr32(28 + 8, 0);
        } else if (cmd == 162 && payLen >= 4) { // WLC_GET_UP -> reflects WLC_UP(2)/WLC_DOWN(3)
            wr32(28, up_ ? 1u : 0u);
        } else if (cmd == 117 && payLen >= 4) { // WLC_GET_REVINFO alt
            wr32(28, 0x02D0); // vendorid
        }
        if (cmd == 2) { // WLC_UP
            up_ = true;
        } else if (cmd == 3) { // WLC_DOWN
            up_ = false;
            linked_ = false;
        } else if (cmd == 52) { // WLC_DISASSOC
            linked_ = false;
        }
        QueueSdpcmRx(rep);
        lastHostSeq_ = frame[4];
        if ((cmd == 263 && varName == "iscan") || cmd == 50) { // WLC_SET_VAR "iscan" / WLC_SCAN
            uint16_t action = 1;
            if (cmd == 263 && doff + 16 + 12 <= frame.size()) {
                action = uint16_t(frame[doff + 16 + 10]) | (uint16_t(frame[doff + 16 + 11]) << 8);
            }
            if (action != 3) { // not WL_SCAN_ACTION_ABORT
                linked_ = false; // allow subsequent join / WLC_SET_SSID to emit WLC_E_SET_SSID + WLC_E_LINK
                std::printf("[BCM-WIFI] Scan requested (cmd=%u action=%u) -> emitting WLC_E_SCAN_COMPLETE\n", cmd, action);
                QueueBrcmEvent(26, 0, 0x0000, frame[4]); // WLC_E_SCAN_COMPLETE (26), status=SUCCESS
            }
        } else if ((cmd == 263 && varName == "join") || cmd == 26) { // WLC_SET_VAR "join" / WLC_SET_SSID
            up_ = true;
            linked_ = true;
            std::printf("[BCM-WIFI] Join requested (cmd=%u var=\"%s\") -> emitting WLC_E_SET_SSID + WLC_E_LINK UP\n", cmd, varName.c_str());
            QueueBrcmEvent(0, 0, 0x0001, frame[4]);  // WLC_E_SET_SSID (success)
            QueueBrcmEvent(16, 0, 0x0001, frame[4]); // WLC_E_LINK (WLC_EVENT_MSG_LINK)
        }
    } else if (chan == 2 && doff + 4 < frame.size()) {
        // SDPCM Data channel: 4-byte BDC header (flags, priority, flags2, data_offset) followed by 802.3 Ethernet frame
        size_t bdcDataOff = doff + 4 + size_t(frame[doff + 3]) * 4;
        if (bdcDataOff + 14 <= sdpcmLen && bdcDataOff + 14 <= frame.size()) {
            HandleEthTx(frame.data() + bdcDataOff, std::min<size_t>(sdpcmLen, frame.size()) - bdcDataOff, frame[4]);
        }
    } else {
        std::printf("[BCM-SDIO] F2 TX chan=%u len=%zu sdpcmLen=%u doff=%zu\n", chan, frame.size(), sdpcmLen, doff);
    }
}

void BcmSdio::QueueBrcmEvent(uint32_t eventType, uint32_t status, uint16_t flags, uint8_t hostSeq) {
    // Broadcom BRCM event inside SDPCM chan 1 (event) + 4-byte BDC header + 14-byte Eth (0x886C) + 10-byte bcmilcp + 48-byte wl_event_msg_t
    constexpr uint16_t ethLen = 14 + 10 + 48;
    constexpr uint16_t totalLen = 12 + 4 + ethLen;
    std::vector<uint8_t> pkt((totalLen + 3u) & ~3u, 0);
    uint16_t invLen = uint16_t(~totalLen);
    pkt[0] = uint8_t(totalLen & 0xFF); pkt[1] = uint8_t(totalLen >> 8);
    pkt[2] = uint8_t(invLen & 0xFF);   pkt[3] = uint8_t(invLen >> 8);
    pkt[4] = rxSeq_++;
    pkt[5] = 0x01; // chan 1 = EVENT
    pkt[7] = 12;   // doff
    pkt[9] = uint8_t(hostSeq + 32);
    // BDC header (4 bytes at offset 12): version=2 (0x20)
    pkt[12] = 0x20;
    uint8_t* eth = pkt.data() + 16;
    const uint8_t* const kApMac = host::Network::kAccessPointMac;
    std::memcpy(eth + 0, kStaMac, 6);
    std::memcpy(eth + 6, kApMac, 6);
    eth[12] = 0x88; eth[13] = 0x6C; // EtherType BRCM
    // bcmilcp_hdr (10 bytes at eth+14): subtype=0x8001, length, version=0, oui=00:10:18, usr_subtype=0x0001
    eth[14] = 0x80; eth[15] = 0x01;
    eth[16] = 0x00; eth[17] = 54;
    eth[18] = 0x00;
    eth[19] = 0x00; eth[20] = 0x10; eth[21] = 0x18;
    eth[22] = 0x00; eth[23] = 0x01;
    // wl_event_msg_t (48 bytes BE at eth+24): version(2)=2, flags(2), event_type(4), status(4), reason(4), auth_type(4), datalen(4), addr(6), ifname(16)
    uint8_t* ev = eth + 24;
    ev[0] = 0x00; ev[1] = 0x02; // BCM_EVENT_MSG_VERSION = 2
    ev[2] = uint8_t(flags >> 8); ev[3] = uint8_t(flags);
    ev[4] = uint8_t(eventType >> 24); ev[5] = uint8_t(eventType >> 16); ev[6] = uint8_t(eventType >> 8); ev[7] = uint8_t(eventType);
    ev[8] = uint8_t(status >> 24); ev[9] = uint8_t(status >> 16); ev[10] = uint8_t(status >> 8); ev[11] = uint8_t(status);
    std::memcpy(ev + 24, kApMac, 6);
    std::memcpy(ev + 30, "wl0", 3);
    QueueSdpcmRx(pkt);
}

void BcmSdio::QueueEthRx(const std::vector<uint8_t>& eth, uint8_t hostSeq) {
    traffic_.received += eth.size();
    uint16_t totalLen = uint16_t(12 + 4 + eth.size());
    std::vector<uint8_t> pkt((totalLen + 3u) & ~3u, 0);
    uint16_t invLen = uint16_t(~totalLen);
    pkt[0] = uint8_t(totalLen & 0xFF); pkt[1] = uint8_t(totalLen >> 8);
    pkt[2] = uint8_t(invLen & 0xFF);   pkt[3] = uint8_t(invLen >> 8);
    pkt[4] = rxSeq_++;
    pkt[5] = 0x02; // chan 2 = DATA
    pkt[7] = 12;
    pkt[9] = uint8_t(hostSeq + 32);
    pkt[12] = 0x20; // BDC v2
    std::memcpy(pkt.data() + 16, eth.data(), eth.size());
    QueueSdpcmRx(pkt);
}

void BcmSdio::HandleEthTx(const uint8_t* eth, size_t len, uint8_t hostSeq) {
    if (len < 14) return;
    traffic_.sent += len;
    // The network's answers to this frame carry this frame's send window. A frame taken by the
    // network's address service leaves the window of later frames where it was.
    if (network_.Send(eth, len)) lastHostSeq_ = hostSeq;
    std::vector<uint8_t> answer;
    while (network_.Receive(answer)) QueueEthRx(answer, hostSeq);
}

bool BcmSdio::PollNetwork() {
    if (network_.Idle() && rxQueue_.empty()) return false;
    if ((++pollDivider_ & 0x3FFu) != 0) return false;
    // This runs about two thousand times a second.
    bool queued = network_.Poll(rxQueue_.size());
    std::vector<uint8_t> frame;
    while (network_.Receive(frame)) QueueEthRx(frame, lastHostSeq_);
    if (!rxQueue_.empty()) {
        intHostStatus_ |= 0x00000040u;
        intStatus_ |= 0x00000100u;
        return HasIRQ();
    }
    return queued && HasIRQ();
}

void BcmSdio::QueueSdpcmRx(const std::vector<uint8_t>& frame) {
    rxQueue_.push_back(frame);
    intHostStatus_ |= 0x00000040u; // I_HMB_FRAME_IND
    intStatus_ |= 0x00000100u;     // Card Interrupt
}

void BcmSdio::ExecuteCommand(uint16_t cmdReg, uint16_t xferMode) {
    uint8_t cmd = uint8_t((cmdReg >> 8) & 0x3Fu);
    if (cmdLogCount_ < 60) {
        std::printf("[BCM-SDIO] CMD%u arg=0x%08x blk=0x%08x dma=0x%08x xfer=0x%04x\n",
                    cmd, arg_, blkSizeCount_, sdmaAddr_, xferMode);
        cmdLogCount_++;
    }

    resp_[0] = resp_[1] = resp_[2] = resp_[3] = 0;

    switch (cmd) {
    case 0: // GO_IDLE_STATE
        intStatus_ |= 0x00000001u;
        break;
    case 5: // IO_SEND_OP_COND (SDIO OCR: Ready=1, 3 I/O funcs=3<<28, 3.3V=0x00FF8000)
        resp_[0] = 0xB0FF8000u;
        intStatus_ |= 0x00000001u;
        break;
    case 3: // SEND_RELATIVE_ADDR (RCA=0x0001, status=0x0000)
        resp_[0] = 0x00010000u;
        intStatus_ |= 0x00000001u;
        break;
    case 7: // SELECT_CARD (SDIO I/O-only R1b: state 15 = 0x1E00)
        resp_[0] = 0x00001E00u;
        intStatus_ |= 0x00000001u;
        break;
    case 52: { // IO_RW_DIRECT
        bool write = (arg_ & 0x80000000u) != 0;
        uint32_t func = (arg_ >> 28) & 7u;
        uint32_t addr = (arg_ >> 9) & 0x1FFFFu;
        uint8_t data = uint8_t(arg_ & 0xFFu);
        uint8_t out = 0;
        if (write) {
            if (func == 0) WriteFunc0(addr, data);
            else if (func == 1) WriteFunc1(addr, data);
            out = data;
        } else {
            if (func == 0) out = ReadFunc0(addr);
            else if (func == 1) out = ReadFunc1(addr);
        }
        // R5 response: flags = 0x10 (IO_CURRENT_STATE = TRAN) | data byte
        resp_[0] = 0x00001000u | out;
        intStatus_ |= 0x00000001u;
        break;
    }
    case 53: { // IO_RW_EXTENDED
        bool write = (arg_ & 0x80000000u) != 0;
        uint32_t func = (arg_ >> 28) & 7u;
        bool blockMode = (arg_ & 0x08000000u) != 0;
        bool incrAddr = (arg_ & 0x04000000u) != 0;
        uint32_t addr = (arg_ >> 9) & 0x1FFFFu;
        uint32_t count = arg_ & 0x1FFu;
        if (count == 0) count = 512;
        uint32_t blkSize = blkSizeCount_ & 0xFFFu;
        uint32_t totalBytes = blockMode ? (count * blkSize) : count;
        bool useDma = (xferMode & 0x0001u) != 0;

        if (!useDma) {
            // PIO mode via Buffer Data Port (offset 0x20)
            pioBuf_.clear();
            pioPos_ = 0;
            pioBlkSize_ = blockMode ? blkSize : totalBytes;
            if (write) {
                pioWriteActive_ = true;
                pioFunc_ = func;
                pioAddr_ = addr;
                pioIncr_ = incrAddr;
                pioTotal_ = totalBytes;
                resp_[0] = 0x00001000u;
                intStatus_ |= 0x00000011u; // Command Complete + Buffer Write Ready
            } else {
                pioWriteActive_ = false;
                pioBuf_.resize(totalBytes, 0);
                if (func == 2) {
                    if (!rxQueue_.empty()) {
                        auto& fr = rxQueue_.front();
                        size_t n = std::min<size_t>(totalBytes, fr.size());
                        std::memcpy(pioBuf_.data(), fr.data(), n);
                        if (n >= fr.size()) {
                            rxQueue_.pop_front();
                            if (rxQueue_.empty()) {
                                intHostStatus_ &= ~0x00000040u;
                                intStatus_ &= ~0x00000100u;
                            }
                        } else {
                            fr.erase(fr.begin(), fr.begin() + n);
                        }
                    }
                } else if (func == 1) {
                    uint32_t bpBase = sbWindow_ + (addr & 0x7FFFu);
                    for (uint32_t i = 0; i + 3 < totalBytes; i += 4) {
                        uint32_t w = ReadBackplane32(bpBase + (incrAddr ? i : 0));
                        pioBuf_[i + 0] = uint8_t(w);
                        pioBuf_[i + 1] = uint8_t(w >> 8);
                        pioBuf_[i + 2] = uint8_t(w >> 16);
                        pioBuf_[i + 3] = uint8_t(w >> 24);
                    }
                }
                resp_[0] = 0x00001000u;
                intStatus_ |= 0x00000021u; // Command Complete + Buffer Read Ready
            }
            blkSizeCount_ &= 0x0000FFFFu;
            break;
        }

        if (func == 2) {
            if (write) {
                std::vector<uint8_t> frame(totalBytes);
                for (uint32_t i = 0; i < totalBytes; i++) frame[i] = bus_.Read8(sdmaAddr_ + i);
                HandleSdpcmTx(frame);
            } else {
                if (!rxQueue_.empty()) {
                    auto& fr = rxQueue_.front();
                    size_t n = std::min<size_t>(totalBytes, fr.size());
                    for (uint32_t i = 0; i < totalBytes; i++) {
                        bus_.Write8(sdmaAddr_ + i, i < n ? fr[i] : 0);
                    }
                    if (n >= fr.size()) {
                        rxQueue_.pop_front();
                        if (rxQueue_.empty()) {
                            intHostStatus_ &= ~0x00000040u;
                            intStatus_ &= ~0x00000100u;
                        }
                    } else {
                        fr.erase(fr.begin(), fr.begin() + n);
                    }
                } else {
                    for (uint32_t i = 0; i < totalBytes; i++) {
                        bus_.Write8(sdmaAddr_ + i, 0);
                    }
                }
            }
        } else if (func == 1) {
            uint32_t bpBase = sbWindow_ + (addr & 0x7FFFu);
            if (write) {
                for (uint32_t i = 0; i < totalBytes; i += 4) {
                    uint32_t w = uint32_t(bus_.Read8(sdmaAddr_ + i)) |
                                 (uint32_t(bus_.Read8(sdmaAddr_ + i + 1)) << 8) |
                                 (uint32_t(bus_.Read8(sdmaAddr_ + i + 2)) << 16) |
                                 (uint32_t(bus_.Read8(sdmaAddr_ + i + 3)) << 24);
                    WriteBackplane32(bpBase + (incrAddr ? i : 0), w);
                }
            } else {
                for (uint32_t i = 0; i < totalBytes; i += 4) {
                    uint32_t w = ReadBackplane32(bpBase + (incrAddr ? i : 0));
                    bus_.Write8(sdmaAddr_ + i + 0, uint8_t(w));
                    bus_.Write8(sdmaAddr_ + i + 1, uint8_t(w >> 8));
                    bus_.Write8(sdmaAddr_ + i + 2, uint8_t(w >> 16));
                    bus_.Write8(sdmaAddr_ + i + 3, uint8_t(w >> 24));
                }
            }
        }
        sdmaAddr_ += totalBytes;
        blkSizeCount_ &= 0x0000FFFFu;
        resp_[0] = 0x00001000u;
        intStatus_ |= 0x00000003u; // Command Complete + Transfer Complete
        break;
    }
    default:
        intStatus_ |= 0x00000001u;
        break;
    }
}

} // namespace console
