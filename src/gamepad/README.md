# The GamePad

Virtual Wii U models the GamePad’s ARM926 processor and the blocks of its system chip.
The model began as the separate program wup-emu. It runs the GamePad firmware on a dedicated
thread in `gamepad.cpp`. The boot ROM handoff is a stand-in.
The host uses `gamepad.h` for the display, sound, buttons, sticks, touch panel and NFC reader.
The GamePad communicates with the console only through the radio model in `../air/air.h`.

Each chip is a class: the system chip (`soc.h`, with its blocks: `lcd.h`, `i2c.h`, `sound.h`, `video_decoder.h`,
`uart.h`; its interrupt controller, timers, DMA, SPI and SD host are the chip family's, in `../soc`, shared with
the console's GamePad host chip), the Wi-Fi chip (`wifi.h` with `station.h`), the flash chip
(`../chips/serial_flash.h`, its contents in `flash.h`), the button controller (`uic.h`) and the NFC
reader (`nfc.h`). A power cycle (the SYNC, TV and POWER buttons restart the system chip, as on the real hardware)
destroys the chips and builds them anew; only the flash's contents and what a person holds stay.

The emulated processor runs at 108 MHz. `pad.print` shows the firmware's own (compiled-out) printf
output as `[fw] ...`; the other debug switches are the `pad.` ones in `--debug-list`.

## What is emulated

| Block | Address | Status |
|---|---|---|
| ARM926EJ-S (ARMv5TE ARM+Thumb, CP15, MMU) | | complete interpreter, ~70 MIPS |
| Boot ROM / RAM remap / soft reset | 0xF0000000 | ok |
| Interrupt controller | 0xF0001200 | ok (per-IRQ mask/priority, ack at +0x1F0) |
| Timers + 1 MHz counter | 0xF0000400 | ok (108 MHz core clock) |
| SPI controller + DMA (flash, UIC) | 0xF0004400 / 0xF0004000 | ok, incl. 2D DMA channels |
| SPI NOR flash (32 MiB) | | read / program / erase |
| UIC (Renesas MCU: buttons, power, EEPROM) | SPI, CS = GPIO 0xF00050FC | boot state, version, HID report, config EEPROM (`uic_eeprom.bin`; changes go to `uic_eeprom.bin.overlay`) |
| I2C ("Renesas" channels 2-4) | 0xF0005800 | ok; LCD panel IC (R69208: display on/off and backlight), OV7740 camera, TLV320AIC3012 codec |
| LCD controller (854x480 8bpp + palette) | 0xF0009400 | shown as the GamePad's screen; scan position, line preset, flip line and rate trim follow the firmware's writes; IRQ 22 and the per-frame IRQ 21 |
| Touchscreen + buttons + sticks (UIC HID report) | | big-endian button word, touch calibration from the firmware defaults |
| SD host (SDHCI) + Broadcom BCM4319 SDIO Wi-Fi | 0xE0010000, IRQ 2 | host + card + backplane modelled; firmware download accepted; a stand-in dongle answers the control messages. As a station it scans, joins and exchanges frames on the air (`../air/air.h`) |
| Audio out (DMA ring → I2S) | 0xF0005400, IRQ 23 | 48 or 24 kHz stereo (control bit 22) → the GamePad's loudspeaker at 48 kHz; codec DAC volume/mute (volume slider) applied |
| Audio capture block | 0xF0005480 | 180 Hz frame tick (IRQ 30) that paces input polling (the microphone is the block at 0xF0005440) |
| Video decoder | 0xF0008480 / 0xF0008C00, IRQ 18 | the firmware's queue, ring and events; pictures decoded with VideoToolbox (macOS). The stream's settings are assumptions, listed in `video_decoder.h` |
| NFC reader chip | SPI, CS = GPIO 0xF0005104, interrupt = GPIO 0xF000510C | a stand-in that answers the firmware's start-up (reset, patch download, init, configuration) and discovery, and presents one Type 2 tag from a dump file (see below) |
| Microphone | 0xF0005440 | the sound input block, filled from the Mac's microphone |
| Camera | | the video input and encoder, fed from the Mac's camera |
| Infrared port | 0xF0004C80 (serial port 2), IRQ 5 | the registers the firmware's driver uses; what it sends is kept and shown (`pad.ir`: the TV Remote's codes as on/off times); nothing is in front of it, so nothing arrives. The light itself is not modelled |
| Sensor Bar lights | pin 0xF0005118 | on while the pin is high; a Wii Remote pointed at the GamePad's screen then sees them. Not yet seen switched on |

## amiibo

GamePad ▸ Hold amiibo to Reader… puts a tag dump (NTAG215, 540 bytes, your own) on the reader. Writes go to
`FILE.written`, which is used in place of the file from then on; the dump itself is never changed. Checked only
with made-up tags: the firmware reads them completely and the console's amiibo Settings answers "This amiibo is
not supported." for an empty one. A real amiibo dump has not been tried.

## Licence

GPL-3.0-or-later ([LICENSE](../../LICENSE)).
