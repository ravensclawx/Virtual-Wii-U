#pragma once
#include <array>
#include <cstdint>

// The ARM926EJ-S core (ARMv5TEJ: ARM and Thumb instructions, the enhanced DSP instructions, CP15 with the MMU).
// One model for the three chips that hold one: Starbuck in the Latte (big-endian, with the recompiler in
// jit.cpp), the GamePad host chip in the console (DRH) and the GamePad's main chip (DRC).
namespace cpu {

class Arm926;

// What the core is plugged into: the chip's memory and its interrupt lines.
class Arm926Bus {
public:
    virtual ~Arm926Bus() = default;
    // A host pointer to `len` bytes of plain memory at a physical address, or null (registers, nothing there).
    virtual uint8_t* GetPhysPtr(uint32_t addr, uint32_t len) = 0;
    virtual uint8_t Read8(uint32_t addr) = 0;
    virtual uint16_t Read16(uint32_t addr) = 0;
    virtual uint32_t Read32(uint32_t addr) = 0;
    virtual void Write8(uint32_t addr, uint8_t value) = 0;
    virtual void Write16(uint32_t addr, uint16_t value) = 0;
    virtual void Write32(uint32_t addr, uint32_t value) = 0;
    virtual bool IrqLine() = 0;
    virtual bool FiqLine() { return false; }
    // The program asked to wait for an interrupt. True: the chip has moved its time on and the core goes on;
    // false: the core stops (`waiting`) until an interrupt line is up.
    virtual bool WaitForInterrupt() { return false; }
    // The program invalidated its instruction cache (translated code is stale).
    virtual void InstructionCacheInvalidated() {}
};

// ARM926EJ-S (ARMv5TEJ) processor modes
enum CpuMode : uint32_t {
    MODE_USR = 0x10,
    MODE_FIQ = 0x11,
    MODE_IRQ = 0x12,
    MODE_SVC = 0x13,
    MODE_ABT = 0x17,
    MODE_UND = 0x1B,
    MODE_SYS = 0x1F,
};

constexpr uint32_t CPSR_N = 1u << 31;
constexpr uint32_t CPSR_Z = 1u << 30;
constexpr uint32_t CPSR_C = 1u << 29;
constexpr uint32_t CPSR_V = 1u << 28;
constexpr uint32_t CPSR_Q = 1u << 27;
constexpr uint32_t CPSR_I = 1u << 7;
constexpr uint32_t CPSR_F = 1u << 6;
constexpr uint32_t CPSR_T = 1u << 5;
constexpr uint32_t CPSR_MODE_MASK = 0x1Fu;

class Arm926 {
public:
    // What differs between the chips that hold this core.
    struct Config {
        bool bigEndian = false;             // byte order of memory (the SCTLR's B bit as the chip straps it)
        uint32_t resetSctlr = 0x00050078;   // control register at reset: 0x2000 puts the vectors at 0xFFFF0000
        uint32_t cacheType = 0x1D112152;    // the cache type register: the sizes of the caches this chip was built with
        bool checkAccess = false;           // domain access checks and the fast context switch extension
        const char* name = "";              // for messages
    };
    Arm926(Arm926Bus& bus, const Config& config);

    void Reset(uint32_t entryPoint);
    void Step();
    // The two halves of Step, for a caller that looks at the processor between them: an interrupt that is due
    // is entered, then the instruction at r[15] runs.
    void TakeInterrupt();
    void Execute();
    // Runs up to `budget` instructions with the interpreter. Returns how many; stops early while the processor
    // waits for an interrupt that is not there.
    uint32_t Run(uint32_t budget);
    // Debug only: called when execution reaches tapPc. For reading what a program
    // passes to a routine; it must not change the processor's state.
    uint32_t tapPc = 0; void (*tap)(void* ctx, Arm926& cpu) = nullptr; void* tapCtx = nullptr;
    uint32_t watchPc[16] = {}; unsigned watchPcs = 0; uint32_t watchMinR2 = 0;   // debug only: print the registers at these addresses

