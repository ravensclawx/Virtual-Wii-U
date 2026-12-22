#include "debug/switches.h"
#include "console/media_slots.h"
#include "console/drh/video.h"
#include "console/drh/wifi.h"
#include "air/world_clock.h"
#include <algorithm>
#include <atomic>
#include "console/latte/latte.h"
#include "console/memory.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>

namespace console {

Latte::Latte(Bus& bus)
    : bus_(bus), dspi_(bus), gpio_(seeprom_), nand_(bus), sd0_(bus, "SD0"), sd2Mlc_(bus, "MLC"), sd3_(bus, "SD3"),
      exi_(rtc_), aes_(bus), sha_(bus), sd1Wifi_(bus), ipcTrace_(bus), ahci_(bus, disc_), i2cPpc_(hdmi_), gpu_(bus) {
    // Retail Wii U Latte hardware defaults (HW_VERSION = Latte A5X / 0x21200010, chip rev, etc.)
    {
        static const char* kNames[3] = { "EHCI-0", "EHCI-1", "EHCI-2" };
        const bool usbTrace = debug::Value("usb.trace") != nullptr;
        for (int i = 0; i < 3; i++) {
            ehci_[i].name = kNames[i];
            ehci_[i].trace = usbTrace;
            ehci_[i].mem = [this](uint32_t addr, uint32_t len) -> uint8_t* { return bus_.GetPhysPtr(addr, len ? len : 1); };
        }
        static const char* kOhciNames[4] = { "OHCI-0:0", "OHCI-0:1", "OHCI-1:0", "OHCI-2:0" };
        for (int i = 0; i < 4; i++) {
            ohci_[i].name = kOhciNames[i];
            ohci_[i].trace = usbTrace;
            ohci_[i].mem = [this](uint32_t addr, uint32_t len) -> uint8_t* { return bus_.GetPhysPtr(addr, len ? len : 1); };
        }
        // The Bluetooth module: a full-speed device, so it lands on a companion controller.
        {
            const char* where = debug::Value("bt.port"); // "<controller>:<port>", for experiments
            int c = 1, p = 0; // the Bluetooth driver runs the controller at 0x0D060000 itself
            if (where && std::strlen(where) >= 3) { c = (where[0] - '0') & 3; p = (where[2] - '0') & 1; }
            btOhciController_ = c;
            btOhciPort_ = p;
            if (!debug::Value("bt.off")) ohci_[c].Attach(p, &bt_);
            bt_.trace = bt_.trace || debug::Value("bt.trace") != nullptr;
            btPassthrough_.trace = bt_.trace;
            bt_.wake = [this] { std::printf("[BT] a paired controller calls: the module asks the power controller\n"); smc_.Event(0x04); };
            bt_.Add(&remote_);
            bt_.Add(&proController_);
        }
        // The GamePad host chip (DRH) is wired to the third controller: see PowerDrh.
        // The USB drive goes into a rear port. ASSUMPTION: the rear ports are the first controller's (the one
        // the Wii had, whose companion at 0x0D060000 has the Bluetooth module) and the front ports the second's;
        // which of a controller's four ports is which socket is not known. IOSU's USB stack treats them alike.
        if (const char* where = debug::Value("usb.drive.port"); where && std::strlen(where) >= 3) {
            usbDriveController_ = std::min(where[0] - '0', 2) & 3; usbDrivePort_ = (where[2] - '0') & 3;
        }
        usbDrive_.traceCommands = debug::Value("usb.drive.trace") != nullptr;
        sdCard_.trace = sd0_.trace = debug::Value("sd.trace") != nullptr;
        MediaChanges();   // what is in the slot and the port when the console is switched on
    }
    // The DSP's interrupt line and its output periods. Output 1 is the TV, output 0 is the GamePad, whose sound
    // also goes to the GamePad host chip.
    hdmi_.trace = debug::On("i2c.trace");
    dspi_.irqChanged = [this]() { UpdateDspIrq(); };
    dspi_.periodDone = [this](const TvBlock& tv, int tvChannels, const AudioBlock& pad) {
        if (audioCb_) audioCb_(tv, tvChannels, pad);
        if (drh_) drh_->AudioIn(pad.data(), 144);   // the GamePad's sound goes to the DRH
    };
    gpio_.pinsChanged = [this]() { UpdateDrhResetPin(); };
    // Debug only: what the software says through the mailboxes (ipc_trace.h).
    ipc_.trace = [this](bool fromArm, uint32_t core, uint32_t msg) {
        if (fromArm) ipcTrace_.Reply(core, msg);
        else if (ipcTrace_.Request(core, msg)) { relaunchArmed = true; lateTrace_ = 1500; }
    };
    regs_[0x0D800214] = 0x00000021; // HW_VERSION (0x21 -> triggers LT_CHIPREVID Latte detection)
    regs_[0x0D8005A0] = 0xCAFE0050; // LT_CHIPREVID (Retail Wii U Latte A5X)
    gpu_.SetIrqCallback([this]() {
        // Latte GPU IH IRQ: PI_INTSR_COREn bit 23 (0x00800000)!
        for (uint32_t c = 0; c < 3; c++) {
            if (piIntmrPpc_[c] & 0x00800000u) piIntsrPpc_[c] |= 0x00800000u;
        }
    });
}

bool Latte::LoadOTP(const std::string& otpPath) {
    std::ifstream f(otpPath, std::ios::binary);
    if (!f.is_open()) return false;
    Otp::Contents otp = otp_.Data();
    f.read((char*)otp.data(), otp.size());
    otp_.SetData(otp);
    disc_.PairWith(otp_.Data().data(), seeprom_.Data().data());
    std::printf("[HW] Loaded OTP (%s, %zu bytes)\n", otpPath.c_str(), otp.size());
    // What the Bluetooth module and the Wii Remote keep is in files beside the console's other chips' contents.
    const std::string dir = otpPath.substr(0, otpPath.find_last_of('/') + 1);
    if (!rtc_.kept.valid) rtc_.LoadMemory(dir + "rtc_memory.bin");
    bt_.LoadMemory(dir + "bt_module_memory.bin");
    remote_.LoadMemory(dir + "wii_remote_memory.bin");
    proController_.LoadMemory(dir + "pro_controller_memory.bin");
    LoadControllerTables(dir + "extension_cipher.bin");
    return true;
}

bool Latte::LoadSEEPROM(const std::string& seepromPath) {
    std::ifstream f(seepromPath, std::ios::binary);
    if (!f.is_open()) return false;
    Seeprom::Contents seeprom = seeprom_.Data();
    f.read((char*)seeprom.data(), seeprom.size());
    seeprom_.SetData(seeprom);
    disc_.PairWith(otp_.Data().data(), seeprom_.Data().data());
    std::printf("[HW] Loaded SEEPROM (%s, %zu bytes)\n", seepromPath.c_str(), seeprom.size());
    return true;
}

bool Latte::EnableBluetoothPassthrough(uint16_t vid, uint16_t pid, const std::string& memoryFile) {
    Hold g(*this);
    if (debug::Value("bt.off")) return false;
    std::string err;
    if (!btPassthrough_.Open(vid, pid, memoryFile, err)) {
        std::printf("[BT-USB] Could not open USB Bluetooth adapter (%04X:%04X): %s — falling back to built-in Bluetooth\n",
                    vid, pid, err.c_str());
        btPassthroughActive_ = false;
        ohci_[btOhciController_].Attach(btOhciPort_, &bt_);
        return false;
    }
    btPassthroughActive_ = true;
    ohci_[btOhciController_].Attach(btOhciPort_, &btPassthrough_);
    btPassthrough_.trace = btPassthrough_.trace || debug::Value("bt.trace") != nullptr;
    return true;
}

// The SATA block's interrupt line into Latte's second bank for the ARM (bit 6).
void Latte::SataInterrupt() {
    if ((sataInt_ | (ahci_.Interrupt() ? 8u : 0u)) & sataIntMask_) intsrLatteArm_ |= (1u << 6);
}

void Latte::RunDeferred() {
    std::vector<uint8_t> todo;
    { Hold g(*this); todo.swap(deferred_); deferredPending_.store(false); }
    for (uint8_t k : todo) {
        if (k == 1) espressoAwake_ = espressoResetCb_ && espressoResetCb_();
        else {
            espressoAwake_ = false;
            if (espressoHaltCb_) espressoHaltCb_();
        }
    }
}

void Latte::PressPower() {
    Hold g(*this);
    if (bus_.CompatWindow()) wiiPowerTicks_ = 18984; // assume a 10 ms conditioned pulse
    else smc_.Event(0x40);
    UpdatePowerPin();
}

void Latte::UpdatePowerPin() {
    gpio_.SetInput(0, bus_.CompatWindow() ? wiiPowerTicks_ != 0 : !smc_.Line());
}

void Latte::Tick(uint32_t cycles) {
    Hold g(*this);
    if (gpu_.TakeWorkerIrq()) { // interrupt raised by the GPU thread since the last tick
        for (uint32_t c = 0; c < 3; c++) {
            if (piIntmrPpc_[c] & 0x00800000u) piIntsrPpc_[c] |= 0x00800000u;
        }
    }
    if (bus_.CompatWindow()) wiiVi_.Tick(cycles ? cycles : 1);
    const bool alarm = timer_.Advance(cycles > 0 ? cycles : 1);
    world_clock_add_ticks(cycles > 0 ? cycles : 1);   // the emulated world's clock counts this timer's periods
    if (alarm) {
        intsrArm_ |= (1u << 0); // IRQ 0 = Timer alarm
    }
    if (btPassthroughActive_) {
        for (btTime_ += cycles ? cycles : 1; btTime_ >= 1898u; btTime_ -= 1898u) btPassthrough_.Millisecond();
    } else {
        bt_.SetStandalone(gpio_.DrivenLow(27));
        for (btTime_ += cycles ? cycles : 1; btTime_ >= 1898u; btTime_ -= 1898u) bt_.Millisecond(); // 1898 timer periods a millisecond
    }
    // The disc slot. A disc going in: the drive's signal to the SATA block (bit 0), and to the power controller.
    if ((slotPoll_ += cycles) >= 200000u) {
        slotPoll_ = 0;
        if (disc_.SlotChanged()) { sataInt_ |= 1u; SataInterrupt(); smc_.Event(0x10); }
        MediaChanges();
    }
    // Wii mode routes the active-high power switch to pin 0.
    wiiPowerTicks_ -= std::min(wiiPowerTicks_, cycles);
    UpdatePowerPin();
    if (gpio_.Interrupt()) intsrArm_ |= (1u << 11);
    if (sd1Wifi_.PollNetwork()) {
        intsrArm_ |= (1u << 8); // IRQ 8 = SD1 (Wi-Fi incoming packets)
    }
    // USB 2.0 host controllers: interrupt lines 4, 34 and 36 (seen in the order the system unmasks them)
    if (drh_) {
        const int change = drh_->Advance(cycles > 0 ? cycles : 1);
        if (change) { std::printf("[DRH] firmware pull-up %s\n", change > 0 ? "on: device attached" : "off: device detached"); ehci_[2].Attach(0, change > 0 ? drh_.get() : nullptr); }
    }
    if (sd0_.HasIRQ()) intsrArm_ |= (1u << 7);   // the slot's interrupt line is a level (a card going in or out raises it)
    if (ehci_[0].Tick(cycles)) intsrArm_ |= (1u << 4);
    if (ehci_[1].Tick(cycles)) intsrLatteArm_ |= (1u << 2);
    if (ehci_[2].Tick(cycles)) intsrLatteArm_ |= (1u << 4);
    if (ohci_[0].Tick(cycles)) intsrArm_ |= (1u << 5);
    if (ohci_[1].Tick(cycles)) intsrArm_ |= (1u << 6);
    if (ohci_[2].Tick(cycles)) intsrLatteArm_ |= (1u << 3);
    if (ohci_[3].Tick(cycles)) intsrLatteArm_ |= (1u << 5);
    if (espressoAwake_) {
        dspi_.Tick(cycles); // the DSP's pace and interrupt, the sound outputs' periods
        // 59.94 refreshes a second (60000/1001) of the 1.8984375 MHz LT_TIMER: one every 31672.27 ticks, kept in
        // halves of 1/60000 tick so no fraction is lost. The rate is the one the GamePad's own firmware expects
        // of the pictures sent to it (its display table at LVC 0xb04f4 gives 16683 us a frame, and it can only
        // follow a source within about 200 parts in a million of that).
        // ASSUMPTION: the TV output's refresh is taken to be the same; it is not read from the display registers.
        static uint64_t s_vsyncAccum = 0;
        s_vsyncAccum += uint64_t(cycles) * 120000u;
        if (s_vsyncAccum >= 3800671875ull) {
            s_vsyncAccum -= 3800671875ull;
            gpu_.EmitVsync();
            if (drh_) {
                bool have = false;
                if (DrhEncoding() && drhCaptureCb_) have = drhCaptureCb_(drhPicture_);
                drh_->VideoFrame(have && drhPicture_.size() == size_t(854) * 480 * 4 ? drhPicture_.data() : nullptr, 854 * 4);
            }
        }
    }
}

void Latte::FastForwardToAlarm() {
    Hold g(*this);
    if (HasPendingIRQ()) return;
    if (espressoAwake_) {
        // Never teleport LT_TIMER past Espresso while PowerPC cores are running!
        if (!timeSlaved_) Tick(1);
        return;
    }
    if ((intmrArm_ | intmrLatteArm0_) & 1u) {
        const uint32_t alarm = timer_.Alarm(), now = timer_.Value();
        if (int32_t(alarm - now) > 0 && uint32_t(alarm - now) < 0x10000000u) {
            // USB transfers can wake Starbuck before the alarm, even while
            // Espresso is in reset. Step at most one EHCI microframe so
            // the controllers see elapsed time and can raise their IRQs.
            Tick(std::min(237u, alarm - now));
        } else {
            Tick(1024);
        }
    }
}

bool Latte::HasPendingIRQ() const {
    if (bus_.CompatWindow()) return (intsrArm_ & intmrArm_) != 0;
    return ((intsrArm_ & (intmrArm_ | intmrLatteArm0_)) != 0) ||
           ((intsrLatteArm_ & (intmrLatteArm_ | intmrLatteArm1_)) != 0);
}

bool Latte::HasPpcPendingIRQ(uint32_t core) const {
    if (core >= 3) return false;
    if (bus_.CompatWindow()) {
        return core == 1 && (WiiInterrupts() & piIntmrPpc_[1]);
    }
    bool latteIrq = ((intsrAllPpc_[core] & intmrAllPpc_[core]) != 0) ||
                    ((intsrLattePpc_[core] & intmrLattePpc_[core]) != 0);
    uint32_t piSr = piIntsrPpc_[core] | (latteIrq ? 0x01000000u : 0u);
    return (piSr & piIntmrPpc_[core]) != 0;
}

void Latte::WriteGather(uint32_t core, uint32_t size, uint32_t val) {
    if (core >= 3) return;
    // Every GX2 command word comes through here: keep direct pointers to the three pipe registers
    // (references into an unordered_map stay valid) instead of hashing on each write.
    uint32_t** r = wgRegs_[core];
    if (__builtin_expect(!r[0], 0)) {
        Hold g(*this); // the register table itself is shared
        uint32_t regBase = 0x0C000040u + core * 0x10u;
        r[0] = &regs_[regBase + 0x0];
        r[1] = &regs_[regBase + 0x4];
        r[2] = &regs_[regBase + 0x8];
    }
    uint32_t base = *r[0] & ~0x1Fu;
    uint32_t end  = *r[1] & ~0x1Fu;
    uint32_t& wp  = *r[2];
    if (wp == 0) return;
    if (size == 4) {
        uint8_t* p = (wp < 0x0C000000u || wp >= 0x10000000u) ? bus_.GetPhysPtr(wp, 4) : nullptr;
        if (p) {
            p[0] = uint8_t(val >> 24); p[1] = uint8_t(val >> 16); p[2] = uint8_t(val >> 8); p[3] = uint8_t(val);
        } else {
            bus_.Write32(wp, val);
        }
    }
    else if (size == 2) bus_.Write16(wp, uint16_t(val));
    else if (size == 1) bus_.Write8(wp, uint8_t(val));
    wp += size;
    if (end > base && wp >= end) wp = base;
}

// A register without a model is a stored word, and its first accesses are logged. A block that only stores a
// register is logged the same way (Stored).
void Latte::TraceRead(uint32_t paddr, uint32_t val) {
    if (paddr < 0x0D8B0000u || paddr >= 0x0D8C0000u) {
        static std::unordered_map<uint32_t, uint32_t> s_rdCnt;
        if (s_rdCnt[paddr]++ < 3)
            std::printf("[MMIO RD] 0x%08x -> 0x%08x\n", paddr, val);
    }
}

void Latte::TraceWrite(uint32_t paddr, uint32_t val) {
    if (paddr < 0x0D8B0000u || paddr >= 0x0D8C0000u) {
        static std::unordered_map<uint32_t, uint32_t> s_wrCnt;
        if (s_wrCnt[paddr]++ < 3)
            std::printf("[MMIO WR] 0x%08x <- 0x%08x\n", paddr, val);
    }
}

static bool I2cTraceOn() {
    static const bool on = debug::Value("i2c.trace") != nullptr;
    return on;
}

static bool AudioTraceOn() {
    static const bool on = debug::Value("audio.trace") != nullptr;
    return on;
}
static bool AudioFormatOn() {
    static const bool on = debug::Value("audio.format") != nullptr;
    return on;
}
static bool IsAudioReg(uint32_t a) {
    return (a >= 0x0C280000u && a < 0x0C2800E0u) || (a >= 0x0C005000u && a < 0x0C005040u) ||
           (a >= 0x0C006C00u && a < 0x0C006C40u) || (a >= 0x0D006C00u && a < 0x0D006C40u) || (a >= 0x0D006E00u && a < 0x0D006E20u);
}

uint32_t Latte::Read32(uint32_t paddr) {
    Hold g(*this);
    const uint32_t v = Read32Impl(paddr);
    if (__builtin_expect(I2cTraceOn(), 0) && paddr >= 0x0D000250u && paddr < 0x0D000270u)
        std::printf("[I2C-PPC RD] 0x%08x -> 0x%08x\n", paddr, v);
    if (lateTrace_ && paddr >= 0x0D040000u && paddr < 0x0D160000u && (paddr != lateLast_ || v != lateLastVal_)) {
        lateTrace_--; lateLast_ = paddr; lateLastVal_ = v; std::printf("[LATE] read %08x -> %08x\n", paddr, v);
    }
    return v;
}

// Wii drive interface: the Wii's own command words, carried to the same optical drive as Cafe's packet
// commands (in their packet form where IOSU has one: 12 -> F5, A8 -> E8, DA). STAND-IN: completion is
// immediate, with status latched until W1C. The commands are the Wii drive's as publicly described
// (https://wiibrew.org/wiki/Hardware/Drive_Interface): 12 inquiry, A8 read (where in units of four bytes, how
// many bytes; the same word with 0x40 reads the disc's ID), DA the burst cutting area, E0 the error of the last
// command (in the immediate register), E3 stop motor, AB seek, E4 audio buffer set-up. The DVD-Video commands
// (A4, AD and the rest) are refused, as a retail drive refuses them: error 05/20/00.
void Latte::WriteWiiDi(unsigned i, uint32_t value) {
    auto& status = wiiDi_[0];
    if (i == 0) status = (status & 0x54 & ~value) | (value & 0x2A);
    else if (i == 1) wiiDi_[1] = (wiiDi_[1] & 4 & ~value) | (value & 2);
    else if (i == 5 || i == 6) wiiDi_[i] = value & 0x1FFFFFE0;
    else wiiDi_[i] = value;
    if (i == 7 && (value & 1)) {
        const unsigned op = wiiDi_[2] >> 24;
        const bool dma = (value & 6) == 2;   // DMA, drive to memory
        const uint32_t length = wiiDi_[6];
        bool success = false;
        // A packet to the drive whose data goes to memory by DMA.
        auto toMemory = [&](DiscDrive::Request& req) {
            req.ata = 0xA0;
            req.room = length;
            auto* dst = dma && length ? bus_.GetPhysPtr(wiiDi_[5], length) : nullptr;
            if (!dst) { wiiDiError_ = 0x052400; return; }
            const auto answer = disc_.Command(req);
            if (answer.status & 1) { wiiDiError_ = disc_.LastSense(); return; }
            std::memcpy(dst, answer.data.data(), std::min<size_t>(answer.data.size(), length));
            wiiDi_[5] += length;
            wiiDi_[6] = 0;
            success = true;
        };
        if (op != 0xE0) wiiDiError_ = 0;
        DiscDrive::Request req{};
        switch (op) {
        case 0x12: req.cdb[0] = 0xF5; if (length == 32) toMemory(req); else wiiDiError_ = 0x052400; break;
        case 0xA8: {
            const uint32_t at = wiiDi_[3], size = wiiDi_[4];
            req.cdb[0] = 0xE8; req.cdb[3] = uint8_t(wiiDi_[2]);
            for (int b = 0; b < 4; b++) { req.cdb[4 + b] = uint8_t(at >> (24 - 8 * b)); req.cdb[8 + b] = uint8_t(size >> (24 - 8 * b)); }
            if (size > length) wiiDiError_ = 0x052400; else toMemory(req);
            break;
        }
        case 0xDA: req.cdb[0] = 0xDA; toMemory(req); break;
        case 0xE0: wiiDi_[8] = wiiDiError_ ? wiiDiError_ : disc_.DiscIn() ? 0 : 0x023A00; success = true; break;
        case 0xE3: case 0xAB: case 0xE4: success = true; break;
        default: wiiDiError_ = 0x052000; break;
        }
        wiiDi_[7] &= ~1u;
        status |= success ? 0x10u : 4u;
        if (debug::Value("vwii.trace") || debug::Value("odd.trace"))
            std::printf("[Wii DI] command %08x %08x %08x to %08x length %x control %x -> status %x error %06x\n", wiiDi_[2], wiiDi_[3],
                        wiiDi_[4], wiiDi_[5], length, value, status, wiiDiError_);
    }
    if ((status & (status << 1) & 0x54) || (wiiDi_[1] & 6) == 6) intsrArm_ |= 1u << 18;
}

uint32_t Latte::Read32Impl(uint32_t paddr) {
    if (bus_.CompatWindow()) {
        if ((paddr & ~0x800000u) >= 0x0D006000u && (paddr & ~0x800000u) < 0x0D006028u) {
            const unsigned i = (paddr & 63) / 4;
            return wiiDi_[i] | (i == 1 && !disc_.DiscIn() ? 1u : 0u);
        }
        if (paddr == 0x0C000000u || paddr == 0x0C001008u || (paddr >= 0x0C00300Cu && paddr <= 0x0C003018u))
            return wiiGx_.Read(paddr);
        if (paddr >= 0x0D006814u && paddr < 0x0D00683Cu) {
            const auto offset = paddr - 0x0D006814u;
            return expansion_[offset / 0x14].Read32(offset % 0x14);
        }
        if (paddr >= 0x0C002000u && paddr < 0x0C002080u) return wiiVi_.Read(paddr & 127);
        if (paddr >= 0x0C005020u && paddr <= 0x0C005028u) return dspi_.Read32(paddr);
        const uint32_t shared = paddr & ~0x00800000u;
        if (shared >= 0x0D000000u && shared < 0x0D000010u) return wiiIpc_.Read32(shared & 15);
        if (shared == 0x0D000030u) return intsrAllPpc_[1];
        if (shared == 0x0D000034u) return intmrAllPpc_[1];
        if (paddr == 0x0D006434u) return siControl_;
        if (paddr == 0x0D006438u) return siStatus_;
        // The active-low reset switch is released. Bit 16 is a pin
        // level only, separate from the interrupt sources and their mask.
        if (paddr == 0x0C003000u) return WiiInterrupts() | 0x10000u;
        if (paddr == 0x0C003004u) return piIntmrPpc_[1];
    }
    if (__builtin_expect(AudioTraceOn(), 0) && IsAudioReg(paddr)) {
        static uint32_t n = 0, lastA = 0, rep = 0;
        if (paddr == lastA) rep++; else { if (rep > 3) std::printf("[AUD] ... %u more reads of %08x\n", rep - 3, lastA); rep = 0; lastA = paddr; }
        if (rep < 3 && n++ < 4000) std::printf("[AUD] RD %08x\n", paddr);
    }
    // Espresso PI per-core interrupt controllers (0x0C000078..0x0C00008F):
    // Core 0: 78=INTSR, 7C=INTMR; Core 1: 80=INTSR, 84=INTMR; Core 2: 88=INTSR, 8C=INTMR
    // Bit 24 (0x01000000) is the Latte interrupt cascade line!
    if (paddr >= 0x0C000078u && paddr < 0x0C000090u) {
        uint32_t core = (paddr - 0x0C000078u) >> 3;
        if ((paddr & 4u) == 0) {
            bool latteIrq = ((intsrAllPpc_[core] & intmrAllPpc_[core]) != 0) ||
                            ((intsrLattePpc_[core] & intmrLattePpc_[core]) != 0);
            return piIntsrPpc_[core] | (latteIrq ? 0x01000000u : 0u);
        }
        return piIntmrPpc_[core];
    }
    // Latte GPU (AMD R700 / Evergreen) MMIO aperture: 0x0C200000..0x0C27FFFF
    if (paddr >= 0x0C200000u && paddr < 0x0C280000u)
        return gpu_.Read32(paddr - 0x0C200000u);
    // On Latte, PPC accesses IPC mailboxes at 0x0D000400..0x0D00042F (alias of 0x0D800400..0x0D80042F)
    if (paddr >= 0x0D000400u && paddr < 0x0D000430u) paddr |= 0x00800000u;
    // Latte PPC Interrupt Controllers (Cores 0..2 at 0x0D000440..0x0D00046F):
    // +0x00: INTSR_ALL, +0x04: INTSR_LT, +0x08: INTMR_ALL, +0x0C: INTMR_LT
    if (paddr >= 0x0D000440u && paddr < 0x0D000470u) {
        uint32_t core = (paddr - 0x0D000440u) >> 4;
        uint32_t reg  = paddr & 0xFu;
        if (reg == 0x0) return intsrAllPpc_[core];
        if (reg == 0x4) return intsrLattePpc_[core];
        if (reg == 0x8) return intmrAllPpc_[core];
        if (reg == 0xC) return intmrLattePpc_[core];
        return 0;
    }
    // Trusted AHB mirror for NAND (0x0D81xxxx), AES (0x0D82xxxx), SHA (0x0D83xxxx)
    if (paddr >= 0x0D810000u && paddr < 0x0D840000u) paddr -= 0x00800000u;
    if (paddr >= 0x0D010000u && paddr < 0x0D010100u)
        return nand_.Read32(paddr - 0x0D010000u);
    // EHCI Host Controllers (0x0D040000, 0x0D120000, 0x0D140000)
    if (paddr >= 0x0D040000u && paddr < 0x0D040100u) return ehci_[0].Read32(paddr & 0xFFu);
    if (paddr >= 0x0D120000u && paddr < 0x0D120100u) return ehci_[1].Read32(paddr & 0xFFu);
    if (paddr >= 0x0D140000u && paddr < 0x0D140100u) return ehci_[2].Read32(paddr & 0xFFu);
    // OHCI Host Controllers (0x0D050000, 0x0D060000, 0x0D130000, 0x0D150000)
    if ((paddr >= 0x0D050000u && paddr < 0x0D050100u) ||
        (paddr >= 0x0D060000u && paddr < 0x0D060100u) ||
        (paddr >= 0x0D130000u && paddr < 0x0D130100u) ||
        (paddr >= 0x0D150000u && paddr < 0x0D150100u)) {
        const uint32_t v = ohci_[OhciIndex(paddr)].Read32(paddr & 0xFFu);
        { static const bool t = debug::Value("usb.trace") != nullptr; static uint32_t n = 0, lastA = 0, lastV = 0;
          if (t && (paddr & 0xFFFFFF00u) == 0x0D060000u && n < 400u && (paddr != lastA || v != lastV)) { n++; lastA = paddr; lastV = v; std::printf("[USB] OHCI 0d060000 read %02x -> %08x\n", paddr & 0xFFu, v); } }
        return v;
    }
    // AHCI SATA ODD Controller (0x0D160400..0x0D1605FF)
    if (paddr >= 0x0D160400u && paddr < 0x0D160600u) return ahci_.Read32(paddr - 0x0D160400u);
    // The SATA block's own interrupt registers, around the AHCI controller (IOSU 0x107c8168): 0x800 what is
    // asking (bit 0: a disc went in, written with 1 to clear; bit 3: the AHCI port, for as long as it asks),
    // 0x804 which of them may interrupt.
    if (paddr == 0x0D160800u) return sataInt_ | (ahci_.Interrupt() ? 8u : 0u);
    if (paddr == 0x0D160804u) return sataIntMask_;
    // The disc drive's cover signal, in the register the Wii had it in (IOSU 0x107be500): bit 0 set = no disc.
    if (paddr == 0x0D006004u) return disc_.DiscIn() ? 0u : 1u;
    // SDHCI Controllers (0x0D070000=SD0, 0x0D100000=MLC eMMC, 0x0D110000=SD3)
    if (paddr >= 0x0D070000u && paddr < 0x0D070100u) return sd0_.Read32(paddr - 0x0D070000u);
    if (paddr >= 0x0D100000u && paddr < 0x0D100100u) return sd2Mlc_.Read32(paddr - 0x0D100000u);
    if (paddr >= 0x0D110000u && paddr < 0x0D110100u) return sd3_.Read32(paddr - 0x0D110000u);
    if (paddr >= 0x0D080000u && paddr < 0x0D080100u) return sd1Wifi_.Read32(paddr - 0x0D080000u);
    // Latte PPC <-> Starbuck IPC Mailboxes (Cores 0..2: 0x0D800400..0x0D80042F)
    if (paddr >= 0x0D800400u && paddr < 0x0D800430u) return ipc_.Read32(paddr - 0x0D800400u);
    switch (paddr) {
    // The DSP's mailboxes and control register, and the sound-output registers it gives a meaning to on reading.
    case 0x0C005000: case 0x0C280000:
    case 0x0C005004: case 0x0C280004:
    case 0x0C005034: case 0x0C280034:
    case 0x0C005038: case 0x0C280038:
    case 0x0C280044: case 0x0C280048:
    case 0x0C005008: case 0x0C280008:
        return dspi_.Read32(paddr);
    // The other sound-output registers read back as written.
    case 0x0C005030: case 0x0C280030: case 0x0C280050: case 0x0C280040: case 0x0C280054:
        return Stored(paddr, dspi_.Read32(paddr));
    case 0x0C006C08: // AI_AISCNT (Audio Interface 48 kHz sample counter, Wii alias)
    case 0x0D006C08: // AI_TV_AISCNT (48 kHz sample counter)
    case 0x0D006C28: // AI_DRC_AISCNT (48 kHz sample counter)
        // Exact 48 kHz from 1.8984375 MHz LT_TIMER: 1,898,437.5 / 48,000 = 10125 / 256.
        return uint32_t((uint64_t(timer_.Value()) * 256u) / 10125u);
    case 0x0D006800: case 0x0D006804: case 0x0D006808: case 0x0D00680C: case 0x0D006810: // EXI0
        return exi_.Read32(paddr - 0x0D006800u);
    case 0x0D020000: case 0x0D020004: case 0x0D020008: // AES
        return aes_.Read32(paddr - 0x0D020000u);
    case 0x0D030000: case 0x0D030004: case 0x0D030008: case 0x0D03000C: case 0x0D030010: case 0x0D030014: case 0x0D030018: // SHA
        return sha_.Read32(paddr - 0x0D030000u);
    case 0x0D800010: // LT_TIMER (1.8984375 MHz)
    case 0x0D800014: // LT_ALARM
        return timer_.Read32(paddr - 0x0D800010u);
    case 0x0D800038: // LT_INTSR_ARM
    case 0x0D800470: // LT_INTSR_ALLX_ARM_0
        return intsrArm_;
    case 0x0D80003C: // LT_INTMR_ARM
        return intmrArm_;
    case 0x0D800448: // LT_INTSR_ALLX_ARM
    case 0x0D800474: // LT_INTSR_ALLX_ARM_1
        return intsrLatteArm_;
    case 0x0D80044C: // LT_INTMR_ALLX_ARM
        return intmrLatteArm_;
    case 0x0D800478: // LT_INTMR_ALLX_ARM_0
        return intmrLatteArm0_;
    case 0x0D80047C: // LT_INTMR_ALLX_ARM_1
        return intmrLatteArm1_;
    case 0x0D8000E0: // LT_GPIO_OUT
    case 0x0D8000E8: // LT_GPIO_IN
    case 0x0D8000EC: case 0x0D8000F0: case 0x0D8000F4: // LT_GPIO_INTLVL, INTFLAG, INTMASK
        UpdatePowerPin();
        return gpio_.Read32(paddr - 0x0D8000C0u);
    case 0x0D8000DC: // LT_GPIO_ENABLE
    case 0x0D8000E4: // LT_GPIO_DIR
        return Stored(paddr, gpio_.Read32(paddr - 0x0D8000C0u));
    case 0x0D000530: case 0x0D000534: // PPC GPIO interrupt status and mask
        return Stored(paddr, gpio_.ReadPpc32(paddr - 0x0D000530u));
    case 0x0D8001F0: // LT_OTPDATA
        return otp_.Read32(paddr - 0x0D8001ECu);
    case 0x0D00025C: // LT_I2C_PPC_READ_DATA
        return i2cPpc_.Read32(paddr - 0x0D000250u);
    case 0x0D000250: case 0x0D000254: case 0x0D000258: case 0x0D000260: case 0x0D000264: // LT_I2C_PPC clock, data, control, interrupt mask and status
        return Stored(paddr, i2cPpc_.Read32(paddr - 0x0D000250u));
    case 0x0D80057C: // LT_I2C_READ_DATA
        return i2cSmc_.Read32(paddr - 0x0D800570u);
    case 0x0D800578: case 0x0D800580: case 0x0D800584: // LT_I2C control, interrupt mask and status
        return Stored(paddr, i2cSmc_.Read32(paddr - 0x0D800570u));
    case 0x0D800624: { // Latte indirect PLL/system register data
        uint32_t sel = regs_[0x0D800620];
        auto it = indirectRegs_.find(sel);
        return it != indirectRegs_.end() ? it->second : 0;
    }
    case 0x0D80018C: {
        // ASSUMPTION: during Wii IOS cache invalidation the low nibble
        // reports the granted AHB master. Model synchronous arbitration.
        uint32_t value = regs_[paddr];
        if (!bus_.CompatWindow()) return value;
        const uint32_t spare = regs_[0x0D800188];
        const bool grant9 = (spare & 0x02010000) == 0x02000000 &&
                            (regs_[0x0D800124] & 0x7C0) == 0x280 &&
                            (regs_[0x0D800134] & 0x400);
        return (value & ~0xFu) | (grant9 ? 9u : 0u);
    }
    case 0x0D8B0850: // AHMN AHB flush busy bits (0 = all flushed/ready)
        return 0;
    case 0x0D8B4228: // Wii IOS polls the lower halfword for an acknowledgement.
        return bus_.CompatWindow() ? regs_[paddr] : 0;
    default: {
        if (paddr >= 0x0D8B0900u && paddr < 0x0D8B4000u) {
            // AHMN MEM0/MEM1/MEM2 protection config registers: bit 31 = ready/done
            auto it = regs_.find(paddr);
            return ((it != regs_.end()) ? it->second : 0u) | 0x80000000u;
        }
        auto it = regs_.find(paddr);
        uint32_t val = (it != regs_.end()) ? it->second : 0;
        TraceRead(paddr, val);
        return val;
    }
    }
}

void Latte::Write32(uint32_t paddr, uint32_t val) {
    Hold g(*this);
    static const bool traceCompat = debug::Value("vwii.trace") != nullptr;
    if (traceCompat && bus_.CompatWindow() && compatWrites_ < 100000 &&
        paddr != 0x0D8B4228u && paddr != 0x0D800014u && paddr != 0x0D800038u &&
        (paddr < 0x0D010000u || paddr >= 0x0D040000u || compatWrites_ < 2000)) {
        if ((paddr == 0x0D000000u || paddr == 0x0D800008u) && val >= 0x10000000u && val < 0x14000000u) {
            const auto cmd = bus_.Read32(val), request = bus_.Read32(val + 12);
            if (paddr == 0x0D000000u && (cmd == 1 || (cmd == 6 && (request == 3 || request == 7 || request == 9)))) {
                const uint32_t addr = cmd == 1 ? request : bus_.Read32(val + 16);
                if (const auto* path = bus_.GetPhysPtr(addr, 72)) {
                    if (cmd == 6 && (request == 3 || request == 9)) path += 6;
                    if (*path == '/') {
                        char name[65]{};
                        for (unsigned i = 0; i < 64 && path[i]; ++i)
                            name[i] = path[i] >= 32 && path[i] < 127 ? char(path[i]) : '?';
                        std::printf("[Wii FS] %08x %s\n", val, name);
                    }
                }
            }
            std::printf("[Wii IPC] %s %08x cmd=%x result=%08x fd=%x request=%x\n",
                        paddr == 0x0D000000u ? "send" : "recv", val, bus_.Read32(val),
                        bus_.Read32(val + 4), bus_.Read32(val + 8), bus_.Read32(val + 12));
        }
        ++compatWrites_;
        std::printf("[Wii] %08x <- %08x irq %08x mask %08x\n", paddr, val, intsrArm_, intmrArm_);
    }
    if (__builtin_expect(AudioFormatOn(), 0) && IsAudioReg(paddr) && (paddr & 0xFFFFFF00u) != 0x0C005000u) {
        // audio.format: a sound register takes a new value. Left out: the mailboxes, the control register (its
        // interrupt bits change every period) and the address bits of the address registers.
        const uint32_t off = paddr & 0xFFu;
        const bool dsp = (paddr >> 16) == 0x0C28u;
        uint32_t shown = val;
        if (dsp && (off == 0x30u || off == 0x40u)) shown &= 0xE000001Fu;
        if (dsp && (off == 0x50u || off == 0x54u)) shown &= ~0x00070000u;
        static std::unordered_map<uint32_t, uint32_t> last;
        if (!(dsp && off < 0x0Cu)) {
            auto it = last.find(paddr);
            if (it == last.end() || it->second != shown) { std::printf("[AUD] %08x <- %08x\n", paddr, shown); last[paddr] = shown; }
        }
    }
    if (__builtin_expect(AudioTraceOn(), 0) && IsAudioReg(paddr)) {
        static uint32_t n = 0;
        if (n++ < 6000) std::printf("[AUD] WR %08x = %08x\n", paddr, val);
    }
    if (__builtin_expect(I2cTraceOn(), 0) &&
        ((paddr >= 0x0D000250u && paddr < 0x0D000270u) ||
         (paddr >= 0x0D000440u && paddr < 0x0D000470u && (paddr & 0xFu) >= 0x8u))) {
        std::printf("[I2C-PPC WR] 0x%08x <- 0x%08x\n", paddr, val);
    }
    if (bus_.CompatWindow()) {
        if ((paddr & ~0x800000u) >= 0x0D006000u && (paddr & ~0x800000u) < 0x0D006028u) {
            WriteWiiDi((paddr & 63) / 4, val);
            return;
        }
        if (paddr == 0x0C000000u || paddr == 0x0C001008u || (paddr >= 0x0C00300Cu && paddr <= 0x0C003018u)) {
            wiiGx_.Write(paddr, val);
            return;
        }
        if (paddr >= 0x0D006814u && paddr < 0x0D00683Cu) {
            const auto offset = paddr - 0x0D006814u;
            if (expansion_[offset / 0x14].Write32(offset % 0x14, val)) intsrArm_ |= 1u << 20;
            return;
        }
        if (paddr >= 0x0C002000u && paddr < 0x0C002080u) {
            wiiVi_.Write(paddr & 127, val);
            return;
        }
        if (paddr >= 0x0C005020u && paddr <= 0x0C005028u) {
            dspi_.Write32(paddr, val);
            return;
        }
        const uint32_t shared = paddr & ~0x00800000u;
        if (shared >= 0x0D000000u && shared < 0x0D000010u) {
            wiiIpc_.Write32(shared & 15, val);
            if (wiiIpc_.ArmLine(0)) intsrArm_ |= 0x80000000u;
            if (wiiIpc_.PpcLine(0)) intsrAllPpc_[1] |= 0x40000000u;
            return;
        }
        if (shared == 0x0D000030u) {
            intsrAllPpc_[1] &= ~val;
            if (wiiIpc_.PpcLine(0)) intsrAllPpc_[1] |= 0x40000000u;
            return;
        }
        if (shared == 0x0D000034u) { intmrAllPpc_[1] = val; return; }
        if (paddr == 0x0D006434u) {
            // The Wii U has no wired GameCube pads. A serial transfer to
            // any of the four sockets completes with a no-response error.
            const uint32_t pending = siControl_ & 0x80000000u & ~val;
            siControl_ = (val & 0x487F7F06u) | pending;
            if (val & 1) {
                const unsigned channel = (val >> 1) & 3;
                siStatus_ |= 0x08000000u >> (8 * channel);
                siControl_ |= 0xA0000000u; // TCINT and COMERR, TSTART cleared
            }
            return;
        }
        if (paddr == 0x0D006438u) { siStatus_ &= ~val; return; }
        if (paddr == 0x0C003000u) { piIntsrPpc_[1] &= ~val; return; }
        if (paddr == 0x0C003004u) { piIntmrPpc_[1] = val; return; }
    }
    // Espresso PI per-core interrupt controllers (0x0C000078..0x0C00008F)
    if (paddr >= 0x0C000078u && paddr < 0x0C000090u) {
        uint32_t core = (paddr - 0x0C000078u) >> 3;
        if ((paddr & 4u) == 0) piIntsrPpc_[core] &= ~val; // W1C
        else piIntmrPpc_[core] = val;
        return;
    }
    // Latte GPU (AMD R700 / Evergreen) MMIO aperture: 0x0C200000..0x0C27FFFF
    if (paddr >= 0x0C200000u && paddr < 0x0C280000u) {
        gpu_.Write32(paddr - 0x0C200000u, val);
        return;
    }
    // On Latte, PPC accesses IPC mailboxes at 0x0D000400..0x0D00042F (alias of 0x0D800400..0x0D80042F)
    if (paddr >= 0x0D000400u && paddr < 0x0D000430u) paddr |= 0x00800000u;
    // Latte PPC Interrupt Controllers (Cores 0..2 at 0x0D000440..0x0D00046F):
    // +0x00: INTSR_ALL (W1C), +0x04: INTSR_LT (W1C), +0x08: INTMR_ALL (RW), +0x0C: INTMR_LT (RW)
    if (paddr >= 0x0D000440u && paddr < 0x0D000470u) {
        uint32_t core = (paddr - 0x0D000440u) >> 4;
        uint32_t reg  = paddr & 0xFu;
        if (reg == 0x0) intsrAllPpc_[core] &= ~val;
        else if (reg == 0x4) {
            intsrLattePpc_[core] &= ~val;
            // The inter-processor interrupt is a level: it stays up while a reply (Y1) or an
            // acknowledgement (X2) is still flagged and enabled, whatever was just cleared here.
            if (ipc_.PpcLine(core)) intsrLattePpc_[core] |= (1u << (30u - core * 2u));
        }
        else if (reg == 0x8) intmrAllPpc_[core] = val;
        else if (reg == 0xC) intmrLattePpc_[core] = val;
        return;
    }
    // Trusted AHB mirror for NAND (0x0D81xxxx), AES (0x0D82xxxx), SHA (0x0D83xxxx)
    if (paddr >= 0x0D810000u && paddr < 0x0D840000u) paddr -= 0x00800000u;
    if (paddr >= 0x0D010000u && paddr < 0x0D010100u) {
        if (nand_.Write32(paddr - 0x0D010000u, val))
            intsrArm_ |= (1u << 1); // IRQ 1 = NAND
        return;
    }
    // EHCI Host Controllers
    if ((paddr >= 0x0D040000u && paddr < 0x0D040100u) ||
        (paddr >= 0x0D120000u && paddr < 0x0D120100u) ||
        (paddr >= 0x0D140000u && paddr < 0x0D140100u)) {
        const int idx = paddr < 0x0D100000u ? 0 : paddr < 0x0D140000u ? 1 : 2;
        static const bool t = debug::Value("usb.trace") != nullptr;
        static uint32_t n = 0;
        if (t && n++ < 400u) std::printf("[USB] EHCI-%d write %02x = %08x\n", idx, paddr & 0xFFu, val);
        if (lateTrace_) { lateTrace_--; lateLast_ = 0; std::printf("[LATE] EHCI-%d write %02x = %08x\n", idx, paddr & 0xFFu, val); }
        ehci_[idx].Write32(paddr & 0xFFu, val);
        return;
    }
    // OHCI Host Controllers
    if ((paddr >= 0x0D050000u && paddr < 0x0D050100u) ||
        (paddr >= 0x0D060000u && paddr < 0x0D060100u) ||
        (paddr >= 0x0D130000u && paddr < 0x0D130100u) ||
        (paddr >= 0x0D150000u && paddr < 0x0D150100u)) {
        uint32_t off = paddr & 0xFFu;
        { static const bool t = debug::Value("usb.trace") != nullptr; static uint32_t n = 0; if (t && n++ < 600u) std::printf("[USB] OHCI %08x write %02x = %08x\n", paddr & ~0xFFu, off, val); }
        if (lateTrace_) { lateTrace_--; lateLast_ = 0; std::printf("[LATE] OHCI %08x write = %08x\n", paddr, val); }
        if (traceCompat && bus_.CompatWindow() && (off == 4 || (off == 8 && (val & 9))))
            std::printf("[Wii OHCI] %08x <- %08x ctrl=%08x\n", paddr, val, ohci_[OhciIndex(paddr)].Read32(4));
        ohci_[OhciIndex(paddr)].Write32(off, val);
        return;
    }
    // AHCI SATA ODD Controller
    if (paddr >= 0x0D160400u && paddr < 0x0D160600u) {
        ahci_.Write32(paddr - 0x0D160400u, val);
        SataInterrupt();
        return;
    }
    if (paddr == 0x0D160800u || paddr == 0x0D160804u) {
        static const bool trace = debug::Value("odd.trace") != nullptr;
        if (trace) std::printf("[ODD] SATA interrupt %s <- %08x\n", paddr == 0x0D160800u ? "status" : "mask", val);
        if (paddr == 0x0D160800u) sataInt_ &= ~val; else sataIntMask_ = val;
        SataInterrupt();
        return;
    }
    // SDHCI Controllers
    if (paddr >= 0x0D070000u && paddr < 0x0D070100u) {
        if (sd0_.Write32(paddr - 0x0D070000u, val)) intsrArm_ |= (1u << 7);
        return;
    }
    if (paddr >= 0x0D100000u && paddr < 0x0D100100u) {
        if (sd2Mlc_.Write32(paddr - 0x0D100000u, val)) intsrLatteArm_ |= (1u << 0);
        return;
    }
    if (paddr >= 0x0D110000u && paddr < 0x0D110100u) {
        if (sd3_.Write32(paddr - 0x0D110000u, val)) intsrLatteArm_ |= (1u << 2);
        return;
    }
    if (paddr >= 0x0D080000u && paddr < 0x0D080100u) {
        if (sd1Wifi_.Write32(paddr - 0x0D080000u, val)) intsrArm_ |= (1u << 8); // IRQ 8 = SD1 (Wi-Fi)
        return;
    }
    // Latte PPC <-> Starbuck IPC Mailboxes (Cores 0..2: 0x0D800400..0x0D80042F)
    if (paddr >= 0x0D800400u && paddr < 0x0D800430u) {
        const uint32_t core = (paddr - 0x0D800400u) >> 4;
        const unsigned raised = ipc_.Write32(paddr - 0x0D800400u, val);
        if (raised & Ipc::kArmLine) intsrLatteArm_ |= (1u << (31u - core * 2u));
        if (raised & Ipc::kPpcLine) intsrLattePpc_[core] |= (1u << (30u - core * 2u));
        return;
    }
    switch (paddr) {
    case 0x0C006C00: case 0x0D006C00:
        if (bus_.CompatWindow()) dspi_.SetWiiDmaRate32((val & 0x40u) != 0);
        regs_[paddr] = val;
        return;
    // The DSP's mailbox and control register, and the sound-output registers.
    case 0x0C005000: case 0x0C280000:
    case 0x0C005030: case 0x0C280030: case 0x0C280050:
    case 0x0C005034: case 0x0C280034:
    case 0x0C280040: case 0x0C280054: case 0x0C280044:
    case 0x0C005008: case 0x0C280008:
        dspi_.Write32(paddr, val);
        return;
    case 0x0D006E00:
        // The control register of a third audio interface (after the TV's at 0x0D006C00 and the GamePad's at
        // 0x0D006C20): the one that feeds the HDMI transmitter. What the sound library writes when System
        // Settings changes the TV's sound: for Surround 0x06, then 0x00040000 to 0x0D006E04, then 0x24; for Stereo
        // 0x02, 0 to 0x0D006E04, 0x20; in both cases with the TV output stopped, which it then starts with blocks
        // of 54 x 32 bytes (six channels) or 18 x 32 (two) for the same 144 frames.
        // ASSUMPTION: bit 2 is what makes the output take six channels to a frame; the word at 0x0D006E04 changes
        // with it and could be it as well. Both are kept and read back as written.
        regs_[paddr] = val;
        dspi_.SetTvSixChannels((val & 4u) != 0);
        return;
    case 0x0D006800: case 0x0D006804: case 0x0D006808: case 0x0D00680C: case 0x0D006810: // EXI0
        if (exi_.Write32(paddr - 0x0D006800u, val)) intsrArm_ |= (1u << 20); // EXI IRQ (bit 20)
        return;
    case 0x0D020000: case 0x0D020004: case 0x0D020008: case 0x0D02000C: case 0x0D020010: // AES
        if (aes_.Write32(paddr - 0x0D020000u, val)) intsrArm_ |= (1u << 2); // IRQ 2 = AES
        return;
    case 0x0D030000: case 0x0D030004: case 0x0D030008: case 0x0D03000C: case 0x0D030010: case 0x0D030014: case 0x0D030018: // SHA
        if (sha_.Write32(paddr - 0x0D030000u, val)) intsrArm_ |= (1u << 3); // IRQ 3 = SHA
        return;
    case 0x0D800010: // LT_TIMER
    case 0x0D800014: // LT_ALARM
        if (timer_.Write32(paddr - 0x0D800010u, val)) intsrArm_ |= (1u << 0);
        return;
    case 0x0D800038: // Write-1-to-clear
    case 0x0D800470: // LT_INTSR_ALLX_ARM_0 (Write-1-to-clear)
        intsrArm_ &= ~val;
        if (bus_.CompatWindow() && wiiIpc_.ArmLine(0)) intsrArm_ |= 0x80000000u;
        return;
    case 0x0D80003C:
        intmrArm_ = val;
        return;
    case 0x0D800058: // LT_AHB_INTSR (Write-1-to-clear AHB error status)
        regs_[0x0D800058] &= ~val;
        return;
    case 0x0D800448:
    case 0x0D800474: // LT_INTSR_ALLX_ARM_1 (Write-1-to-clear)
        intsrLatteArm_ &= ~val;
        for (uint32_t c = 0; c < 3; c++) {
            if (ipc_.ArmLine(c)) intsrLatteArm_ |= (1u << (31u - c * 2u));
        }
        return;
    case 0x0D80044C:
        intmrLatteArm_ = val;
        return;
    case 0x0D800478: // LT_INTMR_ALLX_ARM_0
        intmrLatteArm0_ = val;
        return;
    case 0x0D80047C: // LT_INTMR_ALLX_ARM_1
        intmrLatteArm1_ = val;
        return;
    case 0x0D8000DC: // LT_GPIO_ENABLE
    case 0x0D8000E4: // LT_GPIO_DIR
    case 0x0D8000E0: // LT_GPIO_OUT
    case 0x0D8000EC: case 0x0D8000F0: case 0x0D8000F4: // LT_GPIO_INTLVL, INTFLAG, INTMASK
        UpdatePowerPin();
        gpio_.Write32(paddr - 0x0D8000C0u, val);
        return;
    case 0x0D8001EC: // LT_OTPCMD
        otp_.Write32(paddr - 0x0D8001ECu, val);
        return;
    case 0x0D000530: // PPC GPIO interrupt status, write one to clear
        gpio_.WritePpc32(paddr - 0x0D000530u, val);
        return;
    case 0x0D000534: // PPC GPIO interrupt mask
        gpio_.WritePpc32(paddr - 0x0D000530u, val);
        TraceWrite(paddr, val);
        return;
    case 0x0D000250: // LT_I2C_PPC_CLOCK
    case 0x0D000258: // LT_I2C_PPC_CTRL
    case 0x0D000264: { // LT_I2C_PPC_INTSR
        const unsigned raised = i2cPpc_.Write32(paddr - 0x0D000250u, val);
        if (raised & I2cPpc::kDeviceLine) {
            // AVE-HD is wired to PPC GPIO 4, routed through IRQ 10.
            constexpr uint32_t pin = 1u << 4, irq = 1u << 10;
            if (gpio_.RaisePpcPins(pin)) {
                for (unsigned c = 0; c < 3; ++c)
                    if (intmrAllPpc_[c] & irq) intsrAllPpc_[c] |= irq;
            }
        }
        if (raised & I2cPpc::kTransferDone) {
            for (uint32_t c = 0; c < 3; c++) {
                if (intmrLattePpc_[c] & (1u << 13)) intsrLattePpc_[c] |= (1u << 13); // Latte IRQ 45 = I2C_PPC
            }
        }
        return;
    }
    case 0x0D000254: // LT_I2C_PPC data out
    case 0x0D000260: // LT_I2C_PPC interrupt mask
        i2cPpc_.Write32(paddr - 0x0D000250u, val);
        TraceWrite(paddr, val);
        return;
    case 0x0D800578: // LT_I2C_CTRL (SMC I2C master)
    case 0x0D800584: // LT_I2C_INTSR
        if (i2cSmc_.Write32(paddr - 0x0D800570u, val)) intsrLatteArm_ |= (1u << 14); // IRQ 44 (IRQ1 bit 14) = Latte I2C (SMC)
        return;
    case 0x0D800570: // LT_I2C clock
    case 0x0D800574: // LT_I2C data out
    case 0x0D800580: // LT_I2C interrupt mask
        i2cSmc_.Write32(paddr - 0x0D800570u, val);
        TraceWrite(paddr, val);
        return;
    case 0x0D8005BC: { // LT_IOP2X: bit 0 = trigger switch, bit 1 = target 2x mode, bit 2 = current 2x status
        if (val & 1u) {
            regs_[0x0D8005BC] = (val & 2u) ? 4u : 0u;
            intsrLatteArm_ |= 0x00001000u; // signal IOP2X clock switch complete (LT_INTSR_ALLX_ARM_1 bit 12)
        } else {
            regs_[0x0D8005BC] = val;
        }
        return;
    }
    case 0x0D800624: {
        uint32_t sel = regs_[0x0D800620];
        indirectRegs_[sel] = val;
        return;
    }
    case 0x0D8005B4: // LT_CAMCOMPAT. ASSUMPTION: bit 0 enables the compatible bus window.
        bus_.SetCompatWindow((val & 1) != 0);
        regs_[paddr] = val;
        return;
    case 0x0D8B4228: // MEM_AHMFLUSH_REQ / ACK. Host DMA is coherent, so completion is immediate.
        regs_[paddr] = val >> 16; // request clears on completion, ACK follows the last mask
        return;
    default: {
        uint32_t prev = regs_[paddr];
        regs_[paddr] = val;
        if (paddr == 0x0D8005E0u && (prev & 1u) && !(val & 1u) && !resetAsked_.exchange(true))
            std::printf("[LATTE] the console is reset (0x0D8005E0: %08x -> %08x)\n", prev, val);
        if (paddr == 0x0D800194u && prev != val) {
            std::printf("[LATTE] LT_RESETS (0x0D800194): 0x%08x -> 0x%08x (RSTB_CPU=%u RSTB_SRESET=%u)\n",
                        prev, val, (val >> 4) & 1u, (val >> 5) & 1u);
            if (!(prev & 0x10u) && !(val & 0x10u) && (prev & ~val & 0x00404000u) && debug::Value("relaunch.trace")) {
                // Debug only: what the system-software threads were doing (ipc_trace.h).
                ipcTrace_.SystemThreads(armTranslate);
            }
            if (!(prev & 0x10u) && (val & 0x10u)) {
                std::printf("[LATTE] *** ESPRESSO POWERPC RELEASED FROM RESET! ***\n");
                // LT_TIMER follows Starbuck until a core can actually supply timebase ticks.
                if (threaded_) { deferred_.push_back(1); deferredPending_.store(true); }
                else espressoAwake_ = espressoResetCb_ && espressoResetCb_();
            } else if ((prev & 0x10u) && !(val & 0x10u)) {
                // Approximate the compatibility USB reset boundary during IOS reload.
                // Discard schedules owned by the old IOS before its RAM is reused.
                if (bus_.CompatWindow() && !(val & 0x20u)) {
                    // The old process may leave PI FIFO abort asserted.
                    wiiGx_.ResetFifo();
                    compatWrites_ = 0; // bound the trace separately for each IOS boot
                    ohci_[0].HardwareReset();
                    ohci_[1].HardwareReset();
                    remote_.RadioRestarted();
                    intsrArm_ &= ~0x60u;
                }
                espressoAwake_ = false;
                if (debug::Value("relaunch.trace")) lateTrace_ = 1500;
                if (threaded_) { deferred_.push_back(2); deferredPending_.store(true); }
                else if (espressoHaltCb_) espressoHaltCb_();
                ipcTrace_.EspressoResetAsserted(ipc_.PpcMessage(1)); // debug only
            }
        }
        TraceWrite(paddr, val);
        return;
    }
    }
}

// The SD card slot and the USB port: what the person has done there since the last look (media_slots.h).
// A card that changes is pulled out first and the new one pushed in; the same for the drive, whose port then
// shows a disconnect and a connect (the controller's connect status change).
void Latte::MediaChanges() {
    uint32_t change = 0;
    if (const std::string file = TheSdSlot().Current(change); change != sdSlotChange_) {
        sdSlotChange_ = change;
        if (sdCard_.HasImage()) { sd0_.SetCard(nullptr); sdCard_.Close(); }
        if (!file.empty()) {
            if (sdCard_.Open(file)) {
                std::printf("[SD] card in the slot: %s, %u sectors%s\n", file.c_str(), sdCard_.Sectors(), sdCard_.WriteProtected() ? ", write-protected" : "");
                sd0_.SetCard(&sdCard_);
            } else std::fprintf(stderr, "[SD] %s cannot be used as a card (no such file, or smaller than 512 KiB); the slot stays empty\n", file.c_str());
        }
    }
    if (const std::string file = TheUsbPort().Current(change); change != usbPortChange_) {
        usbPortChange_ = change;
        Ehci& hc = ehci_[usbDriveController_];
        if (usbDrive_.HasImage()) { hc.Attach(usbDrivePort_, nullptr); usbDrive_.Close(); std::printf("[USBDRIVE] unplugged\n"); }
        if (!file.empty()) {
            if (usbDrive_.Open(file)) {
                std::printf("[USBDRIVE] plugged into %s port %d: %s, %llu sectors\n", hc.name, usbDrivePort_, file.c_str(), (unsigned long long)usbDrive_.Sectors());
                hc.Attach(usbDrivePort_, &usbDrive_);
            } else std::fprintf(stderr, "[USBDRIVE] %s cannot be used as a drive; the port stays empty\n", file.c_str());
        }
    }
    if (const bool on = TheUsbKeyboard().Connected(change); change != usbKbdChange_) {
        usbKbdChange_ = change;
        Ohci& hc = ohci_[usbKbdController_];
        if (on && !usbKbdAttached_) {
            usbKbdAttached_ = true;
            std::printf("[USBKBD] plugged into %s port %d\n", hc.name, usbKbdPort_);
            hc.Attach(usbKbdPort_, &usbKeyboard_);
        } else if (!on && usbKbdAttached_) {
            usbKbdAttached_ = false;
            hc.Attach(usbKbdPort_, nullptr);
            std::printf("[USBKBD] unplugged\n");
        }
    }
}

bool Latte::DrhEncoding() { return drh_ && drh_->Encoding(); }
void Latte::DrhClock(uint64_t& us, uint32_t& gen) {
    Hold g(*this);
    us = drh_ ? drh_->GivenUs() : 0;
    gen = drhGen_;
}

// The GamePad host chip gets its firmware and power. It appears on the third USB 2.0 controller's port when the
// firmware switches its pull-up on (Tick).
bool Latte::PowerDrh(const std::string& firmware, const std::string& flash) {
    Hold g(*this);
    drhFirmware_ = firmware; drhFlash_ = flash;
    // The Wi-Fi module's own memory is kept beside the flash file (drh/wifi.h).
    ModuleMemory().Load(flash.substr(0, flash.find_last_of('/') + 1) + "drh_wifi_memory.bin");
    if (!StartDrh()) return false;
    // On real hardware DRH boots in parallel with boot0/boot1 (~1 s) before IOSU starts, so it is already
    // enumerated on EHCI-2 before ROOT.RPX runs __AVMCDCInit. Because StarbuckBootChain skips boot0/boot1,
    // give DRH its ~1.0 s boot head-start here so __AVMCDCInit doesn't fail with -1179519 and race its
    // delayed attach callback (SetAVMode OFF) against ROOT.RPX's AVMSetDRCScanMode (SetAVMode ON).
    for (uint32_t rem = 1898438u; rem > 0; ) {
        const uint32_t step = std::min<uint32_t>(rem, 4000u);
        const int change = drh_->Advance(step);
        if (change) { std::printf("[DRH] firmware pull-up %s\n", change > 0 ? "on: device attached" : "off: device detached"); ehci_[2].Attach(0, change > 0 ? drh_.get() : nullptr); }
        rem -= step;
    }
    return true;
}

// The chip's reset line. Held in reset the chip is gone from its USB port and its network from the air; released,
// it starts from its boot loader again with nothing kept but its flash.
// Pin 28 is the GamePad host chip's reset line (CcrhReset), low for reset: IOSU's board support writes 0 to hold
// the chip in reset and 1 to let it go. ASSUMPTION: while the pin is not an enabled output (as from power-on,
// when the chip must already run) the line is pulled high.
void Latte::UpdateDrhResetPin() {
    DrhResetLine(gpio_.DrivenLow(28));
}

void Latte::DrhResetLine(bool held) {
    if (drhFirmware_.empty()) return;
    if (held) {
        if (!drh_) return;
        std::printf("[DRH] held in reset\n");
        ehci_[2].Attach(0, nullptr);
        drh_.reset();
    } else if (!drh_) StartDrh();
}

bool Latte::StartDrh() {
    const std::string& firmware = drhFirmware_; const std::string& flash = drhFlash_;
    auto chip = std::make_unique<DrhDevice>();
    std::string err;
    if (!chip->Load(firmware, flash, &err)) { std::fprintf(stderr, "[DRH] %s: %s; no GamePad host chip on the bus\n", firmware.c_str(), err.c_str()); return false; }
    std::printf("[DRH] running the firmware in %s\n", firmware.c_str());
    drh_ = std::move(chip);
    drhGen_++;
    return true;
}

} // namespace console
