# USB Wi-Fi Adapter Compatibility (Windows)

Virtual Wii U can pair directly with a real physical Wii U GamePad over a dedicated **5 GHz USB Wi-Fi adapter**, using a userspace SoftAP driver bound to Windows' inbox `WinUSB` driver.

> Your PC's normal internet connection stays on your main Wi-Fi or Ethernet card — only the dedicated USB dongle is bound to `WinUSB` while in use, and you can restore its original Windows driver at any time in **Settings → Network**.

## Currently Supported Chipset: Realtek RTL8822BU

| Status | Adapter / Chipset | USB VID:PID | Notes |
|---|---|---|---|
| **Verified** | NETGEAR A6150 (RTL8822BU) | `0846:9055` | Tested on Windows 11 with built-in WinUSB setup and live GamePad pairing. |
| Supported Chipset | TP-Link Archer T3U | `2357:012D` | Community confirmation welcome. |
| Supported Chipset | TP-Link Archer T3U Plus | `2357:0138` | Community confirmation welcome. |
| Supported Chipset | TP-Link Archer T4U v3 | `2357:0115` | Community confirmation welcome. |
| Supported Chipset | ASUS USB-AC55 B1 | `0B05:1841` | Community confirmation welcome. |
| Supported Chipset | ASUS USB-AC53 Nano | `0B05:184C` | Community confirmation welcome. |
| Supported Chipset | ASUS USB-AC58 | `0B05:19AA` | Community confirmation welcome. |
| Supported Chipset | Linksys WUSB6400M | `13B1:0043` | Community confirmation welcome. |
| Supported Chipset | D-Link DWA-182 D1 | `2001:331C` | Community confirmation welcome. |
| Supported Chipset | D-Link DWA-181 | `2001:331E` | Community confirmation welcome. |
| Supported Chipset | Edimax EW-7822ULC | `7392:B822` | Community confirmation welcome. |
| Supported Chipset | Edimax EW-7822UTC | `7392:C822` | Community confirmation welcome. |
| Supported Chipset | TRENDnet TEW-808UBM | `20F4:808A` | Community confirmation welcome. |
| Supported Chipset | Generic Realtek RTL8822BU | `0BDA:B812`, `0BDA:B82C`, `0BDA:B81A` | Community confirmation welcome. |

Full ID table in source: [`src/host/radio/rtw8822bu_ids.h`](../src/host/radio/rtw8822bu_ids.h).

---

## How to Test Your Adapter & Submit a Report

1. Plug your 5 GHz USB Wi-Fi adapter into your Windows 10/11 PC.
2. Open **PowerShell** and run the read-only USB probe script:
   ```powershell
   irm https://raw.githubusercontent.com/ravensclawx/Virtual-Wii-U/main/tools/probe-wifi-adapter.ps1 | iex
   ```
   *(The script only reads USB VID:PID, device name, driver service, INF filename, and Windows build. No usernames, MAC addresses, SSIDs, or IPs are collected.)*
3. If your adapter is listed as **Supported**, open **Virtual Wii U → Settings → Network**, select your adapter under **GamePad → Connection**, complete the one-click WinUSB setup, and try pairing your real GamePad.
4. Submit your result using the **[Wi-Fi Adapter Test Report](https://github.com/ravensclawx/Virtual-Wii-U/issues/new?template=wifi-adapter-report.yml)** form.

---

## Adding Support for More Adapters (Developers)

- **Another RTL8822BU variant:** If a dongle uses the RTL8822BU chipset with a different USB VID:PID, adding it is a single line in `src/host/radio/rtw8822bu_ids.h`. Pull requests with a confirmed test report are very welcome!
- **Other 5 GHz chipsets (e.g. MediaTek MT7612U, Realtek RTL8812AU):** Community reports help prioritize which chipset driver to build next. New userspace drivers implement the `host::radio::RadioDevice` interface in `src/host/radio/radio_device.h`.
