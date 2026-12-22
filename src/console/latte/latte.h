#pragma once
#include <array>
#include "host/platform.h"
#include <atomic>
#include <cstdint>
#include <vector>
#include <functional>
#include <string>
#include <unordered_map>
#include "console/latte/nand.h"
#include "console/latte/wii_vi.h"
#include "console/latte/wii_gx.h"
#include "console/latte/sdhci.h"
#include "console/wifi.h"
#include "console/latte/gpu/gpu.h"
#include "cpu/dsp/dsp.h"
#include "console/latte/ehci.h"
#include "console/latte/ohci.h"
#include "console/bluetooth.h"
#include "console/bluetooth_passthrough.h"
#include "console/sd_card.h"
#include "console/usb_drive.h"
#include "console/usb_keyboard.h"
#include "remote/wii_remote.h"
#include "console/drh/device.h"
#include <memory>
#include "console/hdmi_transmitter.h"
#include "console/seeprom.h"
#include "console/rtc.h"
#include "console/smc.h"
#include "console/disc_drive.h"
#include "console/latte/aes.h"
#include "console/latte/sha.h"
#include "console/latte/otp.h"
#include "console/latte/gpio.h"
#include "console/latte/exi.h"
#include "console/latte/i2c.h"
#include "console/latte/ipc.h"
#include "console/latte/ipc_trace.h"
#include "console/latte/timer.h"
#include "console/latte/ahci.h"
#include "console/latte/dsp_interface.h"

namespace console {

class Bus;

// Starbuck / Latte Hardware MMIO (0x0D000000 .. 0x0D8FFFFF)
//
// The chip. Each hardware block in it is a class of its own in this folder, and the chips wired to it (serial
// EEPROM, clock chip, disc drive, HDMI transmitter, GamePad host chip, Bluetooth module, Wi-Fi) are classes in
// console/. What stays here: owning them, the address decode that hands each register to its block, the
// interrupt status and mask registers every block's interrupt ends up in, the reset register, the registers that
// have no model yet (a store that logs), and Tick, which moves time on for all of them.
class Latte {
public:
    explicit Latte(Bus& bus);

    // Starbuck can run on its own host thread (main.cpp). The registers and device models are then
    // reached from two threads, and every entry point below takes this lock. (The interrupt queries
    // HasPendingIRQ and HasPpcPendingIRQ read single words without it: a core that misses a line by
    // an instant sees it at its next check, as with a real interrupt line.)
    class HwLock {
    public:
        void lock() {
            const void* me = Self();
            if (owner_.load(std::memory_order_relaxed) == me) { depth_++; return; }
            l_.lock();
            owner_.store(me, std::memory_order_relaxed);
            depth_ = 1;
        }
        void unlock() {
            if (--depth_ == 0) { owner_.store(nullptr, std::memory_order_relaxed); l_.unlock(); }
        }
    private:
        static const void* Self() { static thread_local char t; return &t; }
        host::UnfairLock l_;
        std::atomic<const void*> owner_{nullptr};
        uint32_t depth_ = 0;
    };
    struct Hold {
        Latte& h; const bool on;
        explicit Hold(Latte& hw) : h(hw), on(hw.threaded_) { if (on) h.lock_.lock(); }
        ~Hold() { if (on) h.lock_.unlock(); }
    };
    // Set by the main loop while no other thread is inside the hardware model.
    void SetThreaded(bool on) { threaded_ = on; wiiGx_.SetThreaded(on); }
    // With Starbuck on its own thread, a reset or release of the main processor is carried out by
    // the main loop (it owns the Espresso cores), not from inside Starbuck's register write.
    bool DeferredPending() const { return deferredPending_.load(std::memory_order_seq_cst); }
    void RunDeferred();

    bool ControllersReady() const { return proController_.Usable(); }
    void LoadControllerTables(const std::string& path) {
        remote_.LoadCipher(path);
        proController_.LoadCipher(path);
    }
    bool LoadOTP(const std::string& otpPath);
    bool LoadSEEPROM(const std::string& seepromPath);
    bool LoadSLC(const std::string& slcPath) { return nand_.LoadSLC(slcPath); }
    NandFlash& SystemFlash() { return nand_.Slc(); }
    const Otp::Contents& OtpContents() const { return otp_.Data(); }
    bool LoadSLCCMPT(const std::string& slccmptPath) { return nand_.LoadSLCCMPT(slccmptPath); }
    bool LoadMLC(const std::string& mlcPath) { return sd2Mlc_.MountImage(mlcPath); }