    // Memory access through CP15 MMU
    bool TranslateAddress(uint32_t vaddr, bool isWrite, bool isInstr, uint32_t& outPaddr);
    // Debug only: the physical address behind a virtual one, without touching the fault registers.
    bool Probe(uint32_t vaddr, uint32_t& outPaddr) {
        const uint32_t savedFar = cp15Far_, savedDfsr = cp15Dfsr_;
        const bool ok = TranslateAddress(vaddr, false, false, outPaddr);
        cp15Far_ = savedFar; cp15Dfsr_ = savedDfsr;
        return ok;
    }
    uint8_t  MemRead8(uint32_t vaddr);
    uint16_t MemRead16(uint32_t vaddr);
    uint32_t MemRead32(uint32_t vaddr);
    uint32_t FetchInstr32(uint32_t vaddr);
    uint16_t FetchInstr16(uint32_t vaddr);
    void MemWrite8(uint32_t vaddr, uint8_t val);
    void MemWrite16(uint32_t vaddr, uint16_t val);
    void MemWrite32(uint32_t vaddr, uint32_t val);

    // CP15 coprocessor
    uint32_t ReadCP15(uint32_t crn, uint32_t crm, uint32_t op1, uint32_t op2);
    void WriteCP15(uint32_t crn, uint32_t crm, uint32_t op1, uint32_t op2, uint32_t val);

    // Mode switching & exceptions
    void SetMode(uint32_t newMode);
    uint32_t GetSPSR() const;
    void SetSPSR(uint32_t val);
    void RaiseException(uint32_t vectorOffset, uint32_t newMode, uint32_t savedLR);

    void DumpState() const;

    std::array<uint32_t, 16> r{};
    uint32_t cpsr = MODE_SVC | CPSR_I | CPSR_F;
    uint64_t instrCount = 0;
    bool halted = false;
    bool waiting = false;       // stopped in a wait-for-interrupt until an interrupt is pending
    bool resetRequest = false;  // the chip's reset line: taken before the next instruction
    uint32_t curPc = 0;         // address of the instruction being run (for device models' messages)
    uint32_t watchWrite = 0;    // debug only: print writes to this word (0: none)
    // Debug only: called for an undefined instruction before the exception is taken (system call tracing).
    void (*onUndefined)(void* ctx, Arm926& cpu, uint32_t ins) = nullptr; void* onUndefinedCtx = nullptr;
    uint32_t Sctlr() const { return cp15Sctlr_; }
    uint64_t idleSkipped = 0;   // instructions credited to instrCount by the idle-loop skip

    // ---- recompiler state (see jit.cpp); kept near the start of the object for short offsets ----
    int32_t  jitCycles = 0;          // instructions left in the current quantum, minus one
    int32_t  jitCycleAdj = 0;        // cycles taken away to force an early exit
    uint32_t jitGen = 1;             // bumped whenever the address mapping may have changed
    uint32_t jitPad = 0;
    uint8_t*  jitLinkSite = nullptr; // rel32 field of the exit jump that wants to be linked to its target block
    uint32_t* jitSpsrPtr = &cpsr;    // active mode's SPSR (or &cpsr in USR/SYS), for inline MRS/MSR SPSR
    void*     jitState = nullptr;    // owning cpu::ArmJit::State* while running compiled code
    void (*jitAfterIo)(Arm926&) = nullptr; // called by JIT after MMIO writes / IRQ unmasking
    bool BigEndian() const { return be_; }
    bool CheckAccess() const { return checkAccess_; }
    uint32_t CacheType() const { return cacheType_; }
    friend class ArmJit;
    // Runs one ARM or Thumb instruction through the interpreter. True when control left the straight line.
    bool JitInterpret(uint32_t ins, uint32_t pc);
    // Raises a pending data abort for the instruction at `pc`. True when one was raised.
    bool JitDataAbort(uint32_t pc);
    // Physical page that holds the instruction at `vaddr` (false: not mapped, or not a 4 KB mapping).
    bool JitCodePage(uint32_t vaddr, uint32_t& ppage);

    Arm926Bus& GetBus() { return bus_; }
    bool CheckAndTakeIrq();

    // Hot banked/CP15 fields kept before tlb_ so JIT loads/stores reach them in one instruction.
    std::array<uint32_t, 7> rUsr_{};  // R8..R14 for USR/SYS
    uint32_t cp15Sctlr_ = 0;
    uint32_t cp15Ttb_ = 0;            // c2 Translation Table Base
    uint32_t cp15Dacr_ = 0;           // c3 Domain Access Control
    uint32_t cp15Dfsr_ = 0;           // c5 Data Fault Status
    uint32_t cp15Ifsr_ = 0;           // c5 Instruction Fault Status
    uint32_t cp15Far_ = 0;            // c6 Fault Address
    uint32_t cp15FcssePid_ = 0;       // c13 FCSE PID
    uint32_t cp15ContextId_ = 0;      // c13 Context ID

