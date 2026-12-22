#include "cpu/powerpc/jit/state.h"

namespace espresso {
namespace jit {
namespace detail {

// ---------------------------------------------------------------------------------------------
// Runtime helpers called from generated code
// ---------------------------------------------------------------------------------------------

inline void FillTlb(EspressoCore* c, uint32_t ea, bool write) {
    if ((ea & ~0xFFFu) == c->noFillTag[write] || (write && (ea & ~0xFFFu) == c->wgTag)) return; // a device page
    uint32_t pa = 0;
    c->probeOnly = true;
    bool ok = c->Translate(ea, false, write, pa);
    c->probeOnly = false;
    if (!ok) return;
    uint8_t* hp = c->GetBus().GetPpcPhysPtr(pa & ~0xFFFu, 0x1000u);
    if (!hp) { c->noFillTag[write] = ea & ~0xFFFu; return; }
    TlbEntry& t = static_cast<TlbEntry*>(c->jitTlb)[(ea >> 12) & (kTlbSize - 1u)];
    uint64_t add = uint64_t(reinterpret_cast<uintptr_t>(hp)) - uint64_t(ea & ~0xFFFu);
    if (write) {
        // Keep Cafe-mode writes to pages holding translated code on the slow path so
        // NotifyCodeWrite can retire overwritten blocks (e.g. real-mode kernel patches
        // without icbi). Wii mode preserves hardware I-cache semantics for self-clearing loaders.
        if (!c->GetBus().CompatWindow()) {
            const uint32_t bit = uint32_t((reinterpret_cast<uintptr_t>(hp) >> 12) & (State::kCodePageBits - 1u));
            if ((S->codePageBits[bit >> 6].load(std::memory_order_acquire) & (1ull << (bit & 63u))) != 0) return;
        }
        t.wtag = ea >> 12; t.wadd = add;
    }
    else       { t.rtag = ea >> 12; t.radd = add; }
}

template <int N>
uint64_t SlowRead(EspressoCore* c, uint32_t ea, uint32_t pc) {
    c->jitFail = 0;
    c->pc = pc;
    c->npc = pc + 4u;
    uint64_t v = 0;
    bool ok;
    if (N == 1)      { uint8_t t = 0;  ok = c->Read8(ea, t);  v = t; }
    else if (N == 2) { uint16_t t = 0; ok = c->Read16(ea, t); v = t; }
    else if (N == 4) { uint32_t t = 0; ok = c->Read32(ea, t); v = t; }
    else             { ok = c->Read64(ea, v); }
    if (!ok) { c->pc = c->npc; c->jitFail = 1; return 0; }
    FillTlb(c, ea, false);
    return v;
}

template <int N>
uint64_t SlowWrite(EspressoCore* c, uint32_t ea, uint32_t pc, uint64_t val) {
    c->jitFail = 0;
    c->pc = pc;
    c->npc = pc + 4u;
    bool ok;
    if (N == 1)      ok = c->Write8(ea, uint8_t(val));
    else if (N == 2) ok = c->Write16(ea, uint16_t(val));
    else if (N == 4) ok = c->Write32(ea, uint32_t(val));
    else             ok = c->Write64(ea, val);
    if (!ok) { c->pc = c->npc; c->jitFail = 1; return 0; }
    FillTlb(c, ea, true);
    return 0;
}

// Interprets one instruction. Returns nonzero when generated code must return to the dispatcher.
uint32_t Fallback(EspressoCore* c, uint32_t insn, uint32_t pc) {
    if (__builtin_expect(S->stats, 0)) {
        uint32_t op = insn >> 26;
        uint32_t xo = (op == 31 || op == 19 || op == 63 || op == 59 || op == 4) ? ((insn >> 1) & 1023u) : 0u;
        S->fbHist[(op << 10) | xo]++;
        if (op == 31 && (xo == 339 || xo == 467)) {
            uint32_t spr = ((insn >> 16) & 31u) | (((insn >> 11) & 31u) << 5);
            S->fbHist[((xo == 339 ? 62u : 61u) << 10) | spr]++;
        }
    }
    c->pc = pc;
    uint32_t msr0 = c->msr, ep = c->mmuEpoch;
    const auto changes = S->icbiChanges;
    // lmw / stmw / lswi / stswi fall back here on a JIT data-TLB miss; remember the EA beforehand
    // (lmw/lswi can overwrite rA) so we populate the JIT TLB on success and hit inline next time.
    const uint32_t op = insn >> 26;
    uint32_t multiEa = 0;
    bool multiWrite = false, isMulti = false;
    if (op == 46u || op == 47u) {
        const uint32_t ra = (insn >> 16) & 31u;
        multiEa = (ra ? c->gpr[ra] : 0u) + uint32_t(int32_t(int16_t(insn & 0xFFFFu)));
        multiWrite = (op == 47u);
        isMulti = true;
    } else if (op == 31u) {
        const uint32_t xo = (insn >> 1) & 1023u;
        if (xo == 597u || xo == 725u) {
            const uint32_t ra = (insn >> 16) & 31u;
            multiEa = ra ? c->gpr[ra] : 0u;
            multiWrite = (xo == 725u);
            isMulti = true;
        }
    }
    c->ExecInsn(insn);
    if (isMulti && c->pc == pc + 4u && c->mmuEpoch == ep && c->msr == msr0) FillTlb(c, multiEa, multiWrite);
    // icbi can retire the very block containing the fallback.
    return uint32_t(changes != S->icbiChanges) | uint32_t(c->pc != pc + 4u) | uint32_t(c->msr != msr0) | uint32_t(c->mmuEpoch != ep) |
           uint32_t(S->flushPending) | uint32_t(c->halted);
}

// Same, for instructions that read or write guest time: brings TB/DEC up to date first.
uint32_t FallbackTimed(EspressoCore* c, uint32_t insn, uint32_t pc, int32_t remaining) {
    int32_t ran = c->jitMark - remaining;
    if (ran > 0) { c->AdvanceTime(uint32_t(ran)); c->steps += uint32_t(ran); }
    c->jitMark = remaining;
    return Fallback(c, insn, pc);
}

// sc / rfi / mtmsr: interprets the instruction, then re-selects the block key and data TLB for the
// new MSR so generated code can carry on through the dispatcher. Returns nonzero when control has
// to go back to the run loop (interrupt now deliverable, host hook, pending flush).
uint32_t FallbackMsr(EspressoCore* c, uint32_t insn, uint32_t pc) {
    c->pc = pc;
    c->ExecInsn(insn);
    if (S->flushPending || S->barrierWork.load(std::memory_order_relaxed) || c->halted) return 1;
    if ((c->msr & MSR_EE) != 0 && (c->decPending || c->iciPending || c->GetBus().HW().HasPpcPendingIRQ(c->CoreId()))) return 1;
    if (EspressoCore::IsHookPc(c->pc)) return 1;
    if (c->jitSeenEpoch != c->mmuEpoch || c->jitSeenMsr != c->msr || c->jitGen != S->gen) Refresh(*c);
    return (S->flushPending || S->barrierWork.load(std::memory_order_relaxed)) ? 1u : 0u;
}

uint64_t Lwarx(EspressoCore* c, uint32_t ea, uint32_t pc) {
    c->jitFail = 0;
    c->pc = pc;
    c->npc = pc + 4u;
    uint32_t pa = 0;
    if (!c->Translate(ea, false, false, pa)) { c->pc = c->npc; c->jitFail = 1; return 0; }
    return c->LoadReserve(pa);
}

// psq_l / psq_st for scaled integer types, TLB misses and anything else the inline path rejects.
uint64_t PsqSlow(EspressoCore* c, uint32_t ea, uint32_t pc, uint64_t insn) {
    c->jitFail = 0;
    c->pc = pc;
    c->npc = pc + 4u;
    const uint32_t op = uint32_t(insn) >> 26, fr = (uint32_t(insn) >> 21) & 31u, i = (uint32_t(insn) >> 12) & 7u;
    const bool one = ((uint32_t(insn) >> 15) & 1u) != 0, load = op < 58u;
    bool ok = load ? c->PsqLoad(ea, one, i, fr) : c->PsqStore(ea, one, i, fr);
    if (!ok) { c->pc = c->npc; c->jitFail = 1; return 0; }
    FillTlb(c, ea, !load);
    return 0;
}

// Returns 1 when the store was performed.
uint64_t Stwcx(EspressoCore* c, uint32_t ea, uint32_t pc, uint64_t val) {
    c->jitFail = 0;
    c->pc = pc;
    c->npc = pc + 4u;
    uint32_t pa = 0;
    if (!c->Translate(ea, false, true, pa)) { c->pc = c->npc; c->jitFail = 1; return 0; }
    return c->StoreConditional(pa, uint32_t(val)) ? 1u : 0u;
}

uint64_t Dcbz(EspressoCore* c, uint32_t ea, uint32_t pc) {
    c->jitFail = 0;
    c->pc = pc;
    c->npc = pc + 4u;
    for (uint32_t i = 0; i < 32; i += 4) {
        if (!c->Write32(ea + i, 0)) { c->pc = c->npc; c->jitFail = 1; return 0; }
    }
    FillTlb(c, ea, true);
    return 0;
}

// Offset (from gpr[0]) of SPRs that are plain storage. 0xFFFFFFFF when the SPR needs the interpreter.
uint32_t SprOffset(uint32_t spr, bool write) {
    switch (spr) {
    case 18: return GOFF(dsisr);
    case 19: return GOFF(dar);
    case 26: return GOFF(srr0);
    case 27: return GOFF(srr1);
    case 272: case 273: case 274: case 275: return GOFF(sprg) + (spr - 272u) * 4u;
    case 282: return GOFF(ear);
    case 896: case 897: case 898: case 899: case 900: case 901: case 902: case 903: return GOFF(gqr) + (spr - 896u) * 4u;
    case 906: case 922: return GOFF(dmaU);
    case 912: case 913: case 914: case 915: case 916: case 917: case 918: case 919: return GOFF(gqr) + (spr - 912u) * 4u;
    case 920: return GOFF(hid2);
    case 936: case 952: return GOFF(mmcr0);
    case 937: case 953: return GOFF(pmc) + 0u;
    case 938: case 954: return GOFF(pmc) + 4u;
    case 939: case 955: return GOFF(sia);
    case 940: case 956: return GOFF(mmcr1);
    case 941: case 957: return GOFF(pmc) + 8u;
    case 942: case 958: return GOFF(pmc) + 12u;
    case 943: return GOFF(hid5);
    case 944: return GOFF(pcsr);
    case 945: return GOFF(scr);
    case 946: return GOFF(car);
    case 948: return GOFF(wpsar);
    case 949: return GOFF(wpsdr);
    case 976: case 977: case 978: case 979: case 980: case 981: case 982: case 983:
    case 984: case 985: case 986: case 987: case 988: case 989: case 990: case 991:
        return GOFF(espressoSpr) + (spr - 976u) * 4u;
    case 1009: return GOFF(hid1);
    case 1010: return GOFF(iabr);
    case 1013: return GOFF(dabr);
    case 1019: return GOFF(ictc);
    default: break;
    }
    if (write) return 0xFFFFFFFFu;
    switch (spr) { // read-only inline: writes have side effects
    case 25: return GOFF(sdr1);
    case 287: return GOFF(pvr);
    case 907: case 923: return GOFF(dmaL);
    case 921: return GOFF(wpar);
    case 1007: case 1023: return GOFF(pir);
    case 1008: return GOFF(hid0);
    case 1011: return GOFF(hid4);
    case 1017: return GOFF(l2cr);
    case 1020: case 1021: case 1022: return GOFF(thrm) + (spr - 1020u) * 4u;
    default: break;
    }
    if (spr >= 528 && spr <= 535) { uint32_t i = (spr - 528u) >> 1; return ((spr & 1u) ? GOFF(ibatL) : GOFF(ibatU)) + i * 4u; }
    if (spr >= 536 && spr <= 543) { uint32_t i = (spr - 536u) >> 1; return ((spr & 1u) ? GOFF(dbatL) : GOFF(dbatU)) + i * 4u; }
    if (spr >= 560 && spr <= 567) { uint32_t i = 4u + ((spr - 560u) >> 1); return ((spr & 1u) ? GOFF(ibatL) : GOFF(ibatU)) + i * 4u; }
    if (spr >= 568 && spr <= 575) { uint32_t i = 4u + ((spr - 568u) >> 1); return ((spr & 1u) ? GOFF(dbatL) : GOFF(dbatU)) + i * 4u; }
    return 0xFFFFFFFFu;
}

// Called from generated code (compiler.cpp).
template uint64_t SlowRead<1>(EspressoCore*, uint32_t, uint32_t);
template uint64_t SlowRead<2>(EspressoCore*, uint32_t, uint32_t);
template uint64_t SlowRead<4>(EspressoCore*, uint32_t, uint32_t);
template uint64_t SlowRead<8>(EspressoCore*, uint32_t, uint32_t);
template uint64_t SlowWrite<1>(EspressoCore*, uint32_t, uint32_t, uint64_t);
template uint64_t SlowWrite<2>(EspressoCore*, uint32_t, uint32_t, uint64_t);
template uint64_t SlowWrite<4>(EspressoCore*, uint32_t, uint32_t, uint64_t);
template uint64_t SlowWrite<8>(EspressoCore*, uint32_t, uint32_t, uint64_t);

} // namespace detail
} // namespace jit
} // namespace espresso
