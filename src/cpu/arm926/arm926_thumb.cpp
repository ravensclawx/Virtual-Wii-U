#include "cpu/arm926/arm926.h"
#include <cstdio>

namespace cpu {

static inline uint32_t ror32t(uint32_t v, uint32_t s) {
    s &= 31u;
    return s ? ((v >> s) | (v << (32u - s))) : v;
}

static inline int32_t sextT(uint32_t v, int bits) {
    uint32_t m = 1u << (bits - 1);
    return int32_t((v ^ m) - m);
}

void Arm926::ExecThumb(uint16_t ins) {
    uint32_t pcPlus4 = r[15] + 2; // r[15] is already pc+2

    auto setNZ = [&](uint32_t res) {
        cpsr = (cpsr & ~(CPSR_N | CPSR_Z)) | (res & CPSR_N) | (res == 0 ? CPSR_Z : 0);
    };
    auto addFlags = [&](uint32_t a, uint32_t b, uint32_t c) -> uint32_t {
        uint64_t sum = uint64_t(a) + uint64_t(b) + uint64_t(c);
        uint32_t res = uint32_t(sum);
        bool C = (sum >> 32) != 0;
        bool V = ((~(a ^ b)) & (a ^ res) & 0x80000000u) != 0;
        cpsr = (cpsr & ~(CPSR_N | CPSR_Z | CPSR_C | CPSR_V)) | (res & CPSR_N) | (res == 0 ? CPSR_Z : 0) | (C ? CPSR_C : 0) | (V ? CPSR_V : 0);
        return res;
    };
    auto subFlags = [&](uint32_t a, uint32_t b, uint32_t borrow) -> uint32_t {
        return addFlags(a, ~b, 1u - borrow);
    };

    uint32_t top5 = ins >> 11;

    // 1. Move shifted register (LSL / LSR / ASR)
    if (top5 <= 2) {
        uint32_t imm = (ins >> 6) & 0x1Fu;
        uint32_t rs = (ins >> 3) & 7u;
        uint32_t rd = ins & 7u;
        uint32_t val = r[rs];
        uint32_t res = val;
        bool C = (cpsr & CPSR_C) != 0;
        if (top5 == 0) { // LSL
            if (imm != 0) { C = ((val >> (32 - imm)) & 1u) != 0; res = val << imm; }
        } else if (top5 == 1) { // LSR
            if (imm == 0) { C = (val >> 31) != 0; res = 0; }
            else { C = ((val >> (imm - 1)) & 1u) != 0; res = val >> imm; }
        } else { // ASR
            if (imm == 0) { C = (val >> 31) != 0; res = C ? 0xFFFFFFFFu : 0u; }
            else { C = ((val >> (imm - 1)) & 1u) != 0; res = uint32_t(int32_t(val) >> imm); }
        }
        r[rd] = res;
        cpsr = (cpsr & ~(CPSR_N | CPSR_Z | CPSR_C)) | (res & CPSR_N) | (res == 0 ? CPSR_Z : 0) | (C ? CPSR_C : 0);
        return;
    }

    // 2. Add/Subtract (reg or 3-bit imm)
    if (top5 == 3) {
        bool isImm = (ins & (1u << 10)) != 0;
        bool isSub = (ins & (1u << 9)) != 0;
        uint32_t rnOrImm = (ins >> 6) & 7u;
        uint32_t rs = (ins >> 3) & 7u;
        uint32_t rd = ins & 7u;
        uint32_t op2 = isImm ? rnOrImm : r[rnOrImm];
        r[rd] = isSub ? subFlags(r[rs], op2, 0) : addFlags(r[rs], op2, 0);
        return;
    }

    // 3. Mov/Cmp/Add/Sub 8-bit imm
    if (top5 >= 4 && top5 <= 7) {
        uint32_t rd = (ins >> 8) & 7u;
        uint32_t imm = ins & 0xFFu;
        if (top5 == 4) { r[rd] = imm; setNZ(imm); }
        else if (top5 == 5) { subFlags(r[rd], imm, 0); }
        else if (top5 == 6) { r[rd] = addFlags(r[rd], imm, 0); }
        else { r[rd] = subFlags(r[rd], imm, 0); }
        return;
    }

    // 4. ALU operations (010000)
    if ((ins & 0xFC00u) == 0x4000u) {
        uint32_t op = (ins >> 6) & 0xFu;
        uint32_t rs = (ins >> 3) & 7u;
        uint32_t rd = ins & 7u;
        uint32_t a = r[rd], b = r[rs];
        uint32_t cIn = (cpsr & CPSR_C) ? 1u : 0u;
        switch (op) {
        case 0x0: r[rd] = a & b; setNZ(r[rd]); break;
        case 0x1: r[rd] = a ^ b; setNZ(r[rd]); break;
        case 0x2: { // LSL
            uint32_t s = b & 0xFFu;
            bool C = cIn != 0;
            if (s > 0 && s < 32) { C = ((a >> (32 - s)) & 1u) != 0; a <<= s; }
            else if (s == 32) { C = (a & 1u) != 0; a = 0; }
            else if (s > 32) { C = false; a = 0; }
            r[rd] = a; cpsr = (cpsr & ~(CPSR_N | CPSR_Z | CPSR_C)) | (a & CPSR_N) | (a == 0 ? CPSR_Z : 0) | (C ? CPSR_C : 0);
            break;
        }
        case 0x3: { // LSR
            uint32_t s = b & 0xFFu;
            bool C = cIn != 0;
            if (s > 0 && s < 32) { C = ((a >> (s - 1)) & 1u) != 0; a >>= s; }
            else if (s == 32) { C = (a >> 31) != 0; a = 0; }
            else if (s > 32) { C = false; a = 0; }
            r[rd] = a; cpsr = (cpsr & ~(CPSR_N | CPSR_Z | CPSR_C)) | (a & CPSR_N) | (a == 0 ? CPSR_Z : 0) | (C ? CPSR_C : 0);
            break;
        }
        case 0x4: { // ASR
            uint32_t s = b & 0xFFu;
            bool C = cIn != 0;
            if (s > 0 && s < 32) { C = ((a >> (s - 1)) & 1u) != 0; a = uint32_t(int32_t(a) >> s); }
            else if (s >= 32) { C = (a >> 31) != 0; a = C ? 0xFFFFFFFFu : 0u; }
            r[rd] = a; cpsr = (cpsr & ~(CPSR_N | CPSR_Z | CPSR_C)) | (a & CPSR_N) | (a == 0 ? CPSR_Z : 0) | (C ? CPSR_C : 0);
            break;
        }
        case 0x5: r[rd] = addFlags(a, b, cIn); break;
        case 0x6: r[rd] = subFlags(a, b, 1u - cIn); break;
        case 0x7: { // ROR
            uint32_t s = b & 0xFFu;
            bool C = cIn != 0;
            if (s != 0) { a = ror32t(a, s); C = (a >> 31) != 0; }
            r[rd] = a; cpsr = (cpsr & ~(CPSR_N | CPSR_Z | CPSR_C)) | (a & CPSR_N) | (a == 0 ? CPSR_Z : 0) | (C ? CPSR_C : 0);
            break;
        }
        case 0x8: setNZ(a & b); break;
        case 0x9: r[rd] = subFlags(0, b, 0); break;
        case 0xA: subFlags(a, b, 0); break;
        case 0xB: addFlags(a, b, 0); break;
        case 0xC: r[rd] = a | b; setNZ(r[rd]); break;
        case 0xD: r[rd] = a * b; setNZ(r[rd]); break;
        case 0xE: r[rd] = a & ~b; setNZ(r[rd]); break;
        case 0xF: r[rd] = ~b; setNZ(r[rd]); break;
        }
        return;
    }

    // 5. Hi register ops / BX / BLX (010001)
    if ((ins & 0xFC00u) == 0x4400u) {
        uint32_t op = (ins >> 8) & 3u;
        uint32_t rd = ((ins >> 4) & 8u) | (ins & 7u);
        uint32_t rs = (ins >> 3) & 0xFu;
        uint32_t sVal = (rs == 15) ? pcPlus4 : r[rs];
        uint32_t dVal = (rd == 15) ? pcPlus4 : r[rd];
        if (op == 0) { // ADD
            uint32_t res = dVal + sVal;
            if (rd == 15) r[15] = res & ~1u; else r[rd] = res;
        } else if (op == 1) { // CMP
            subFlags(dVal, sVal, 0);
        } else if (op == 2) { // MOV
            if (rd == 15) r[15] = sVal & ~1u; else r[rd] = sVal;
        } else { // BX / BLX
            if (ins & (1u << 7)) r[14] = r[15] | 1u;
            if (sVal & 1u) { cpsr |= CPSR_T; r[15] = sVal & ~1u; }
            else { cpsr &= ~CPSR_T; r[15] = sVal & ~3u; }
        }
        return;
    }

    // 6. PC-relative load (01001)
    if (top5 == 9) {
        uint32_t rd = (ins >> 8) & 7u;
        uint32_t addr = (pcPlus4 & ~3u) + ((ins & 0xFFu) << 2);
        r[rd] = MemRead32(addr);
        return;
    }

    // 7. Load/store with register offset (0101)
    if ((ins & 0xF000u) == 0x5000u) {
        uint32_t op = (ins >> 9) & 7u;
        uint32_t ro = (ins >> 6) & 7u;
        uint32_t rb = (ins >> 3) & 7u;
        uint32_t rd = ins & 7u;
        uint32_t addr = r[rb] + r[ro];
        switch (op) {
        case 0: MemWrite32(addr, r[rd]); break;
        case 1: MemWrite16(addr, uint16_t(r[rd])); break;
        case 2: MemWrite8(addr, uint8_t(r[rd])); break;
        case 3: r[rd] = uint32_t(int32_t(int8_t(MemRead8(addr)))); break;
        case 4: r[rd] = MemRead32(addr); break;
        case 5: r[rd] = MemRead16(addr); break;
        case 6: r[rd] = MemRead8(addr); break;
        case 7: r[rd] = uint32_t(int32_t(int16_t(MemRead16(addr)))); break;
        }
        return;
    }

    // 8. Load/store with immediate offset (011 / 1000)
    if (top5 >= 12 && top5 <= 15) {
        uint32_t imm = (ins >> 6) & 0x1Fu;
        uint32_t rb = (ins >> 3) & 7u;
        uint32_t rd = ins & 7u;
        if (top5 == 12) MemWrite32(r[rb] + (imm << 2), r[rd]);
        else if (top5 == 13) r[rd] = MemRead32(r[rb] + (imm << 2));
        else if (top5 == 14) MemWrite8(r[rb] + imm, uint8_t(r[rd]));
        else r[rd] = MemRead8(r[rb] + imm);
        return;
    }
    if (top5 == 16 || top5 == 17) {
        uint32_t imm = ((ins >> 6) & 0x1Fu) << 1;
        uint32_t rb = (ins >> 3) & 7u;
        uint32_t rd = ins & 7u;
        if (top5 == 16) MemWrite16(r[rb] + imm, uint16_t(r[rd]));
        else r[rd] = MemRead16(r[rb] + imm);
        return;
    }

    // 9. SP-relative load/store (1001)
    if (top5 == 18 || top5 == 19) {
        uint32_t rd = (ins >> 8) & 7u;
        uint32_t addr = r[13] + ((ins & 0xFFu) << 2);
        if (top5 == 18) MemWrite32(addr, r[rd]);
        else r[rd] = MemRead32(addr);
        return;
    }

    // 10. Load address (ADD Rd, PC/SP, #imm) (1010)
    if (top5 == 20 || top5 == 21) {
        uint32_t rd = (ins >> 8) & 7u;
        uint32_t imm = (ins & 0xFFu) << 2;
        r[rd] = (top5 == 20 ? (pcPlus4 & ~3u) : r[13]) + imm;
        return;
    }

    // 11. Misc (ADD/SUB SP, PUSH/POP) (1011)
    if ((ins & 0xF000u) == 0xB000u) {
        if ((ins & 0xFF00u) == 0xB000u) {
            uint32_t imm = (ins & 0x7Fu) << 2;
            if (ins & 0x80u) r[13] -= imm; else r[13] += imm;
            return;
        }
        if ((ins & 0xFE00u) == 0xB400u) { // PUSH
            uint32_t list = ins & 0xFFu;
            bool pushLR = (ins & 0x100u) != 0;
            uint32_t cnt = (uint32_t)__builtin_popcount(list) + (pushLR ? 1 : 0);
            r[13] -= cnt * 4;
            uint32_t addr = r[13];
            for (int i = 0; i < 8; i++) if (list & (1u << i)) { MemWrite32(addr, r[i]); addr += 4; }
            if (pushLR) MemWrite32(addr, r[14]);
            return;
        }
        if ((ins & 0xFE00u) == 0xBC00u) { // POP
            uint32_t list = ins & 0xFFu;
            bool popPC = (ins & 0x100u) != 0;
            uint32_t addr = r[13];
            for (int i = 0; i < 8; i++) if (list & (1u << i)) { r[i] = MemRead32(addr); addr += 4; }
            if (popPC) {
                uint32_t v = MemRead32(addr); addr += 4;
                if (v & 1u) { cpsr |= CPSR_T; r[15] = v & ~1u; }
                else { cpsr &= ~CPSR_T; r[15] = v & ~3u; }
            }
            r[13] = addr;
            return;
        }
    }

    // 12. Multiple load/store (STMIA / LDMIA) (1100)
    if (top5 == 24 || top5 == 25) {
        uint32_t rb = (ins >> 8) & 7u;
        uint32_t list = ins & 0xFFu;
        uint32_t addr = r[rb];
        const uint32_t end = addr + 4u * uint32_t(__builtin_popcount(list));
        bool first = true;
        for (int i = 0; i < 8; i++) {
            if (!(list & (1u << i))) continue;
            // The base, when stored but not first in the list, is stored updated.
            if (top5 == 24) MemWrite32(addr, (uint32_t(i) == rb && !first) ? end : r[i]);
            else r[i] = MemRead32(addr);
            first = false;
            addr += 4;
        }
        if (!(top5 == 25 && (list & (1u << rb)))) r[rb] = addr;
        return;
    }

    // 13. Conditional branch / SWI (1101)
    if ((ins & 0xF000u) == 0xD000u) {
        uint32_t cond = (ins >> 8) & 0xFu;
        if (cond == 0xF) {
            uint8_t imm = ins & 0xFFu;
            if (imm == 0xAB) {
                // ARM Angel Semihosting — IOS-KERNEL uses SYS_WRITE0 (r0=4) / SYS_WRITEC (r0=3) for syslog!
                if (r[0] == 4) {
                    uint32_t ptr = r[1];
                    for (int k = 0; k < 512; k++) {
                        uint8_t ch = MemRead8(ptr + k);
                        if (ch == 0) break;
                        std::putchar(ch);
                    }
                    std::fflush(stdout);
                } else if (r[0] == 3) {
                    uint8_t ch = MemRead8(r[1]);
                    std::putchar(ch);
                    std::fflush(stdout);
                }
            }
            RaiseException(0x08, MODE_SVC, r[15]);
            return;
        }
        if (CheckCond(cond)) {
            int32_t off = sextT(ins & 0xFFu, 8) << 1;
            r[15] = pcPlus4 + off;
        }
        return;
    }

    // 14. Unconditional branch (11100)
    if (top5 == 28) {
        int32_t off = sextT(ins & 0x7FFu, 11) << 1;
        r[15] = pcPlus4 + off;
        return;
    }

    // 15. Long branch with link (BL / BLX) (11110 / 11111 / 11101)
    if (top5 == 30) {
        int32_t off = sextT(ins & 0x7FFu, 11) << 12;
        r[14] = pcPlus4 + off;
        return;
    }
    if (top5 == 31) {
        uint32_t next = r[15] | 1u;
        r[15] = r[14] + ((ins & 0x7FFu) << 1);
        r[14] = next;
        return;
    }
    if (top5 == 29) {
        uint32_t next = r[15] | 1u;
        r[15] = (r[14] + ((ins & 0x7FFu) << 1)) & ~3u;
        r[14] = next;
        cpsr &= ~CPSR_T;
        return;
    }

    std::fprintf(stderr, "[Arm926] Unimplemented Thumb ins=0x%04x @ PC=0x%08x\n", ins, r[15] - 2);
    RaiseException(0x04, MODE_UND, r[15]);
}

} // namespace cpu