    uint32_t Read32(uint32_t paddr);
    void Write32(uint32_t paddr, uint32_t val);
    void WiiGather(unsigned bytes, uint32_t value) { Hold g(*this); wiiGx_.Gather(bus_, bytes, value); }
    void WriteGather(uint32_t core, uint32_t size, uint32_t val);
    uint64_t WiiRefreshes() { Hold g(*this); return wiiVi_.Refreshes(); }
    uint64_t WiiDisplayCopies() { Hold g(*this); return wiiGx_.DisplayCopies(); }
    WiiVi VideoInterface() { Hold g(*this); return wiiVi_; }
    void SetAramCountHigh(uint16_t high) { Hold g(*this); dspi_.SetAramCountHigh(high); }
    // DSP -> CPU mailbox low half was read: the mail is taken.
    void ConsumeDspMail() { Hold g(*this); dspi_.ConsumeMail(); }
    void UpdateDspIrq() {
        // The DSP's interrupt line reaches every core's interrupt controller; each core's own mask
        // decides who takes it (a title may start its audio from any core).
        const bool up = dspi_.IrqLine();
        for (int c = 0; c < 3; c++) { if (up) piIntsrPpc_[c] |= 0x00000040u; else piIntsrPpc_[c] &= ~0x00000040u; }
    }
    uint32_t* wgRegs_[3][3]{}; // cached pointers to each core's write-gather BASE/END/WPTR registers

    void Tick(uint32_t cycles);
    void FastForwardToAlarm();
    // Guest-time sync: once Espresso runs, LT_TIMER/Latte time is derived from the PPC
    // timebase (62.15625 MHz TB : 1.8984375 MHz LT = 884/27) instead of ARM instruction counts.
    void SetTimeSlaved(bool v) { timeSlaved_ = v; }
    BcmSdio::Traffic WifiFrameBytes() { Hold g(*this); return sd1Wifi_.FrameBytes(); }
    bool TimeSlavedActive() const { return timeSlaved_ && espressoAwake_; }
    void TickFromPpcTb(uint64_t tbDelta) {
        tbToLtAccum_ += tbDelta * 27u;
        uint64_t n = tbToLtAccum_ / 884u;
        tbToLtAccum_ -= n * 884u;
        while (n) { uint32_t k = n > 0x10000u ? 0x10000u : uint32_t(n); Tick(k); n -= k; }
    }
    void DrhClock(uint64_t& us, uint32_t& gen);
    bool HasPendingIRQ() const;

    // Latte PPC <-> Starbuck Hardware IPC Mailboxes (0x0D800400..0x0D80042F, Cores 0..2)

    // Full-system Espresso PPC hooks
    void SetEspressoResetCallback(std::function<bool()> cb) { espressoResetCb_ = std::move(cb); }
    void SetEspressoHaltCallback(std::function<void()> cb) { espressoHaltCb_ = std::move(cb); }
    // The console's power: what the clock chip and the power controller keep while it is off, and whether the
    // clock chip has taken it away.
    // (bootInfo: the record the boot chain and IOSU share, kept in memory across a reset: console/boot.h)
    struct Kept { Rtc::Kept rtc; Smc::Kept smc; std::vector<uint8_t> bootInfo; };
    void Restore(const Kept& k) { if (k.rtc.valid) rtc_.kept = k.rtc; smc_.kept = k.smc; }
    void Save(Kept& k) const { k.rtc = rtc_.kept; k.smc = smc_.kept; }   // (bootInfo is the caller's)
    // The power cycle ends: the clock chip takes the power away, or the console is reset.
    bool PowerOffAsked() const { return rtc_.PowerOffAsked() || resetAsked_.load(std::memory_order_relaxed); }
    // The whole console is reset (bit 0 of 0x0D8005E0 cleared: IOSU's kernel, 0xffffde5c, when it restarts the
    // console to leave its background mode). Memory keeps its contents; the boot chain runs again.
    bool ResetAsked() const { return resetAsked_.load(std::memory_order_relaxed); }
    // The GamePad host chip (DRH): Nintendo's firmware file and the file its flash chip's contents are kept in.
    bool PowerDrh(const std::string& firmware, const std::string& flash);
    void PressSync() { Hold g(*this); if (btPassthroughActive_) btPassthrough_.PressSync(); else bt_.PressSync(); }
    bool EnableBluetoothPassthrough(uint16_t vid, uint16_t pid, const std::string& memoryFile);
    // The console's POWER button, pressed while it runs: the power controller reports it (console/smc.h).
    void PressPower();
    // EJECT is seen by the power controller and, by assumption, works the drive itself.
    void PressEject() { Hold g(*this); smc_.Event(0x20); TheDiscSlot().Eject(); }
    // The console's GamePad picture output is wired to the GamePad host chip's video input. The host hands over
    // the newest 854 x 480 picture (bytes R, G, B, x) while the chip's encoder is on; the chip takes one every
    // refresh.
    bool DrhWantsPicture() { Hold g(*this); return DrhEncoding(); }
    void SetDrhPicture(const std::vector<uint8_t>& rgbx) { Hold g(*this); drhPicture_ = rgbx; }
    void SetDrhCaptureCallback(std::function<bool(std::vector<uint8_t>&)> cb) { drhCaptureCb_ = std::move(cb); }
    // The television behind the HDMI output takes six-channel PCM (a setting; before the console runs).
    void SetTvSurround(bool on) { hdmi_.surround = on; }
    void SetCustomNetwork(bool on) { sd1Wifi_.SetCustomNetwork(on); }
    using AudioBlock = DspInterface::AudioBlock; // 3 ms of stereo BE16
    using TvBlock = DspInterface::TvBlock;       // 3 ms of two or six channels
    using AudioCallback = std::function<void(const TvBlock& tv, int tvChannels, const AudioBlock& pad)>;
    void SetAudioCallback(AudioCallback cb) { audioCb_ = std::move(cb); }

