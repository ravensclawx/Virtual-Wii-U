#pragma once
// Low-level emulation of the Latte audio DSP (the GameCube/Wii 16-bit DSP core, with the larger data
// memory and extra registers the Wii U version has). It runs the AX microcode that Cafe OS uploads.
#include <cstdint>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

namespace console {

// Diagnostics (audio.stats): a short ordered log of stream events once the Menu is mixing.
void AudEvent(const char* what, uint32_t a, uint32_t b = 0);

class DspCore {
public:
    // Main-memory access for DMA and the sample accelerator (physical address -> host pointer or null).
    std::function<uint8_t*(uint32_t addr, uint32_t len)> mem;
    // The DSP runs on its own host thread; every call below is made from the emulator's main thread.
    // True once after the DSP has raised its interrupt line to the CPU (write to DIRQ).
    bool TakeCpuIrq() { return cpuIrq_.exchange(false, std::memory_order_acq_rel); }
    void SetHalted(bool halted);

    DspCore();
    ~DspCore();
    void Reset();
    // Starts a task the way the boot ROM does after the 80F3xxxx mail sequence.
    void StartTask(const uint8_t* iram, uint32_t iramBytes, uint32_t iramAddr,
                   const uint8_t* dram, uint32_t dramBytes, uint32_t dramAddr, uint16_t startPc, bool wiiMode = false);
    bool Running() const { return running_.load(std::memory_order_acquire); }
    // Working on something (not stopped, not just polling a mailbox).
    bool Busy() const { return running_.load(std::memory_order_relaxed) && working_.load(std::memory_order_relaxed) && !halted_; }

    // CPU side of the mailboxes.
    // The mailboxes are lock-free: the guest polls them in tight loops.
    std::atomic<uint32_t> commandLists{0};
    std::atomic<uint64_t> busyNanos{0}, stepsRun{0};
    std::atomic<uint64_t> irqSteps{0}; // stepsRun when the DSP last raised its interrupt to the CPU
    void CpuWriteMail(uint32_t v) { if ((v >> 16) == 0xBABEu) commandLists++; cmb_ = v | 0x80000000u; working_ = true; idle_ = false; cv_.notify_one(); }
    bool CpuMailPending() const { return (cmb_.load() & 0x80000000u) != 0; }   // DSP has not read it yet
    uint32_t CpuPeekMail() const { return dmb_.load(); }                          // bit 31: mail waiting for the CPU
    uint32_t CpuReadMail() { uint32_t v = dmb_.fetch_and(0x7FFFFFFFu); working_ = true; idle_ = false; cv_.notify_one(); return v; }
    void RaiseExternalInterrupt() { Guard g(*this); pendingExc_ |= 1u << 7; working_ = true; idle_ = false; }

    static std::string Disassemble(const uint16_t* code, uint32_t pc, uint32_t& size);
    bool trace = false;
    // The Wii U DSP plays finished audio itself: two output channels (0 = TV, 1 = second output), each a
    // block of big-endian 16-bit stereo at 48 kHz in main memory. Called as the block is played.
    std::function<void(int channel, uint32_t addr, uint32_t bytes)> audioOut;
    void AudioAdvance(uint32_t frames);
    // Bytes to a frame in each output's stream: 4 (two channels of 16 bits), or 12 on the TV output (channel 1)
    // while it carries six. Set by Latte's side (console/latte/dsp_interface.h), which says how it is known.
    uint32_t frameBytes[2] = { 4, 4 };
    std::function<void(int channel)> audioBlockDone; // a block finished: the CPU's audio interrupt
    uint16_t& Hw(uint8_t reg) { return hw_[reg]; }
    // Reset an audio DMA channel's remaining byte counter immediately when disabled so fast
    // stop->start sequences within one 3 ms period start cleanly aligned to the new block length.
    void SetAudioControl(int ch, uint16_t val) {
        Guard g(*this);
        hw_[ch == 0 ? 0xBDu : 0xC8u] = val;
        if (!(val & 0x8000u)) aout_[ch].remain = 0;
    }
    uint16_t AudioBytesLeft(int ch) const { return uint16_t((aout_[ch].remain >> 5) & 0x7FFFu); }
    uint64_t instructions = 0;

private:
    friend struct DspJit;
    struct DspJit* jit_ = nullptr;   // x86-64 recompiler (jit.cpp); null = interpreter
    bool jitFlush_ = false;          // program memory changed: compiled code is stale
    bool hwTouched_ = false;         // a hardware register was accessed (block verification)
    bool JitInit();
    uint32_t JitRun(int64_t budget);
    // Main-thread entry: takes the DSP lock (the worker yields to waiters) and wakes the worker on exit.
    struct Guard {
        DspCore& d;
        explicit Guard(DspCore& dsp) : d(dsp) { d.waiters_.fetch_add(1); d.mu_.lock(); d.waiters_.fetch_sub(1); }
        ~Guard() { d.mu_.unlock(); d.cv_.notify_one(); }
    };
    void ThreadMain();
    void ResetLocked();
    std::mutex mu_;
    std::condition_variable cv_;
    std::thread thread_;
    std::atomic<int> waiters_{0};
    std::atomic<bool> cpuIrq_{false};
    bool quit_ = false, halted_ = false;

