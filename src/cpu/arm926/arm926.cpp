#include <vector>
#include <cstdlib>
#include "cpu/arm926/arm926.h"
#include <cstdio>
#include <cstring>

namespace cpu {

// Words in directly mapped memory, in the chip's byte order.
inline uint16_t Arm926::Ld16(const uint8_t* p) const { uint16_t v; std::memcpy(&v, p, 2); return be_ ? __builtin_bswap16(v) : v; }
inline uint32_t Arm926::Ld32(const uint8_t* p) const { uint32_t v; std::memcpy(&v, p, 4); return be_ ? __builtin_bswap32(v) : v; }
inline void Arm926::St16(uint8_t* p, uint16_t v) const { if (be_) v = __builtin_bswap16(v); std::memcpy(p, &v, 2); }
inline void Arm926::St32(uint8_t* p, uint32_t v) const { if (be_) v = __builtin_bswap32(v); std::memcpy(p, &v, 4); }

static inline uint32_t ror32(uint32_t v, uint32_t s) {
    s &= 31u;
    return s ? ((v >> s) | (v << (32u - s))) : v;
}

static inline int32_t sext(uint32_t v, int bits) {
    uint32_t m = 1u << (bits - 1);
    return int32_t((v ^ m) - m);
}

Arm926::Arm926(Arm926Bus& bus, const Config& config) : bus_(bus), be_(config.bigEndian), resetSctlr_(config.resetSctlr), checkAccess_(config.checkAccess), cacheType_(config.cacheType), name_(config.name) {
    cp15Sctlr_ = resetSctlr_;
    UpdateSpsrPtr();
}

void Arm926::Reset(uint32_t entryPoint) {
    r.fill(0);
    rUsr_.fill(0);
    rFiq_.fill(0);
    rSvc_.fill(0);
    rAbt_.fill(0);
    rIrq_.fill(0);
    rUnd_.fill(0);
    spsrFiq_ = spsrSvc_ = spsrAbt_ = spsrIrq_ = spsrUnd_ = 0;
    cpsr = MODE_SVC | CPSR_I | CPSR_F;
    UpdateSpsrPtr();
    cp15Sctlr_ = resetSctlr_;
    waiting = false; resetRequest = false;
    cp15Ttb_ = 0;
    cp15Dacr_ = 0;
    r[15] = entryPoint;
    instrCount = 0;
    halted = false;
    dataAbortPending_ = false;
    InvalidateTLB();
}

void Arm926::SetMode(uint32_t newMode) {
    uint32_t oldMode = cpsr & CPSR_MODE_MASK;
    newMode &= CPSR_MODE_MASK;
    if (oldMode == newMode) return;

    // Save old banked registers
    if (oldMode == MODE_FIQ) {
        for (int i = 0; i < 7; i++) rFiq_[i] = r[8 + i];
    } else {
        for (int i = 0; i < 5; i++) rUsr_[i] = r[8 + i];
        switch (oldMode) {
        case MODE_USR: case MODE_SYS: rUsr_[5] = r[13]; rUsr_[6] = r[14]; break;
        case MODE_SVC: rSvc_[0] = r[13]; rSvc_[1] = r[14]; break;
        case MODE_ABT: rAbt_[0] = r[13]; rAbt_[1] = r[14]; break;
        case MODE_IRQ: rIrq_[0] = r[13]; rIrq_[1] = r[14]; break;
        case MODE_UND: rUnd_[0] = r[13]; rUnd_[1] = r[14]; break;
        }
    }

    // Load new banked registers
    if (newMode == MODE_FIQ) {
        for (int i = 0; i < 7; i++) r[8 + i] = rFiq_[i];
    } else {
        for (int i = 0; i < 5; i++) r[8 + i] = rUsr_[i];
        switch (newMode) {
        case MODE_USR: case MODE_SYS: r[13] = rUsr_[5]; r[14] = rUsr_[6]; break;
        case MODE_SVC: r[13] = rSvc_[0]; r[14] = rSvc_[1]; break;
        case MODE_ABT: r[13] = rAbt_[0]; r[14] = rAbt_[1]; break;
        case MODE_IRQ: r[13] = rIrq_[0]; r[14] = rIrq_[1]; break;
        case MODE_UND: r[13] = rUnd_[0]; r[14] = rUnd_[1]; break;
        }
    }

    cpsr = (cpsr & ~CPSR_MODE_MASK) | newMode;
    UpdateSpsrPtr();
}

uint32_t Arm926::GetSPSR() const {
    switch (cpsr & CPSR_MODE_MASK) {
    case MODE_FIQ: return spsrFiq_;
    case MODE_SVC: return spsrSvc_;
    case MODE_ABT: return spsrAbt_;
    case MODE_IRQ: return spsrIrq_;
    case MODE_UND: return spsrUnd_;
    default: return cpsr;
    }
}

void Arm926::SetSPSR(uint32_t val) {
    switch (cpsr & CPSR_MODE_MASK) {
    case MODE_FIQ: spsrFiq_ = val; break;
    case MODE_SVC: spsrSvc_ = val; break;
    case MODE_ABT: spsrAbt_ = val; break;
    case MODE_IRQ: spsrIrq_ = val; break;
    case MODE_UND: spsrUnd_ = val; break;
    }
}

uint32_t Arm926::ReadUserReg(int idx) const {
    uint32_t mode = cpsr & CPSR_MODE_MASK;
    if (idx < 8 || mode == MODE_USR || mode == MODE_SYS) return r[idx];
    if (idx >= 8 && idx <= 12) return (mode == MODE_FIQ) ? rUsr_[idx - 8] : r[idx];
    if (idx == 13) return rUsr_[5];
    if (idx == 14) return rUsr_[6];
    return r[15];
}

void Arm926::WriteUserReg(int idx, uint32_t val) {
    uint32_t mode = cpsr & CPSR_MODE_MASK;
    if (idx < 8 || mode == MODE_USR || mode == MODE_SYS) { r[idx] = val; return; }
    if (idx >= 8 && idx <= 12) {
        if (mode == MODE_FIQ) rUsr_[idx - 8] = val;
        else r[idx] = val;
        return;
    }
    if (idx == 13) { rUsr_[5] = val; return; }
    if (idx == 14) { rUsr_[6] = val; return; }
    r[15] = val;
}

void Arm926::RaiseException(uint32_t vectorOffset, uint32_t newMode, uint32_t savedLR) {
    uint32_t oldCpsr = cpsr;
    SetMode(newMode);
    SetSPSR(oldCpsr);
    cpsr = (cpsr & ~CPSR_T) | CPSR_I;
    if (newMode == MODE_FIQ) cpsr |= CPSR_F;
    r[14] = savedLR;
    uint32_t vecBase = (cp15Sctlr_ & (1u << 13)) ? 0xFFFF0000u : 0x00000000u;
    r[15] = vecBase + vectorOffset;
}

uint8_t Arm926::MemRead8(uint32_t vaddr) {
    uint32_t vp = vaddr >> 12;
    const auto& e = tlb_[vp & TLB_MASK];
    if (e.vpage == vp) {
        if (e.hostPtr) return e.hostPtr[vaddr & 0xFFFu];
        return bus_.Read8(e.ppage | (vaddr & 0xFFFu));
    }
    uint32_t paddr = 0;
    if (!TranslateAddress(vaddr, false, false, paddr)) { dataAbortPending_ = true; return 0; }
    return bus_.Read8(paddr);
}

uint16_t Arm926::MemRead16(uint32_t vaddr) {
    uint32_t vp = vaddr >> 12;
    const auto& e = tlb_[vp & TLB_MASK];
    if (e.vpage == vp) {
        if (e.hostPtr) {
            uint32_t off = (vaddr & 0xFFFu) & ~1u;
            return Ld16(e.hostPtr + off);
        }
        return bus_.Read16(e.ppage | (vaddr & 0xFFFu));
    }
    uint32_t paddr = 0;
    if (!TranslateAddress(vaddr, false, false, paddr)) { dataAbortPending_ = true; return 0; }
    return bus_.Read16(paddr);
}

uint32_t Arm926::MemRead32(uint32_t vaddr) {
    uint32_t vp = vaddr >> 12;
    const auto& e = tlb_[vp & TLB_MASK];
    uint32_t val;
    if (e.vpage == vp) {
        if (e.hostPtr) {
            uint32_t off = (vaddr & 0xFFFu) & ~3u;
            const uint8_t* p = e.hostPtr + off;
            val = Ld32(p);
        } else {
            val = bus_.Read32((e.ppage | (vaddr & 0xFFFu)) & ~3u);
        }
    } else {
        uint32_t paddr = 0;
        if (!TranslateAddress(vaddr, false, false, paddr)) { dataAbortPending_ = true; return 0; }
        val = bus_.Read32(paddr & ~3u);
    }
    uint32_t rot = (vaddr & 3u) * 8u;
    return rot ? ror32(val, rot) : val;
}

uint32_t Arm926::FetchInstr32(uint32_t vaddr) {
    uint32_t vp = vaddr >> 12;
    const auto& e = tlb_[vp & TLB_MASK];
    if (e.vpage == vp && e.hostPtr) {
        const uint8_t* p = e.hostPtr + ((vaddr & 0xFFFu) & ~3u);
        return Ld32(p);
    }
    uint32_t paddr = 0;
    if (!TranslateAddress(vaddr, false, true, paddr)) {
        RaiseException(0x0C, MODE_ABT, vaddr + 4);
        return 0;
    }
    return bus_.Read32(paddr & ~3u);
}

uint16_t Arm926::FetchInstr16(uint32_t vaddr) {
    uint32_t vp = vaddr >> 12;
    const auto& e = tlb_[vp & TLB_MASK];
    if (e.vpage == vp && e.hostPtr) {
        const uint8_t* p = e.hostPtr + ((vaddr & 0xFFFu) & ~1u);
        return Ld16(p);
    }
    uint32_t paddr = 0;
    if (!TranslateAddress(vaddr, false, true, paddr)) {
        RaiseException(0x0C, MODE_ABT, vaddr + 4);
        return 0;
    }
    return bus_.Read16(paddr & ~1u);
}

// Debug only: watchWrite prints the writes to one word of memory.
static void WWatchHit(const Arm926& c, uint32_t va, uint32_t val, int sz) {
    std::printf("[WWATCH] va=%08x val=%08x sz=%d pc=%08x lr=%08x r0-r3 %x %x %x %x\n", va, val, sz, c.r[15], c.r[14], c.r[0], c.r[1], c.r[2], c.r[3]);
}
static inline void WWatch(const Arm926& c, uint32_t va, uint32_t val, int sz) {
    if (__builtin_expect(c.watchWrite != 0, 0) && (va & ~3u) == (c.watchWrite & ~3u)) WWatchHit(c, va, val, sz);
}

void Arm926::MemWrite8(uint32_t vaddr, uint8_t val) {
    WWatch(*this, vaddr, val, 1);
    uint32_t vp = vaddr >> 12;
    const auto& e = tlb_[vp & TLB_MASK];
    if (e.vpage == vp) {
        if (e.hostPtr) { e.hostPtr[vaddr & 0xFFFu] = val; return; }
        bus_.Write8(e.ppage | (vaddr & 0xFFFu), val);
        return;
    }
    uint32_t paddr = 0;
    if (!TranslateAddress(vaddr, true, false, paddr)) { dataAbortPending_ = true; return; }
    bus_.Write8(paddr, val);
}

void Arm926::MemWrite16(uint32_t vaddr, uint16_t val) {
    WWatch(*this, vaddr, val, 2);
    uint32_t vp = vaddr >> 12;
    const auto& e = tlb_[vp & TLB_MASK];
    if (e.vpage == vp) {
        if (e.hostPtr) {
            uint8_t* p = e.hostPtr + ((vaddr & 0xFFFu) & ~1u);
            St16(p, val);
            return;
        }
        bus_.Write16(e.ppage | (vaddr & 0xFFFu), val);
        return;
    }
    uint32_t paddr = 0;
    if (!TranslateAddress(vaddr, true, false, paddr)) { dataAbortPending_ = true; return; }
    bus_.Write16(paddr, val);
}

void Arm926::MemWrite32(uint32_t vaddr, uint32_t val) {
    WWatch(*this, vaddr, val, 4);
    uint32_t vp = vaddr >> 12;
    const auto& e = tlb_[vp & TLB_MASK];
    if (e.vpage == vp) {
        if (e.hostPtr) {
            uint8_t* p = e.hostPtr + ((vaddr & 0xFFFu) & ~3u);
            St32(p, val);
            return;
        }
        bus_.Write32((e.ppage | (vaddr & 0xFFFu)) & ~3u, val);
        return;
    }
    uint32_t paddr = 0;
    if (!TranslateAddress(vaddr, true, false, paddr)) { dataAbortPending_ = true; return; }
    bus_.Write32(paddr & ~3u, val);
}

bool Arm926::CheckCond(uint32_t cond) const {
    bool N = (cpsr & CPSR_N) != 0;
    bool Z = (cpsr & CPSR_Z) != 0;
    bool C = (cpsr & CPSR_C) != 0;
    bool V = (cpsr & CPSR_V) != 0;
    switch (cond) {
    case 0x0: return Z;
    case 0x1: return !Z;
    case 0x2: return C;
    case 0x3: return !C;
    case 0x4: return N;
    case 0x5: return !N;
    case 0x6: return V;
    case 0x7: return !V;
    case 0x8: return C && !Z;
    case 0x9: return !C || Z;
    case 0xA: return N == V;
    case 0xB: return N != V;
    case 0xC: return !Z && (N == V);
    case 0xD: return Z || (N != V);
    case 0xE: return true;
    case 0xF: return true; // unconditional (BLX imm etc.)
    }
    return false;
}

bool Arm926::CheckAndTakeIrq() {
    if (!(cpsr & CPSR_I) && bus_.IrqLine()) {
        RaiseException(0x18, MODE_IRQ, r[15] + 4);
        return true;
    }
    return false;
}

void Arm926::Step() {
    if (halted) return;
    if (__builtin_expect(resetRequest, 0)) Reset((resetSctlr_ & 0x2000u) ? 0xFFFF0000u : 0u);

    TakeInterrupt();
    Execute();
}

// An interrupt is taken between instructions.
void Arm926::TakeInterrupt() {
    if (!(cpsr & CPSR_F) && bus_.FiqLine()) RaiseException(0x1C, MODE_FIQ, r[15] + 4);
    else if (!(cpsr & CPSR_I) && bus_.IrqLine()) RaiseException(0x18, MODE_IRQ, r[15] + 4);
}

void Arm926::Execute() {
    uint32_t pc = r[15];
    curPc = pc;
    dataAbortPending_ = false;

    if (cpsr & CPSR_T) {
        uint16_t ins = FetchInstr16(pc);
        if (r[15] != pc) return; // prefetch abort
        r[15] = pc + 2;
        ExecThumb(ins);
    } else {
        uint32_t ins = FetchInstr32(pc);
        if (r[15] != pc) return; // prefetch abort
        r[15] = pc + 4;
        ExecARM(ins);
    }

    if (dataAbortPending_) {
        dataAbortPending_ = false;
        if (abortsShown_ < 16) {
            abortsShown_++;
            std::fprintf(stderr, "[ARM926%s] data abort at pc %08x: address %08x, status %x; r0-r7 %x %x %x %x %x %x %x %x sp %x lr %x\n", name_, pc, cp15Far_, cp15Dfsr_,
                         r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[13], r[14]);
        }
        RaiseException(0x10, MODE_ABT, pc + 8);
    }

    instrCount++;
}

uint32_t Arm926::Run(uint32_t budget) {
    uint32_t total = 0;
    while (total < budget && !halted) {
        if (waiting) {
            if (!bus_.IrqLine() && !bus_.FiqLine() && !resetRequest) break;
            waiting = false;
        }
        if (__builtin_expect(tapPc != 0 && r[15] == tapPc, 0)) tap(tapCtx, *this);
        if (__builtin_expect(watchPcs != 0, 0))
            for (unsigned i = 0; i < watchPcs; i++)
                if (r[15] == watchPc[i]) {
                    if (r[2] < watchMinR2) continue;            // (debug: only calls whose third argument is at least this)
                    uint32_t st[8] = {}; for (int k = 0; k < 8; k++) { uint32_t pa; if (TranslateAddress(r[13] + 4u * k, false, false, pa)) st[k] = MemRead32(r[13] + 4u * k); }
                    std::printf("[pc %x] sp %x stack %x %x %x %x %x %x %x %x\n", r[15], r[13], st[0], st[1], st[2], st[3], st[4], st[5], st[6], st[7]);
                    std::printf("[pc %x] r0 %x r1 %x r2 %x r3 %x r4 %x r5 %x r6 %x r7 %x lr %x\n", r[15], r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[14]);
                    if (tap) tap(tapCtx, *this);
                }
        Step();
        total++;
    }
    return total;
}

// For the recompiler: runs one instruction it does not translate. True when control left the straight line.
bool Arm926::JitInterpret(uint32_t ins, uint32_t pc) {
    dataAbortPending_ = false;
    curPc = pc;
    if (cpsr & CPSR_T) {
        r[15] = pc + 2;
        ExecThumb(uint16_t(ins));
        JitDataAbort(pc);
        return true;
    }
    r[15] = pc + 4;
    ExecARM(ins);
    if (__builtin_expect(dataAbortPending_, 0)) return JitDataAbort(pc);
    return r[15] != pc + 4 || (cpsr & CPSR_T) != 0;
}

bool Arm926::JitDataAbort(uint32_t pc) {
    if (__builtin_expect(!dataAbortPending_, 1)) return false;
    dataAbortPending_ = false;
    if (abortsShown_ < 16) { abortsShown_++; std::fprintf(stderr, "[ARM926%s] data abort at pc %08x: address %08x, status %x\n", name_, pc, cp15Far_, cp15Dfsr_); }
    RaiseException(0x10, MODE_ABT, pc + 8);
    return true;
}

bool Arm926::JitCodePage(uint32_t vaddr, uint32_t& ppage) {
    uint32_t vp = vaddr >> 12;
    const auto& e = tlb_[vp & TLB_MASK];
    if (e.vpage != vp) {
        uint32_t pa = 0;
        if (!TranslateAddress(vaddr, false, true, pa)) return false;
        if (e.vpage != vp) return false; // 1 KB tiny pages are not cached: leave them to the interpreter
    }
    ppage = e.ppage;
    return true;
}

void Arm926::DumpState() const {
    std::printf("=== ARM926EJ-S State (instr=%llu, mode=0x%02x, CPSR=0x%08x, SCTLR=0x%08x, TTB=0x%08x) ===\n",
                (unsigned long long)instrCount, cpsr & 0x1F, cpsr, cp15Sctlr_, cp15Ttb_);
    for (int i = 0; i < 16; i += 4) {
        std::printf("  R%02d=%08x  R%02d=%08x  R%02d=%08x  R%02d=%08x\n",
                    i, r[i], i+1, r[i+1], i+2, r[i+2], i+3, r[i+3]);
    }
}

void Arm926::Undefined(uint32_t ins) {
    if (__builtin_expect(onUndefined != nullptr, 0)) onUndefined(onUndefinedCtx, *this, ins);
    RaiseException(0x04, MODE_UND, r[15]);
}

void Arm926::ExecARM(uint32_t ins) {
    uint32_t cond = ins >> 28;
    uint32_t pcPlus8 = r[15] + 4; // r[15] is already pc+4

    // Unconditional ARMv5 instructions (cond == 0xF)
    if (cond == 0xF) {
        if ((ins & 0x0E000000u) == 0x0A000000u) {
            // BLX immediate (switch to Thumb)
            int32_t off = (sext(ins & 0x00FFFFFFu, 24) << 2) | (((ins >> 24) & 1u) << 1);
            r[14] = r[15];
            r[15] = pcPlus8 + off;
            cpsr |= CPSR_T;
            return;
        }
        if ((ins & 0x0D70F000u) == 0x0550F000u) {
            // PLD (prefetch hint) -> NOP
            return;
        }
        Undefined(ins);
        return;
    }

    if (!CheckCond(cond)) return;

    auto readReg = [&](uint32_t reg) -> uint32_t {
        return (reg == 15) ? pcPlus8 : r[reg];
    };

    // 1. Branch & Exchange / BLX register / CLZ
    if ((ins & 0x0FFFFFF0u) == 0x012FFF10u) {
        // BX Rm
        uint32_t target = readReg(ins & 0xFu);
        if (target & 1u) { cpsr |= CPSR_T; r[15] = target & ~1u; }
        else { cpsr &= ~CPSR_T; r[15] = target & ~3u; }
        return;
    }
    if ((ins & 0x0FFFFFF0u) == 0x012FFF30u) {
        // BLX Rm
        uint32_t target = readReg(ins & 0xFu);
        r[14] = r[15];
        if (target & 1u) { cpsr |= CPSR_T; r[15] = target & ~1u; }
        else { cpsr &= ~CPSR_T; r[15] = target & ~3u; }
        return;
    }
    if ((ins & 0x0FFF0FF0u) == 0x016F0F10u) {
        // CLZ Rd, Rm
        uint32_t rm = readReg(ins & 0xFu);
        uint32_t rd = (ins >> 12) & 0xFu;
        r[rd] = rm ? (uint32_t)__builtin_clz(rm) : 32u;
        return;
    }

    // 2. Branch / Branch with Link (B / BL)
    if ((ins & 0x0E000000u) == 0x0A000000u) {
        if (ins & (1u << 24)) r[14] = r[15];
        int32_t off = sext(ins & 0x00FFFFFFu, 24) << 2;
        r[15] = pcPlus8 + off;
        return;
    }

    // 3. SWI / SVC
    if ((ins & 0x0F000000u) == 0x0F000000u) {
        RaiseException(0x08, MODE_SVC, r[15]);
        return;
    }

    // 4. Coprocessor Register Transfer (MRC / MCR)
    if ((ins & 0x0F000010u) == 0x0E000010u) {
        uint32_t cpNum = (ins >> 8) & 0xFu;
        uint32_t crn = (ins >> 16) & 0xFu;
        uint32_t rd  = (ins >> 12) & 0xFu;
        uint32_t crm = ins & 0xFu;
        uint32_t op1 = (ins >> 21) & 0x7u;
        uint32_t op2 = (ins >> 5) & 0x7u;
        bool isLoad = (ins & (1u << 20)) != 0;
        if (cpNum == 15) {
            if (isLoad) {
                uint32_t v = ReadCP15(crn, crm, op1, op2);
                if (rd == 15) cpsr = (cpsr & 0x0FFFFFFFu) | (v & 0xF0000000u);
                else r[rd] = v;
            } else {
                WriteCP15(crn, crm, op1, op2, readReg(rd));
            }
        } else if (cpNum == 14) {
            if (isLoad && rd != 15) r[rd] = 0;            // the debug coprocessor: nothing attached
        } else {
            Undefined(ins);
        }
        return;
    }

    // 5. SWP / SWPB
    if ((ins & 0x0FB00FF0u) == 0x01000090u) {
        uint32_t rn = (ins >> 16) & 0xFu;
        uint32_t rd = (ins >> 12) & 0xFu;
        uint32_t rm = ins & 0xFu;
        uint32_t addr = readReg(rn);
        if (ins & (1u << 22)) {
            uint8_t old = MemRead8(addr);
            MemWrite8(addr, uint8_t(readReg(rm)));
            r[rd] = old;
        } else {
            uint32_t old = MemRead32(addr);
            MemWrite32(addr, readReg(rm));
            r[rd] = old;
        }
        return;
    }

    // 6. Multiply & Multiply-Accumulate (MUL / MLA / UMULL / UMLAL / SMULL / SMLAL)
    if ((ins & 0x0FC000F0u) == 0x00000090u) {
        uint32_t rd = (ins >> 16) & 0xFu;
        uint32_t rn = (ins >> 12) & 0xFu;
        uint32_t rs = (ins >> 8) & 0xFu;
        uint32_t rm = ins & 0xFu;
        bool acc = (ins & (1u << 21)) != 0;
        bool s = (ins & (1u << 20)) != 0;
        uint32_t res = readReg(rm) * readReg(rs) + (acc ? readReg(rn) : 0);
        r[rd] = res;
        if (s) {
            cpsr = (cpsr & ~(CPSR_N | CPSR_Z)) | (res & CPSR_N) | (res == 0 ? CPSR_Z : 0);
        }
        return;
    }
    if ((ins & 0x0F8000F0u) == 0x00800090u) {
        uint32_t rdHi = (ins >> 16) & 0xFu;
        uint32_t rdLo = (ins >> 12) & 0xFu;
        uint32_t rs   = (ins >> 8) & 0xFu;
        uint32_t rm   = ins & 0xFu;
        bool isSigned = (ins & (1u << 22)) != 0;
        bool acc      = (ins & (1u << 21)) != 0;
        bool s        = (ins & (1u << 20)) != 0;
        uint64_t res = 0;
        if (isSigned) {
            res = uint64_t(int64_t(int32_t(readReg(rm))) * int64_t(int32_t(readReg(rs))));
        } else {
            res = uint64_t(readReg(rm)) * uint64_t(readReg(rs));
        }
        if (acc) res += (uint64_t(readReg(rdHi)) << 32) | uint64_t(readReg(rdLo));
        r[rdLo] = uint32_t(res);
        r[rdHi] = uint32_t(res >> 32);
        if (s) {
            cpsr = (cpsr & ~(CPSR_N | CPSR_Z)) | ((r[rdHi] & 0x80000000u) ? CPSR_N : 0) | (res == 0 ? CPSR_Z : 0);
        }
        return;
    }

    // 7. Halfword / Signed Byte / Doubleword Data Transfer (LDRH/STRH/LDRSB/LDRSH/LDRD/STRD)
    if ((ins & 0x0E000090u) == 0x00000090u && ((ins >> 5) & 3u) != 0) {
        bool P = (ins & (1u << 24)) != 0;
        bool U = (ins & (1u << 23)) != 0;
        bool I = (ins & (1u << 22)) != 0;
        bool W = (ins & (1u << 21)) != 0;
        bool L = (ins & (1u << 20)) != 0;
        uint32_t rn = (ins >> 16) & 0xFu;
        uint32_t rd = (ins >> 12) & 0xFu;
        uint32_t sh = (ins >> 5) & 3u;
        uint32_t off = I ? (((ins >> 4) & 0xF0u) | (ins & 0xFu)) : readReg(ins & 0xFu);
        uint32_t base = readReg(rn);
        uint32_t addr = P ? (U ? base + off : base - off) : base;

        if (!L && sh == 1) { // STRH
            MemWrite16(addr, uint16_t(readReg(rd)));
        } else if (!L && sh == 2) { // LDRD
            r[rd] = MemRead32(addr);
            r[rd + 1] = MemRead32(addr + 4);
        } else if (!L && sh == 3) { // STRD
            MemWrite32(addr, readReg(rd));
            MemWrite32(addr + 4, readReg(rd + 1));
        } else if (L && sh == 1) { // LDRH
            r[rd] = MemRead16(addr);
        } else if (L && sh == 2) { // LDRSB
            r[rd] = uint32_t(int32_t(int8_t(MemRead8(addr))));
        } else if (L && sh == 3) { // LDRSH
            r[rd] = uint32_t(int32_t(int16_t(MemRead16(addr))));
        }
        if (!P || W) {
            if (!(L && rn == rd))
                r[rn] = U ? base + off : base - off;
        }
        return;
    }

    // Saturating add and subtract (QADD / QSUB / QDADD / QDSUB)
    if ((ins & 0x0F900FF0u) == 0x01000050u) {
        auto sat = [&](int64_t v) -> int32_t {
            if (v > INT32_MAX) { cpsr |= CPSR_Q; return INT32_MAX; }
            if (v < INT32_MIN) { cpsr |= CPSR_Q; return INT32_MIN; }
            return int32_t(v);
        };
        const int32_t m = int32_t(readReg(ins & 0xFu)), n = int32_t(readReg((ins >> 16) & 0xFu));
        int32_t res = 0;
        switch ((ins >> 21) & 3u) {
        case 0: res = sat(int64_t(m) + n); break;
        case 1: res = sat(int64_t(m) - n); break;
        case 2: res = sat(int64_t(m) + sat(int64_t(n) * 2)); break;
        case 3: res = sat(int64_t(m) - sat(int64_t(n) * 2)); break;
        }
        r[(ins >> 12) & 0xFu] = uint32_t(res);
        return;
    }
    // Breakpoint
    if ((ins & 0x0FF000F0u) == 0x01200070u) {
        std::fprintf(stderr, "[ARM926%s] BKPT at %08x\n", name_, r[15] - 4);
        RaiseException(0x0C, MODE_ABT, r[15]);
        return;
    }
    // Signed 16-bit multiplies (SMLAxy / SMLAWy / SMULWy / SMLALxy / SMULxy)
    if ((ins & 0x0F900090u) == 0x01000080u) {
        const uint32_t rd = (ins >> 16) & 0xFu, rn = (ins >> 12) & 0xFu, rs = (ins >> 8) & 0xFu, rm = ins & 0xFu;
        const bool x = (ins >> 5) & 1u, y = (ins >> 6) & 1u;
        const int32_t a = x ? int16_t(r[rm] >> 16) : int16_t(r[rm]);
        const int32_t b = y ? int16_t(r[rs] >> 16) : int16_t(r[rs]);
        switch ((ins >> 21) & 3u) {
        case 0: {
            const int64_t v = int64_t(a * b) + int32_t(r[rn]);
            if (v != int32_t(v)) cpsr |= CPSR_Q;
            r[rd] = uint32_t(v);
            break;
        }
        case 1: {
            int64_t v = (int64_t(int32_t(r[rm])) * b) >> 16;
            if (!x) { const int64_t sum = v + int32_t(r[rn]); if (sum != int32_t(sum)) cpsr |= CPSR_Q; v = sum; }
            r[rd] = uint32_t(v);
            break;
        }
        case 2: {
            int64_t acc = int64_t((uint64_t(r[rd]) << 32) | r[rn]);
            acc += int64_t(a) * b;
            r[rn] = uint32_t(acc); r[rd] = uint32_t(uint64_t(acc) >> 32);
            break;
        }
        case 3: r[rd] = uint32_t(a * b); break;
        }
        return;
    }

    // 8. MRS / MSR
    if ((ins & 0x0FBF0FFFu) == 0x010F0000u) {
        // MRS Rd, CPSR/SPSR
        uint32_t rd = (ins >> 12) & 0xFu;
        bool useSpsr = (ins & (1u << 22)) != 0;
        r[rd] = useSpsr ? GetSPSR() : cpsr;
        return;
    }
    if ((ins & 0x0FB0FFF0u) == 0x0120F000u || (ins & 0x0FB0F000u) == 0x0320F000u) {
        // MSR CPSR/SPSR, Rm / #imm
        bool isImm = (ins & (1u << 25)) != 0;
        bool useSpsr = (ins & (1u << 22)) != 0;
        uint32_t val = isImm ? ror32(ins & 0xFFu, ((ins >> 8) & 0xFu) * 2u) : readReg(ins & 0xFu);
        uint32_t mask = 0;
        if (ins & (1u << 16)) mask |= 0x000000FFu;
        if (ins & (1u << 17)) mask |= 0x0000FF00u;
        if (ins & (1u << 18)) mask |= 0x00FF0000u;
        if (ins & (1u << 19)) mask |= 0xFF000000u;
        if ((cpsr & CPSR_MODE_MASK) == MODE_USR) mask &= 0xFF000000u;
        if (useSpsr) {
            SetSPSR((GetSPSR() & ~mask) | (val & mask));
        } else {
            uint32_t next = (cpsr & ~mask) | (val & mask);
            if (mask & 0x1Fu) SetMode(next & CPSR_MODE_MASK);
            cpsr = (next & ~CPSR_MODE_MASK) | (cpsr & CPSR_MODE_MASK);
        }
        return;
    }

    // 9. Data Processing (ALU)
    if ((ins & 0x0C000000u) == 0x00000000u) {
        bool I = (ins & (1u << 25)) != 0;
        uint32_t opcode = (ins >> 21) & 0xFu;
        bool S = (ins & (1u << 20)) != 0;
        uint32_t rn = (ins >> 16) & 0xFu;
        uint32_t rd = (ins >> 12) & 0xFu;

        uint32_t carryOut = (cpsr & CPSR_C) ? 1u : 0u;
        uint32_t op2 = 0;

        if (I) {
            uint32_t rot = ((ins >> 8) & 0xFu) * 2u;
            op2 = ror32(ins & 0xFFu, rot);
            if (rot != 0) carryOut = (op2 >> 31) & 1u;
        } else {
            uint32_t rm = ins & 0xFu;
            uint32_t shiftType = (ins >> 5) & 3u;
            bool regShift = (ins & (1u << 4)) != 0;
            uint32_t val = (rm == 15) ? (pcPlus8 + (regShift ? 4 : 0)) : r[rm];
            uint32_t amt = regShift ? (r[(ins >> 8) & 0xFu] & 0xFFu) : ((ins >> 7) & 0x1Fu);

            if (!regShift && amt == 0) {
                if (shiftType == 0) { op2 = val; }
                else if (shiftType == 1) { carryOut = (val >> 31) & 1u; op2 = 0; }
                else if (shiftType == 2) { carryOut = (val >> 31) & 1u; op2 = carryOut ? 0xFFFFFFFFu : 0u; }
                else { // RRX
                    uint32_t oldC = carryOut;
                    carryOut = val & 1u;
                    op2 = (oldC << 31) | (val >> 1);
                }
            } else if (amt == 0) {
                op2 = val;
            } else {
                if (shiftType == 0) { // LSL
                    if (amt < 32) { carryOut = (val >> (32 - amt)) & 1u; op2 = val << amt; }
                    else if (amt == 32) { carryOut = val & 1u; op2 = 0; }
                    else { carryOut = 0; op2 = 0; }
                } else if (shiftType == 1) { // LSR
                    if (amt < 32) { carryOut = (val >> (amt - 1)) & 1u; op2 = val >> amt; }
                    else if (amt == 32) { carryOut = (val >> 31) & 1u; op2 = 0; }
                    else { carryOut = 0; op2 = 0; }
                } else if (shiftType == 2) { // ASR
                    if (amt < 32) { carryOut = (val >> (amt - 1)) & 1u; op2 = uint32_t(int32_t(val) >> amt); }
                    else { carryOut = (val >> 31) & 1u; op2 = carryOut ? 0xFFFFFFFFu : 0u; }
                } else { // ROR
                    uint32_t s = amt & 31u;
                    op2 = ror32(val, s);
                    carryOut = (op2 >> 31) & 1u;
                }
            }
        }

        uint32_t op1 = (rn == 15) ? (pcPlus8 + ((!I && (ins & 0x10u)) ? 4 : 0)) : r[rn];
        uint32_t cIn = (cpsr & CPSR_C) ? 1u : 0u;
        uint32_t res = 0;
        bool writeRd = true;
        bool isArith = false;
        bool vFlag = (cpsr & CPSR_V) != 0;

        auto doAdd = [&](uint32_t a, uint32_t b, uint32_t c) -> uint32_t {
            uint64_t sum = uint64_t(a) + uint64_t(b) + uint64_t(c);
            carryOut = (sum >> 32) & 1u;
            uint32_t r32 = uint32_t(sum);
            vFlag = ((~(a ^ b)) & (a ^ r32) & 0x80000000u) != 0;
            isArith = true;
            return r32;
        };
        auto doSub = [&](uint32_t a, uint32_t b, uint32_t borrow) -> uint32_t {
            return doAdd(a, ~b, 1u - borrow);
        };

        switch (opcode) {
        case 0x0: res = op1 & op2; break;                          // AND
        case 0x1: res = op1 ^ op2; break;                          // EOR
        case 0x2: res = doSub(op1, op2, 0); break;                 // SUB
        case 0x3: res = doSub(op2, op1, 0); break;                 // RSB
        case 0x4: res = doAdd(op1, op2, 0); break;                 // ADD
        case 0x5: res = doAdd(op1, op2, cIn); break;               // ADC
        case 0x6: res = doSub(op1, op2, 1u - cIn); break;          // SBC
        case 0x7: res = doSub(op2, op1, 1u - cIn); break;          // RSC
        case 0x8: res = op1 & op2; writeRd = false; break;         // TST
        case 0x9: res = op1 ^ op2; writeRd = false; break;         // TEQ
        case 0xA: res = doSub(op1, op2, 0); writeRd = false; break;// CMP
        case 0xB: res = doAdd(op1, op2, 0); writeRd = false; break;// CMN
        case 0xC: res = op1 | op2; break;                          // ORR
        case 0xD: res = op2; break;                                // MOV
        case 0xE: res = op1 & ~op2; break;                         // BIC
        case 0xF: res = ~op2; break;                               // MVN
        }

        if (writeRd) {
            if (rd == 15) {
                if (S) {
                    uint32_t spsr = GetSPSR();
                    SetMode(spsr & CPSR_MODE_MASK);
                    cpsr = (spsr & ~CPSR_MODE_MASK) | (cpsr & CPSR_MODE_MASK);
                }
                r[15] = (cpsr & CPSR_T) ? (res & ~1u) : (res & ~3u);
                return;
            }
            r[rd] = res;
        }
        if (S) {
            uint32_t flags = (res & CPSR_N) | (res == 0 ? CPSR_Z : 0) | (carryOut ? CPSR_C : 0);
            if (isArith) {
                flags |= (vFlag ? CPSR_V : 0);
                cpsr = (cpsr & ~(CPSR_N | CPSR_Z | CPSR_C | CPSR_V)) | flags;
            } else {
                cpsr = (cpsr & ~(CPSR_N | CPSR_Z | CPSR_C)) | flags;
            }
        }
        return;
    }

    // 10. Single Data Transfer (LDR / STR / LDRB / STRB)
    // Note: bits[27:25] == 011 && bit[4] == 1 is architecturally UNDEFINED (used by IOSU for syscalls 0xE7F0xxF0!)
    if ((ins & 0x0E000010u) == 0x06000010u) {
        Undefined(ins);
        return;
    }
    if ((ins & 0x0C000000u) == 0x04000000u) {
        bool I = (ins & (1u << 25)) != 0;
        bool P = (ins & (1u << 24)) != 0;
        bool U = (ins & (1u << 23)) != 0;
        bool B = (ins & (1u << 22)) != 0;
        bool W = (ins & (1u << 21)) != 0;
        bool L = (ins & (1u << 20)) != 0;
        uint32_t rn = (ins >> 16) & 0xFu;
        uint32_t rd = (ins >> 12) & 0xFu;

        uint32_t off = 0;
        if (!I) {
            off = ins & 0xFFFu;
        } else {
            uint32_t rm = readReg(ins & 0xFu);
            uint32_t st = (ins >> 5) & 3u;
            uint32_t amt = (ins >> 7) & 0x1Fu;
            if (amt == 0) {
                if (st == 0) off = rm;
                else if (st == 1) off = 0;
                else if (st == 2) off = (rm & 0x80000000u) ? 0xFFFFFFFFu : 0u;
                else off = (((cpsr & CPSR_C) ? 1u : 0u) << 31) | (rm >> 1);
            } else {
                if (st == 0) off = rm << amt;
                else if (st == 1) off = rm >> amt;
                else if (st == 2) off = uint32_t(int32_t(rm) >> amt);
                else off = ror32(rm, amt);
            }
        }

        uint32_t base = readReg(rn);
        uint32_t addr = P ? (U ? base + off : base - off) : base;

        if (L) {
            uint32_t val = B ? uint32_t(MemRead8(addr)) : MemRead32(addr);
            if (!P || W) r[rn] = U ? base + off : base - off;
            if (rd == 15) {
                if (val & 1u) { cpsr |= CPSR_T; r[15] = val & ~1u; }
                else { cpsr &= ~CPSR_T; r[15] = val & ~3u; }
            } else {
                r[rd] = val;
            }
        } else {
            uint32_t val = (rd == 15) ? (pcPlus8 + 4) : r[rd];
            if (B) MemWrite8(addr, uint8_t(val));
            else MemWrite32(addr, val);
            if (!P || W) r[rn] = U ? base + off : base - off;
        }
        return;
    }

    // 11. Block Data Transfer (LDM / STM)
    if ((ins & 0x0E000000u) == 0x08000000u) {
        bool P = (ins & (1u << 24)) != 0;
        bool U = (ins & (1u << 23)) != 0;
        bool S = (ins & (1u << 22)) != 0;
        bool W = (ins & (1u << 21)) != 0;
        bool L = (ins & (1u << 20)) != 0;
        uint32_t rn = (ins >> 16) & 0xFu;
        uint32_t regList = ins & 0xFFFFu;
        uint32_t count = (uint32_t)__builtin_popcount(regList);

        uint32_t base = readReg(rn);
        uint32_t startAddr = U ? (P ? base + 4 : base) : (P ? base - count * 4 : base - count * 4 + 4);
        uint32_t newBase = U ? (base + count * 4) : (base - count * 4);
        bool userBank = S && (!L || !(regList & (1u << 15)));

        bool doWriteback = W && !(L && (regList & (1u << rn)));
        bool pcLoadedWithS = false;
        uint32_t loadedPc = 0;

        uint32_t addr = startAddr;
        bool first = true;
        for (int i = 0; i < 16; i++) {
            if (!(regList & (1u << i))) continue;
            if (L) {
                uint32_t v = MemRead32(addr);
                if (__builtin_expect(dataAbortPending_, 0)) return;     // the base register keeps its value
                if (userBank) WriteUserReg(i, v);
                else if (i == 15) {
                    if (S) {
                        pcLoadedWithS = true;
                        loadedPc = v;
                    } else {
                        if (v & 1u) { cpsr |= CPSR_T; r[15] = v & ~1u; }
                        else { cpsr &= ~CPSR_T; r[15] = v & ~3u; }
                    }
                } else {
                    r[i] = v;
                }
            } else {
                uint32_t v = userBank ? ReadUserReg(i) : ((i == 15) ? (pcPlus8 + 4) : r[i]);
                if (uint32_t(i) == rn && !first && W) v = newBase;      // the base, when not the first stored, is stored updated
                MemWrite32(addr, v);
            }
            first = false;
            addr += 4;
        }
        // Writeback MUST happen in the current mode BEFORE S-bit mode switch!
        if (doWriteback && !dataAbortPending_)
            r[rn] = newBase;
        if (pcLoadedWithS) {
            uint32_t spsr = GetSPSR();
            SetMode(spsr & CPSR_MODE_MASK);
            cpsr = (spsr & ~CPSR_MODE_MASK) | (cpsr & CPSR_MODE_MASK);
            r[15] = (cpsr & CPSR_T) ? (loadedPc & ~1u) : (loadedPc & ~3u);
        }
        return;
    }

    std::fprintf(stderr, "[ARM926%s] undefined instruction %08x at %08x\n", name_, ins, r[15] - 4);
    Undefined(ins);
}

} // namespace cpu
