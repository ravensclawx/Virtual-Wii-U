#pragma once
#include <atomic>
#include <cstdint>
#include <string>
#include <unordered_map>

namespace console {

// The clock chip with its battery-backed memory, on the EXI bus's first channel, chip select 1 (latte/exi.h).
// It is also the console's power switch: the system software's last act in a shutdown is to set POFF_EXE in its
// CONTROL1 register, and the chip takes the power away.
//
// Registers, by the names IOSU's board-support tables give them (the address is the command word without its
// top bit): 0x20000000 the seconds counter, 0x20000100.. the memory, 0x21000000 ONTMR and 0x21000100 OFFTMR
// (bit 31 enabled, bit 30 reached, the rest a time), 0x21000C00 CONTROL0 (why the power went and came:
// 0x04000000 forced off, 0x02000000 four-second press, 0x01000000 off timer, 0x00010000 on timer, 0x00020000
// switched on by the system; the chip's revision in the low byte), 0x21000D00 CONTROL1 (0x1 4COUNT_EN, 0x4
// CLKOUT_EN, 0x8 FPOFF_MODE, 0x100 SLEEP_EN, 0x400 DEVPWR_SYNC, 0x10000 POFF_EXE).
//
// STAND-IN: a register store, but for POFF_EXE. The first word written after the chip is selected is the command
// (bit 31 = write, the rest the register's address); the transfers that follow store or return 32-bit words
// under that address. A register never written reads as 0. NOT MODELLED: the two timers do not run and the chip
// sets no flags of its own in CONTROL0. What is written is kept while the console is off, as the battery keeps
// it (Kept), and from one run of the emulator to the next in a file beside the console's other chips' contents
// (rtc_memory.bin).
//
// The seconds counter counts with the host's clock, also while the emulator is not running, as the battery keeps
// the real one counting. It starts from 0 the first time it is read (a chip whose battery was just put in); the
// console adds its own offset to it, so the date is set once in System Settings and then stays right.
// ASSUMPTION: writing the counter sets it.
class Rtc {
public:
    // Chip select went away: the next word written is a command again.
    void Deselect() { cmdActive_ = false; }
    // One 32-bit transfer while selected. `write`: the master shifts `data` out; `read`: it takes `data` in.
    void Transfer(bool write, bool read, uint32_t& data);
    // POFF_EXE was written: the chip has taken the console's power away.
    bool PowerOffAsked() const { return off_.load(std::memory_order_relaxed); }

    // `counterBase`: the counter is the host's time in seconds plus this, once `counting`.
    struct Kept { std::unordered_map<uint32_t, uint32_t> regs; int64_t counterBase = 0; bool counting = false; bool valid = false; };
    Kept kept;
    // Where the chip's contents are kept between runs; read now if the file is there.
    void LoadMemory(const std::string& file);

private:
    void SaveMemory() const;
    uint32_t Counter();
    std::string memoryFile_;
    bool cmdActive_ = false;
    uint32_t cmdAddr_ = 0;
    std::atomic<bool> off_{false};
};

} // namespace console
