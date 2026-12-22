// The two boot stand-ins (PHILOSOPHY.md rule 6): code that runs before the software in the dumps and is not
// itself among them, or is not run.
#pragma once
#include <cstdint>
#include <string>
#include <vector>
namespace console { class Bus; }

// STAND-IN for Starbuck's boot chain (boot0 in the chip, boot1 in flash): neither is run. What they do before
// IOSU starts is done here in their place. As boot1 does, IOSU's image is read from the system flash (SLC):
// /sys/title/00050010/1000400a/code/fw.img in its file system (the newest superblock, its FAT and file table,
// each cluster decrypted with the SLC key from the OTP), its Ancast body checked against the header's hash and
// decrypted with the Starbuck Ancast key from the OTP, and the ELF inside loaded straight into memory, segment
// by segment. So a system update that installs a new IOSU is booted from, as on the console. Then the record
// boot1 hands over in MEM2 is written: the PRSH table at 0x10000400 with its one section "boot_info", saying a
// normal start from the system flash. ASSUMPTION: that boot1 reads that one path (OSv10's), and not the title
// that system.xml names.
// `outEntry` is where Starbuck starts. False when the image cannot be read.
//
// The record also says why the console came on (`cause`): boot1 reads that from the clock chip and the power
// controller and hands it over as a word of flags, which IOSU prints as "Boot PM flags". boot1 cannot be read
// (its key is not in the OTP dump), so which cause sets which flag is taken from the flags' names in IOSU:
//   the first power-on of a run   none
//   the console's POWER button    PON_POWER_BTN 0x80000000
//   the power controller's timer  PON_SMC_TIMER 0x00020000 (IOSU then starts in its ECO mode: seen)
//   the GamePad's wake packet     PON_WAKEREQ1_EVENT 0x08000000. ASSUMPTION: that the GamePad host chip's Wi-Fi
//                                 module is on wake line 1 and not line 0.
// IOSU itself adds PON_COLDBOOT to all of them, because bit 6 of the record's byte 4 is clear. What sets that bit
// is not known; with it set after a stand-by the system software looked for font data in memory that a console
// without power had not kept, so it stays clear.
enum class PowerCause { First, PowerButton, Timer, Gamepad, Bluetooth, Reset };
// After a Cafe reset the boot chain reuses the IOSU record (`kept`, 0x58 bytes). Wii IOS has no Cafe record.
bool StarbuckBootChain(console::Bus& bus, uint32_t& outEntry, PowerCause cause = PowerCause::First,
                       const std::vector<uint8_t>* kept = nullptr);

// STAND-IN for the Espresso's boot ROM (PHILOSOPHY.md rule 6): the ROM inside the main processor is not among the
// dumps. What it does when the security processor releases the main processor from reset is done here in its
// place: the system software has put the encrypted kernel image at 0x08000000; the image is decrypted with the
// console's key (espresso_ancast.key), checked against the hash in its header, and left in memory for the cores
// to start at 0x08000100.
// Wii mode uses the image at 0x01330000 and vwii_ancast.key. On success entry points at the
// decrypted body. The header hash checks image integrity and does not authenticate the key.
bool EspressoBootRom(console::Bus& bus, const std::string& consoleDir, uint32_t& entry, const char*& missingKey);
