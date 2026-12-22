// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>

namespace host::radio {
struct VidPidEntry {
    uint16_t vid, pid;
    const char* name;
};

inline constexpr VidPidEntry kRtw8822buDevices[] = {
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
}