    bool HasPpcPendingIRQ(uint32_t core) const;
    LatteGpu& Gpu() { return gpu_; }

private:
    HwLock lock_;
    bool threaded_ = false;
    std::atomic<bool> deferredPending_{false};
    std::vector<uint8_t> deferred_; // 1: Espresso released from reset, 2: Espresso reset asserted
    Bus& bus_;

    // The sound DSP's mailboxes, control and output registers, and the output clock (0x0C280000, alias 0x0C005000)
    DspInterface dspi_;

    // Timer and alarm (0x0D800010, 0x0D800014)
    Timer timer_;

    // Interrupt status and mask registers
    uint32_t intsrArm_ = 0;       // 0x0D800038 & 0x0D800470 LT_INTSR_ALLX_ARM_0 (IRQs 0..31)
    uint32_t intmrArm_ = 0;       // 0x0D80003C LT_INTMR_ARM
    uint32_t intsrLatteArm_ = 0;  // 0x0D800448 & 0x0D800474 LT_INTSR_ALLX_ARM_1 (IRQs 32..63)
    uint32_t intmrLatteArm_ = 0;  // 0x0D80044C LT_INTMR_ALLX_ARM
    uint32_t intmrLatteArm0_ = 0; // 0x0D800478 LT_INTMR_ALLX_ARM_0
    uint32_t intmrLatteArm1_ = 0; // 0x0D80047C LT_INTMR_ALLX_ARM_1

    // One-time-programmable memory (0x0D8001EC LT_OTPCMD, 0x0D8001F0 LT_OTPDATA)
    Otp otp_;

    // GPIO (0x0D8000C0; the Espresso's interrupt at 0x0D000530), with the serial EEPROM on pins 10..13
    Seeprom seeprom_;
    Gpio gpio_;

    // SLC NAND Controller (0x0D010000 / 0x0D810000)
    NandController nand_;

    // SDHCI Controllers: SD0 (0x0D070000, IRQ0 bit 7), SD2/MLC (0x0D100000, IRQ1 bit 0), SD3 (0x0D110000, IRQ1 bit 2)
    SdhciController sd0_;
    SdhciController sd2Mlc_;
    SdhciController sd3_;
    // The SD card slot behind the front flap is SD0's. What the person puts in it and plugs into the USB
    // port is in console/media_slots.h; MediaChanges moves the card and the drive accordingly.
    SdCard sdCard_;
    UsbDrive usbDrive_;
    UsbKeyboard usbKeyboard_;
    uint32_t sdSlotChange_ = 0, usbPortChange_ = 0, usbKbdChange_ = 0;
    int usbDriveController_ = 0, usbDrivePort_ = 0;
    int usbKbdController_ = 0, usbKbdPort_ = 1;
    bool usbKbdAttached_ = false;
    void MediaChanges();

    // EXI0 (0x0D006800..0x0D006814): the clock chip and its memory on CS1
    Rtc rtc_;
    Exi exi_;
    Exi expansion_[2];

    // Hardware AES-128-CBC DMA Engine (0x0D020000..0x0D020010)
    Aes aes_;

    // Hardware SHA-1 DMA Engine (0x0D030000..0x0D030018)
    Sha sha_;

    BcmSdio sd1Wifi_;

