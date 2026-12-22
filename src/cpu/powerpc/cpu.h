#pragma once
#include <atomic>
#include <cstdint>
#include <array>
#include <string>

namespace console {
class Bus;
}

namespace espresso {

// PowerPC 750CL / Espresso MSR bit definitions
constexpr uint32_t MSR_POW = 1u << 18; // Power management enable
constexpr uint32_t MSR_ILE = 1u << 16; // Exception little-endian
constexpr uint32_t MSR_EE  = 1u << 15; // External interrupt enable
constexpr uint32_t MSR_PR  = 1u << 14; // Privilege level (0=supervisor, 1=user)
constexpr uint32_t MSR_FP  = 1u << 13; // Floating-point available
constexpr uint32_t MSR_ME  = 1u << 12; // Machine check enable
constexpr uint32_t MSR_FE0 = 1u << 11; // FP exception mode 0
constexpr uint32_t MSR_SE  = 1u << 10; // Single-step trace enable
constexpr uint32_t MSR_BE  = 1u << 9;  // Branch trace enable
constexpr uint32_t MSR_FE1 = 1u << 8;  // FP exception mode 1
constexpr uint32_t MSR_IP  = 1u << 6;  // Exception prefix (0=0x00000000, 1=0xFFF00000)
constexpr uint32_t MSR_IR  = 1u << 5;  // Instruction address translation
constexpr uint32_t MSR_DR  = 1u << 4;  // Data address translation
constexpr uint32_t MSR_PM  = 1u << 2;  // Performance monitor marked mode
constexpr uint32_t MSR_RI  = 1u << 1;  // Recoverable exception
constexpr uint32_t MSR_LE  = 1u << 0;  // Little-endian mode

// Exception vectors
constexpr uint32_t EXC_RESET    = 0x0100;
constexpr uint32_t EXC_MCHECK   = 0x0200;
constexpr uint32_t EXC_DSI      = 0x0300;
constexpr uint32_t EXC_ISI      = 0x0400;
constexpr uint32_t EXC_EXT      = 0x0500;
constexpr uint32_t EXC_ALIGN    = 0x0600;
constexpr uint32_t EXC_PROGRAM  = 0x0700;
constexpr uint32_t EXC_FPU      = 0x0800;
constexpr uint32_t EXC_DEC      = 0x0900;
constexpr uint32_t EXC_SC       = 0x0C00;
constexpr uint32_t kIdleSyscallNum = 0x2C00u; // Cafe OS idle thread's kernel call (r0 across OSv9/OSv10)
constexpr uint32_t EXC_TRACE    = 0x0D00;
constexpr uint32_t EXC_ICI      = 0x1700; // Espresso inter-core interrupt

class EspressoCore {
public:
    EspressoCore(console::Bus& bus, uint32_t coreId);

    void Reset(uint32_t startPc = 0xFFF00100u);
    bool Step(); // Executes 1 instruction; returns false if halted or fatal
    void ExecInsn(uint32_t insn); // Executes one already-fetched instruction at pc
    // Paired-single quantized load/store (also called by the JIT for scaled integer types).
    bool PsqLoad(uint32_t ea, bool w, uint32_t gqrIdx, uint32_t fd);
    bool PsqStore(uint32_t ea, bool w, uint32_t gqrIdx, uint32_t fs);
    // Interpret up to `budget` instructions. Stops early at a host hook PC, when the decrementer
    // fires, or when an enabled external interrupt is pending. Returns instructions executed.
    uint32_t RunQuantum(uint32_t budget);
    // PCs the run loop intercepts (COS console output, kernel panic, loader and driver tracing).
    static bool IsHookPc(uint32_t pc) {
        return pc == 0xfff0b0e0u || pc == 0xfff0f160u || pc == 0x01025938u ||
               pc == 0x01025a34u || pc == 0x0100d47cu || pc == 0x01030e68u;
    }

    // MMU translation (real mode, 8x IBAT/DBAT, SR + HTAB walk)
    bool Translate(uint32_t ea, bool isInstr, bool isWrite, uint32_t& outPa);
    bool TranslateSlow(uint32_t ea, bool isInstr, bool isWrite, uint32_t& outPa);
    struct SoftTlbEntry { uint32_t vpn = 0xFFFFFFFFu; uint32_t epoch = 0; uint32_t ppn = 0; };
    static constexpr uint32_t kSoftTlbSize = 512u;
    SoftTlbEntry softTlb_[8][kSoftTlbSize];

    // Virtual memory access (goes through MMU; raises DSI/ISI on fault)
    bool Read8(uint32_t ea, uint8_t& out);
    bool Read16(uint32_t ea, uint16_t& out);
    bool Read32(uint32_t ea, uint32_t& out);
    bool Read64(uint32_t ea, uint64_t& out);
    bool Write8(uint32_t ea, uint8_t val);
    bool Write16(uint32_t ea, uint16_t val);
    bool Write32(uint32_t ea, uint32_t val);
    bool Write64(uint32_t ea, uint64_t val);