    // registers
    uint16_t r_[32] = {};
    uint16_t pc_ = 0;
    uint16_t stack_[4][32] = {};
    uint8_t sp_[4] = {};
    std::vector<uint16_t> iram_, dram_;
    uint16_t hw_[256] = {};
    std::atomic<uint32_t> cmb_{0}, dmb_{0};
    uint32_t pendingExc_ = 0;
    uint32_t accPeak_ = 0;
    bool probeOn_ = false;
    struct Probe { uint32_t key = 0, n = 0; } probe_[96];
    struct AudioOut { uint32_t addr = 0, remain = 0; } aout_[2];
    std::atomic<bool> running_{false}, idle_{false};
    uint32_t logBudget_ = 0;
    // Set by real events (mail, interrupts), cleared when the program is seen waiting on a mailbox. Unlike
    // idle_ it is not disturbed by the worker's periodic re-checks.
    std::atomic<bool> working_{false};
    uint32_t idleSpins_ = 0;
    uint16_t lastMailPollPc_ = 0;

    // extended-opcode write-back log
    struct ExtWrite { uint8_t reg; uint16_t val; };
    ExtWrite extLog_[4];
    int extN_ = 0;

    // accelerator
    uint16_t AcceleratorRead();
    void DoDma();
    void LoadCoefficientRom(uint16_t base);

    uint16_t ReadReg(uint32_t reg);
    void WriteReg(uint32_t reg, uint16_t v);
    uint16_t ReadRegSat(uint32_t reg);
    void ExtendAcc(uint32_t reg);
    uint16_t DRead(uint16_t addr);
    void DWrite(uint16_t addr, uint16_t v);
    uint16_t HwRead(uint16_t addr);
    void HwWrite(uint16_t addr, uint16_t v);
    uint16_t Fetch() { uint16_t v = Code(pc_); pc_++; return v; }
    uint16_t Code(uint16_t a) const { return a < iram_.size() ? iram_[a] : 0; }
    void Push(int s, uint16_t v) { sp_[s] = (sp_[s] + 1) & 31; stack_[s][sp_[s]] = v; }
    uint16_t Pop(int s) { uint16_t v = stack_[s][sp_[s]]; sp_[s] = (sp_[s] - 1) & 31; return v; }

    int64_t Acc(int i) const;
    void SetAcc(int i, int64_t v);
    int64_t Prod() const;
    int64_t ProdRound() const;
    void SetProd(int64_t v);
    int64_t Ax(int i) const { return int64_t(int32_t((uint32_t(r_[26 + i]) << 16) | r_[24 + i])); }
    int64_t Mul(uint16_t a, uint16_t b, int sign);
    void Flags64(int64_t v, bool carry = false, bool overflow = false);
    void Flags16(int16_t v, bool carry, bool overflow, bool aboveS32);
    bool Cond(uint32_t cc) const;
    uint16_t IncAr(int reg);
    uint16_t DecAr(int reg);
    uint16_t AddAr(int reg, int16_t ix);
    uint16_t SubAr(int reg, int16_t ix);
    void Ext(uint16_t op);
    void ExtApply();
    void Step();
    void HandleLoop();
    void CheckExceptions();
    void RomEntry(uint16_t addr);
};

} // namespace console