    // Mailboxes between the Espresso cores and Starbuck (0x0D800400..0x0D80042F), and the debug-only reader of
    // what the software passes through them
    void UpdatePowerPin();
    uint32_t wiiPowerTicks_ = 0;
    uint32_t siControl_ = 0, siStatus_ = 0;
    uint32_t WiiInterrupts() const {
        const bool si = (siControl_ & 0xC0000000u) == 0xC0000000u;
        return piIntsrPpc_[1] | wiiGx_.Interrupts() | (wiiVi_.Irq() ? 0x100u : 0u) |
               (si ? 8u : 0u) | ((intsrAllPpc_[1] & intmrAllPpc_[1]) ? 0x4000u : 0u);
    }
    WiiVi wiiVi_;
    WiiGx wiiGx_;
    std::array<uint32_t, 10> wiiDi_{};
    uint32_t wiiDiError_ = 0;          // the drive's error for the last Wii command (key, code, qualifier)
    void WriteWiiDi(unsigned index, uint32_t value);
    unsigned compatWrites_ = 0;
    Ipc ipc_, wiiIpc_;   // Hollywood has one mailbox pair, shared at 0D00 and 0D80
    IpcTrace ipcTrace_;

    // AHCI controller (0x0D160400..0x0D1605FF) with the disc drive on its port
    DiscDrive disc_;
    Ahci ahci_;
    uint32_t slotPoll_ = 0, btTime_ = 0;
    std::atomic<bool> resetAsked_{false};
    uint32_t sataInt_ = 0, sataIntMask_ = 0; // the SATA block's interrupt status and mask (0x0D160800, 0x0D160804)
    void SataInterrupt();

    // Interrupt registers of the Espresso cores: Latte's (0x0D000440) and each core's own (0x0C000078)
    uint32_t intsrAllPpc_[3] = {};
    uint32_t intmrAllPpc_[3] = {};
    uint32_t intsrLattePpc_[3] = {};
    uint32_t intmrLattePpc_[3] = {};
    uint32_t piIntsrPpc_[3] = {};
    uint32_t piIntmrPpc_[3] = {};
    std::atomic<bool> espressoAwake_{false};
    uint32_t lateTrace_ = 0, lateLast_ = 0, lateLastVal_ = 0;
public:
    bool relaunchArmed = false; // set once a title switch has begun (diagnostic traces key off it)
private:
public:
    std::function<bool(uint32_t, uint32_t&)> armTranslate;   // debug: virtual -> physical in the ARM's current address space
private:
    uint32_t Read32Impl(uint32_t paddr);
    void TraceRead(uint32_t paddr, uint32_t val);
    void TraceWrite(uint32_t paddr, uint32_t val);
    uint32_t Stored(uint32_t paddr, uint32_t val) { TraceRead(paddr, val); return val; }
    bool timeSlaved_ = false;
    uint64_t tbToLtAccum_ = 0;
    std::function<bool()> espressoResetCb_;
    std::function<void()> espressoHaltCb_;
    AudioCallback audioCb_;
    Ehci ehci_[3];
    std::vector<uint8_t> drhPicture_;
    std::function<bool(std::vector<uint8_t>&)> drhCaptureCb_;
    bool DrhEncoding();
    std::string drhFirmware_, drhFlash_;
    bool StartDrh();
    void DrhResetLine(bool held);
    void UpdateDrhResetPin();
    std::unique_ptr<DrhDevice> drh_;       // the GamePad host chip, once PowerDrh has given it its firmware
    uint32_t drhGen_ = 0;
    Ohci ohci_[4];        // 0x0D050000, 0x0D060000, 0x0D130000, 0x0D150000
    BtModule bt_;
    BtPassthrough btPassthrough_;
    bool btPassthroughActive_ = false;
    int btOhciController_ = 1, btOhciPort_ = 0;
    remote::WiiRemote proController_{remote::Kind::Pro};
    remote::WiiRemote remote_;              // a Wii Remote in range of the module's radio
    static int OhciIndex(uint32_t paddr) {
        switch (paddr & 0xFFFFFF00u) { case 0x0D050000u: return 0; case 0x0D060000u: return 1; case 0x0D130000u: return 2; case 0x0D150000u: return 3; default: return -1; }
    }
    // I2C masters: the Espresso's (0x0D000250) with the HDMI transmitter, Starbuck's (0x0D800570) with the SMC
    HdmiTransmitter hdmi_;
    I2cPpc i2cPpc_;
    Smc smc_;
    I2cSmc i2cSmc_{ smc_ };
    // Registers without a model: stored as written, first accesses logged
    std::unordered_map<uint32_t, uint32_t> regs_;
    // The upper selector bits distinguish banks sharing the same register offsets.
    std::unordered_map<uint32_t, uint32_t> indirectRegs_{{0x03000020u, 0xC000u}}; // valid, retail
    LatteGpu gpu_;
};

} // namespace console