    void RaiseException(uint32_t vector, uint32_t srr1Flags = 0);
    void CheckInterrupts(bool extIrqPending);

    // Core registers
    uint32_t gpr[32]{};
    double   fpr[32]{};  // PS0 (standard double)
    double   ps1[32]{};  // PS1 (paired single upper lane)
    uint32_t pc = 0xFFF00100u;
    uint32_t npc = 0xFFF00104u;
    uint32_t lr = 0;
    uint32_t ctr = 0;
    uint32_t cr = 0;
    uint32_t xer = 0;
    uint32_t fpscr = 0;
    uint32_t msr = MSR_IP | MSR_ME;

    // Supervisor & MMU SPRs
    uint32_t srr0 = 0;
    uint32_t srr1 = 0;
    uint32_t dar = 0;
    uint32_t dsisr = 0;
    uint32_t sprg[4]{};
    uint32_t sdr1 = 0;
    uint32_t sr[16]{};
    uint32_t ibatU[8]{};
    uint32_t ibatL[8]{};
    uint32_t dbatU[8]{};
    uint32_t dbatL[8]{};

    // Espresso-specific SPRs
    uint32_t pir = 0;            // Core ID (0, 1, 2)
    uint32_t pvr = 0x70010201u;  // Retail Wii U Espresso PVR
    uint32_t hid0 = 0;
    uint32_t hid1 = 0;
    uint32_t hid2 = 0;
    uint32_t hid4 = 0;
    uint32_t hid5 = 0;
    uint32_t l2cr = 0;
    uint32_t gqr[8]{};
    uint32_t wpar = 0;
    uint32_t iabr = 0;
    uint32_t dabr = 0;
    uint32_t ear = 0;
    uint32_t scr = 0;
    uint32_t car = 0;
    uint32_t bcr = 0;
    uint32_t wpsar = 0;
    uint32_t wpsdr = 0;
    uint32_t mmcr0 = 0, mmcr1 = 0, pmc[4]{}, sia = 0;
    uint32_t ictc = 0, thrm[3]{};
    uint32_t dmaU = 0, dmaL = 0, pcsr = 0;
    uint32_t espressoSpr[16]{}; // SPR 976..991 (Espresso memory/cache range registers)

    // Timebase & Decrementer
    uint64_t tb = 0;
    // The RTC can set the guest timebase to a calendar epoch. Those writes
    // do not advance timers, audio DMA, or any other device on the board.
    uint64_t tbOrigin = 0;
    uint64_t ElapsedTicks() const { return tb - tbOrigin; }
    std::atomic<uint64_t>* sharedTb = nullptr; // board-wide Espresso 62.15625 MHz TB clock shared across all 3 cores
    uint32_t dec = 0xFFFFFFFFu;
    bool     decPending = false;
    bool     tbWritten = false;              // set on mtspr 284/285 (mttbl/mttbu)
    std::atomic<bool> iciPending{false};     // another core has raised an inter-core interrupt for this one
    // The last exception this core took was the Cafe OS idle thread's kernel call (sc r0=0x2C00) and it has
    // not returned anywhere else since: the core is only spinning, waiting for work.
    bool     idleSyscall = false;
    uint32_t idleSyscallReturn = 0; // srr0 recorded on the idle sc (version-independent)
    uint64_t idleReturnSteps = 0;   // `steps` when rfi returned to idleSyscallReturn
    uint32_t tbFrac = 0;   // instructions not yet converted to timebase ticks

    // Guest timebase runs at 1 tick per TbDivider() executed instructions
    // (real Espresso: 1.243 GHz core / 62.15 MHz timebase ~= 20).
    static uint32_t TbDivider();
    inline uint64_t ReadTimeBase() const {
        uint64_t t = tb;
        if (sharedTb) {
            uint64_t s = sharedTb->load(std::memory_order_acquire);
            while (t > s && !sharedTb->compare_exchange_weak(s, t, std::memory_order_acq_rel, std::memory_order_acquire)) {}
            if (s > t) t = s;
        }
        return t;
    }
    inline void AdvanceTicks(uint64_t ticks) {
        if (!ticks) return;
        tb += ticks;
        uint32_t prevDec = dec;
        dec -= uint32_t(ticks);
        if ((prevDec & 0x80000000u) == 0 && (dec & 0x80000000u) != 0) decPending = true;
    }
    inline void AdvanceTime(uint32_t instrs) {
        uint32_t div = TbDivider();
        uint32_t ticks = instrs;
        if (div > 1u) { tbFrac += instrs; ticks = tbFrac / div; tbFrac -= ticks * div; }
        AdvanceTicks(ticks);
    }