    // 4096-entry direct-mapped software TLB (4 KB page granularity)
    // Translated code compares the tag with the address less its in-page bits, but keeps the low one
    // or two bits so that an unaligned access misses. Bit 11 is never among the bits kept, so no address
    // matches this value. (It used to be 1, which an address 1 in the first page matched: a host crash.)
    static constexpr uint32_t kNoJitTag = 0x800u;
    struct TlbEntry {
        uint32_t vpage = 0xFFFFFFFFu;
        uint32_t ppage = 0;
        uint8_t* hostPtr = nullptr; // non-null for fast RAM access, null for MMIO
        uint32_t jitTag = kNoJitTag; // vpage << 12 for RAM pages, else kNoJitTag
        // Page address (vpage << 12) once the translator has confirmed that every block it holds for
        // the physical page still matches the guest's bytes; kNoJitTag after every fill.
        uint32_t codeTag = kNoJitTag;
        intptr_t jitAddend = 0;     // hostPtr - (vpage << 12): host address = addend + guest address
    };
    static constexpr uint32_t TLB_SIZE = 4096;
    static constexpr uint32_t TLB_MASK = TLB_SIZE - 1;
    std::array<TlbEntry, TLB_SIZE> tlb_{};
    // Forgets every cached translation (the chip calls it when it changes what a physical page is). A program
    // invalidates often with only a few entries in use: only those are cleared (tlbUsed_ lists every entry
    // filled since the last time).
    void InvalidateTLB() {
        for (uint32_t i = 0; i < tlbUsedN_; i++) { auto& e = tlb_[tlbUsed_[i]]; e.vpage = 0xFFFFFFFFu; e.jitTag = kNoJitTag; e.codeTag = kNoJitTag; }
        tlbUsedN_ = 0;
        jitGen++;
    }

private:
    bool CheckCond(uint32_t cond) const;
    void ExecARM(uint32_t instr);
    void ExecThumb(uint16_t instr);

    uint32_t ReadUserReg(int idx) const;
    void WriteUserReg(int idx, uint32_t val);

    Arm926Bus& bus_;
    const bool be_;
    const uint32_t resetSctlr_;
    const bool checkAccess_;
    const uint32_t cacheType_;
    const char* const name_;
    uint16_t Ld16(const uint8_t* p) const;
    uint32_t Ld32(const uint8_t* p) const;
    void St16(uint8_t* p, uint16_t v) const;
    void St32(uint8_t* p, uint32_t v) const;
    void Undefined(uint32_t ins);

    void UpdateSpsrPtr() {
        switch (cpsr & CPSR_MODE_MASK) {
        case MODE_FIQ: jitSpsrPtr = &spsrFiq_; break;
        case MODE_SVC: jitSpsrPtr = &spsrSvc_; break;
        case MODE_ABT: jitSpsrPtr = &spsrAbt_; break;
        case MODE_IRQ: jitSpsrPtr = &spsrIrq_; break;
        case MODE_UND: jitSpsrPtr = &spsrUnd_; break;
        default:       jitSpsrPtr = &cpsr;     break;
        }
    }

    // Banked registers (rUsr_ is kept before tlb_ for short JIT offsets)
    std::array<uint32_t, 7> rFiq_{};  // R8..R14 for FIQ
    std::array<uint32_t, 2> rSvc_{};  // R13..R14 for SVC
    std::array<uint32_t, 2> rAbt_{};  // R13..R14 for ABT
    std::array<uint32_t, 2> rIrq_{};  // R13..R14 for IRQ
    std::array<uint32_t, 2> rUnd_{};  // R13..R14 for UND

    uint32_t spsrFiq_ = 0, spsrSvc_ = 0, spsrAbt_ = 0, spsrIrq_ = 0, spsrUnd_ = 0;

    void NoteTlbFill(uint32_t index, const TlbEntry& before) {
        if (before.vpage == 0xFFFFFFFFu) tlbUsed_[tlbUsedN_++] = uint16_t(index); // at most once per entry
    }
    std::array<uint16_t, TLB_SIZE> tlbUsed_{};
    uint32_t tlbUsedN_ = 0;

    bool dataAbortPending_ = false;
    uint32_t abortsShown_ = 0;
};


} // namespace cpu
