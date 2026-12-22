#include "cpu/arm926/arm926.h"
#include <cstdio>


namespace cpu {

// ARM926EJ-S CP15 implementation
uint32_t Arm926::ReadCP15(uint32_t crn, uint32_t crm, uint32_t op1, uint32_t op2) {
    switch (crn) {
    case 0:
        if (op2 == 0) return 0x41069265; // ARM926EJ-S r0p5 Main ID
        if (op2 == 1) return cacheType_;
        if (op2 == 2) return 0x00000000; // TCM Status
        return 0;
    case 1:
        return cp15Sctlr_;
    case 2:
        return cp15Ttb_;
    case 3:
        return cp15Dacr_;
    case 5:
        return (op2 == 1) ? cp15Ifsr_ : cp15Dfsr_;
    case 6:
        return cp15Far_;
    case 7:
        // ARM926EJ-S Test and Clean / Test, Clean and Invalidate D-Cache: Z=1 means clean
        if ((crm == 10 || crm == 14) && op2 == 3) return 0x40000000u;
        return 0;
    case 13:
        return (op2 == 1) ? cp15ContextId_ : cp15FcssePid_;
    default:
        std::printf("[CP15 RD] c%u, c%u, op1=%u, op2=%u -> 0\n", crn, crm, op1, op2);
        return 0;
    }
}

void Arm926::WriteCP15(uint32_t crn, uint32_t crm, uint32_t op1, uint32_t op2, uint32_t val) {
    switch (crn) {
    case 1: {
        bool wasMmu = (cp15Sctlr_ & 1) != 0;
        bool wasI = (cp15Sctlr_ & 0x1000u) != 0;
        cp15Sctlr_ = val;
        bool nowMmu = (cp15Sctlr_ & 1) != 0;
        bool nowI = (cp15Sctlr_ & 0x1000u) != 0;
        if (wasMmu != nowMmu) {
            InvalidateTLB();
            std::printf("[ARM926%s] MMU %s (SCTLR=0x%08x, TTB=0x%08x, DACR=0x%08x, PC=0x%08x)\n", name_,
                        nowMmu ? "ENABLED" : "DISABLED", cp15Sctlr_, cp15Ttb_, cp15Dacr_, r[15]);
            if (nowMmu) bus_.InstructionCacheInvalidated();
        } else if (wasI != nowI) {
            InvalidateTLB();
        }
        return;
    }
    case 2:
        cp15Ttb_ = val & 0xFFFFC000u;
        InvalidateTLB();
        std::printf("[ARM926%s] TTB <- 0x%08x (PC=0x%08x)\n", name_, cp15Ttb_, r[15]);
        return;
    case 3:
        if (checkAccess_ && cp15Dacr_ != val) InvalidateTLB();
        cp15Dacr_ = val;
        return;
    case 5:
        if (op2 == 1) cp15Ifsr_ = val; else cp15Dfsr_ = val;
        return;
    case 6:
        cp15Far_ = val;
        return;
    case 7:
        // Cache operations (invalidate / clean / drain write buffer / wait for interrupt)
        if ((crm == 0 && op2 == 4) || (crm == 8 && op2 == 2)) {      // wait for interrupt, in both encodings
            if (!bus_.WaitForInterrupt()) waiting = true;
        }
        if (crm == 5 || crm == 7) bus_.InstructionCacheInvalidated();   // the instruction cache, whole or by line
        return;
    case 8:
        // TLB invalidate
        InvalidateTLB();
        return;
    case 13:
        if (op2 == 1) cp15ContextId_ = val;
        else { cp15FcssePid_ = val & 0xFE000000u; InvalidateTLB(); }
        return;
    default:
        std::printf("[CP15 WR] c%u, c%u, op1=%u, op2=%u <- 0x%08x\n", crn, crm, op1, op2, val);
        return;
    }
}

// ARMv5 (ARM926EJ-S) 2-level MMU page table walker
bool Arm926::TranslateAddress(uint32_t vaddr, bool isWrite, bool isInstr, uint32_t& outPaddr) {
    if ((cp15Sctlr_ & 1u) == 0) {
        // MMU disabled: flat physical addressing
        outPaddr = vaddr;
        auto& e = tlb_[(vaddr >> 12) & TLB_MASK];
        NoteTlbFill((vaddr >> 12) & TLB_MASK, e);
        e.vpage = vaddr >> 12;
        e.ppage = vaddr & 0xFFFFF000u;
        e.hostPtr = bus_.GetPhysPtr(e.ppage, 4096);
        e.jitTag = e.hostPtr ? e.ppage : kNoJitTag;
        e.codeTag = kNoJitTag;
        e.jitAddend = e.hostPtr ? intptr_t(e.hostPtr) - intptr_t(e.ppage) : 0;
        return true;
    }

    // The fast context switch extension: addresses in the lowest 32 MiB are moved to the process's own 32 MiB.
    const uint32_t orig = vaddr;
    if (vaddr < 0x02000000u) vaddr |= cp15FcssePid_;

    // L1 descriptor: 4096 entries of 4 bytes at TTB + (vaddr[31:20] << 2)
    uint32_t l1Addr = cp15Ttb_ | ((vaddr >> 20) << 2);
    uint32_t l1Desc = bus_.Read32(l1Addr);
    uint32_t l1Type = l1Desc & 3u;
    const uint32_t domain = (l1Desc >> 5) & 15u;
    auto fault = [&](uint32_t status) {
        cp15Far_ = vaddr;
        if (isInstr) cp15Ifsr_ = status | (domain << 4); else cp15Dfsr_ = status | (domain << 4);
        return false;
    };

    if (l1Type == 0) return fault(0x5);                   // section translation fault
    if (checkAccess_) {
        // Domain access: 0 none and 2 reserved fault; 1 client and 3 manager pass (the pages' own permission
        // bits are not checked).
        const uint32_t access = (cp15Dacr_ >> (domain * 2)) & 3u;
        if (access == 0 || access == 2) {
            if (l1Type == 2) return fault(0x9);
            // A page's domain fault comes after its translation fault.
            const uint32_t l2 = (l1Type == 1) ? bus_.Read32((l1Desc & 0xFFFFFC00u) | (((vaddr >> 12) & 0xFFu) << 2))
                                              : bus_.Read32((l1Desc & 0xFFFFF000u) | (((vaddr >> 10) & 0x3FFu) << 2));
            return fault((l2 & 3u) == 0 ? 0x7 : 0xB);
        }
    }

    auto cachePage = [&](uint32_t pa) {
        uint32_t vpage = orig >> 12;
        uint32_t ppage = pa & 0xFFFFF000u;
        auto& e = tlb_[vpage & TLB_MASK];
        NoteTlbFill(vpage & TLB_MASK, e);
        e.vpage = vpage;
        e.ppage = ppage;
        e.hostPtr = bus_.GetPhysPtr(ppage, 4096);
        e.jitTag = e.hostPtr ? (vpage << 12) : kNoJitTag;
        e.codeTag = kNoJitTag;
        e.jitAddend = e.hostPtr ? intptr_t(e.hostPtr) - intptr_t(uint64_t(vpage) << 12) : 0;
    };

    if (l1Type == 2) {
        // 1 MB Section
        outPaddr = (l1Desc & 0xFFF00000u) | (vaddr & 0x000FFFFFu);
        cachePage(outPaddr);
        return true;
    }

    if (l1Type == 1) {
        // Coarse page table (256 entries, 1 KB)
        uint32_t l2Base = l1Desc & 0xFFFFFC00u;
        uint32_t l2Idx  = (vaddr >> 12) & 0xFFu;
        uint32_t l2Desc = bus_.Read32(l2Base | (l2Idx << 2));
        uint32_t l2Type = l2Desc & 3u;
        if (l2Type == 1) {
            // 64 KB Large page
            outPaddr = (l2Desc & 0xFFFF0000u) | (vaddr & 0x0000FFFFu);
            cachePage(outPaddr);
            return true;
        }
        if (l2Type == 2) {
            // 4 KB Small page
            outPaddr = (l2Desc & 0xFFFFF000u) | (vaddr & 0x00000FFFu);
            cachePage(outPaddr);
            return true;
        }
        return fault(0x7);
    }

    if (l1Type == 3) {
        // Fine page table (1024 entries, 4 KB)
        uint32_t l2Base = l1Desc & 0xFFFFF000u;
        uint32_t l2Idx  = (vaddr >> 10) & 0x3FFu;
        uint32_t l2Desc = bus_.Read32(l2Base | (l2Idx << 2));
        uint32_t l2Type = l2Desc & 3u;
        if (l2Type == 1) {
            outPaddr = (l2Desc & 0xFFFF0000u) | (vaddr & 0x0000FFFFu);
            return true;
        }
        if (l2Type == 2) {
            outPaddr = (l2Desc & 0xFFFFF000u) | (vaddr & 0x00000FFFu);
            return true;
        }
        if (l2Type == 3) {
            // 1 KB Tiny page
            outPaddr = (l2Desc & 0xFFFFFC00u) | (vaddr & 0x000003FFu);
            return true;
        }
        return fault(0x7);
    }

    return false;
}

} // namespace cpu