    // Atomic reservation (lwarx / stwcx.)
    uint32_t reserveRaw = 0;     // the word lwarx read, as it lies in memory
    // lwarx: reads the word and takes the reservation. stwcx.: stores if the reservation still stands
    // and the word is still what lwarx read, as one atomic step against the other cores (which may be
    // on other host threads, where "nobody stored there since" cannot be seen any other way).
    uint32_t LoadReserve(uint32_t pa);
    bool StoreConditional(uint32_t pa, uint32_t val);
    uint32_t reserveAddr = 0;
    bool     reserveValid = false;

    bool     halted = true;
    bool     trace = false;
    uint64_t steps = 0;

    // Fast 1-entry 4 KiB direct-pointer I-TLB & D-TLB caches (invalidated on MSR/BAT/SR/SDR1/tlbie/exception)
    uint32_t ifetchTag = 0xFFFFFFFFu;
    const uint8_t* ifetchHostPtr = nullptr;
    bool     probeOnly = false;      // Translate() without raising exceptions
    const uint32_t* reserveMaskPtr = nullptr;

    console::Bus& GetBus() { return bus_; }
    uint32_t CoreId() const { return coreId_; }

    uint32_t dreadTag = 0xFFFFFFFFu;
    const uint8_t* dreadHostPtr = nullptr;

    uint32_t dwriteTag = 0xFFFFFFFFu;
    uint8_t* dwriteHostPtr = nullptr;
    uint32_t dwritePaBase = 0;

    // Bumped whenever the EA->PA mapping can change (SR/BAT/SDR1/HID4/tlbie), not on exceptions/MSR
    // changes; the software TLB is keyed on it.
    uint32_t mmuEpoch = 1;
    void MmuChanged() { mmuEpoch++; FlushTlb(); }
    void FlushTlb() {
        ifetchTag = 0xFFFFFFFFu;
        ifetchHostPtr = nullptr;
        dreadTag = 0xFFFFFFFFu;
        dreadHostPtr = nullptr;
        dwriteTag = 0xFFFFFFFFu;
        dwriteHostPtr = nullptr;
        wgTag = 0xFFFFFFFFu;
        noFillTag[0] = noFillTag[1] = 0xFFFFFFFFu;
    }
    // The page through which this core last reached its write-gather pipe (every graphics command word
    // is a store to it), so that those stores skip the address translation. Dropped with the caches above.
    uint32_t wgTag = 0xFFFFFFFFu, wgCore = 0;
    // The page last found to have no host memory behind it (a device), for reads and for writes: the
    // translated code's slow path need not try to enter it into its table again.
    uint32_t noFillTag[2] = { 0xFFFFFFFFu, 0xFFFFFFFFu };

    // JIT per-core state (see jit.cpp). Addressed from generated code relative to gpr[].
    void*    jitTlb = nullptr;     // data TLB of the current address space / MSR mode
    void*    jitFastMap = nullptr; // pc -> compiled block lookup table
    // Block key per 256 MiB segment: id of that segment's instruction mapping (its segment register and
    // the BATs inside it) plus the MSR bits blocks are compiled for. A block lies within one page, so
    // only its own segment's mapping decides which code it is.
    uint32_t jitSegKey[16]{};
    uint32_t jitSegId[16]{};
    uint32_t jitSegSr[16]{};
    uint64_t jitBatSig = 0;
    uint32_t jitCodeEpoch = 0;
    int32_t  jitMark = 0;          // instruction budget at the last guest-time sync
    uint32_t jitFail = 0;          // set by a JIT helper when the access raised an exception
    uint32_t jitSeenEpoch = 0;
    uint32_t jitSeenMsr = 0xFFFFFFFFu;
    uint32_t jitSpace = 0;
    uint32_t jitGen = 0xFFFFFFFFu;
    uint32_t jitSpaceEpoch = 0;

private:
    console::Bus& bus_;
    uint32_t coreId_ = 0;

    uint32_t ReadSpr(uint32_t spr);
    void     WriteSpr(uint32_t spr, uint32_t val);

    void UpdateCR0(uint32_t val);
    void UpdateCRField(uint32_t field, int32_t a, int32_t b);
    void UpdateCRFieldU(uint32_t field, uint32_t a, uint32_t b);
    bool CondMet(uint32_t bo, uint32_t bi);

    void ExecOp19(uint32_t insn); // CR ops, bclr, bcctr, rfi, isync
    void ExecOp31(uint32_t insn); // Extended integer, SPR, load/store indexed, cache, sync
    void ExecOp59(uint32_t insn); // Single-precision FPU
    void ExecOp63(uint32_t insn); // Double-precision FPU
    void ExecOp4(uint32_t insn);  // Paired Singles (PS)
};

} // namespace espresso
