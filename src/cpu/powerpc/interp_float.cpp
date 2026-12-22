// Floating-point and paired-single opcodes of the interpreter.
#include "cpu/powerpc/cpu.h"
#include "cpu/powerpc/interp_bits.h"
#include <cmath>
#include <cstdio>
#include <cstring>

namespace espresso {

// The Espresso's multiply-adds round once (fused). Written out with std::fma: whether `a*c + b` is
// fused is the host compiler's choice (arm64 fuses it, x86-64-v2 has no instruction for it).
static inline double Fma(double a, double c, double b) { return std::fma(a, c, b); }
// -(a*c + b) as the hardware computes it: fused multiply-add, then a sign flip. The volatile keeps
// the compiler from merging the two into one negated multiply-add, which yields +0 instead of -0 when
// the sum cancels exactly.
__attribute__((noinline)) static double negFma(double a, double c, double b) {
    volatile double r = std::fma(a, c, b);
    return -r;
}
// fctiw / fctiwz: to a 32-bit integer rounded by `rn` (FPSCR[RN]: 0 nearest even, 1 toward zero,
// 2 toward +infinity, 3 toward -infinity), saturated; NaN gives 0x80000000. (PowerPC 750CL manual,
// fctiw.) The FPSCR exception bits it would set are not kept, as elsewhere (ARCHITECTURE.md, gaps).
static uint32_t ToInt32(double v, uint32_t rn) {
    if (std::isnan(v)) return 0x80000000u;
    double r = rn == 1u ? std::trunc(v) : rn == 2u ? std::ceil(v) : rn == 3u ? std::floor(v) : std::nearbyint(v);
    if (r >= 2147483647.0) return 0x7FFFFFFFu;
    if (r <= -2147483648.0) return 0x80000000u;
    return uint32_t(int32_t(r));
}
void EspressoCore::ExecOp59(uint32_t insn) {
    if (!(msr & MSR_FP)) { RaiseException(EXC_FPU); return; }
    uint32_t xo = (insn >> 1) & 31u;
    uint32_t fd = (insn >> 21) & 31u;
    uint32_t fa = (insn >> 16) & 31u;
    uint32_t fb = (insn >> 11) & 31u;
    uint32_t fc = (insn >> 6)  & 31u;
    double res = 0.0;
    switch (xo) {
    case 18: res = double(float(fpr[fa] / fpr[fb])); break; // fdivs
    case 20: res = double(float(fpr[fa] - fpr[fb])); break; // fsubs
    case 21: res = double(float(fpr[fa] + fpr[fb])); break; // fadds
    case 24: res = double(float(1.0 / fpr[fb])); break;     // fres
    case 25: res = double(float(fpr[fa] * fpr[fc])); break; // fmuls
    case 28: res = double(float(Fma(fpr[fa], fpr[fc], -fpr[fb]))); break; // fmsubs
    case 29: res = double(float(Fma(fpr[fa], fpr[fc], fpr[fb]))); break;  // fmadds
    case 30: res = double(float(negFma(fpr[fa], fpr[fc], -fpr[fb]))); break; // fnmsubs
    case 31: res = double(float(negFma(fpr[fa], fpr[fc], fpr[fb]))); break;  // fnmadds
    default:
        std::printf("[PPC%u] Unhandled op59 xo=%u at PC=0x%08x\n", coreId_, xo, pc);
        return;
    }
    fpr[fd] = res;
    ps1[fd] = res;
}

void EspressoCore::ExecOp63(uint32_t insn) {
    if (!(msr & MSR_FP)) { RaiseException(EXC_FPU); return; }
    uint32_t xo5 = (insn >> 1) & 31u;
    uint32_t xo10 = (insn >> 1) & 1023u;
    uint32_t fd = (insn >> 21) & 31u;
    uint32_t fa = (insn >> 16) & 31u;
    uint32_t fb = (insn >> 11) & 31u;
    uint32_t fc = (insn >> 6)  & 31u;

    switch (xo5) {
    case 18: fpr[fd] = fpr[fa] / fpr[fb]; return;
    case 20: fpr[fd] = fpr[fa] - fpr[fb]; return;
    case 21: fpr[fd] = fpr[fa] + fpr[fb]; return;
    case 23: fpr[fd] = (fpr[fa] >= 0.0) ? fpr[fc] : fpr[fb]; return; // fsel
    case 25: fpr[fd] = fpr[fa] * fpr[fc]; return;
    case 26: fpr[fd] = 1.0 / std::sqrt(fpr[fb]); return; // frsqrte
    case 28: fpr[fd] = Fma(fpr[fa], fpr[fc], -fpr[fb]); return;
    case 29: fpr[fd] = Fma(fpr[fa], fpr[fc], fpr[fb]); return;
    case 30: fpr[fd] = negFma(fpr[fa], fpr[fc], -fpr[fb]); return; // fused, then negated (keeps -0 like the hardware)
    case 31: fpr[fd] = negFma(fpr[fa], fpr[fc], fpr[fb]); return;
    default: break;
    }

    switch (xo10) {
    case 0: case 32: { // fcmpu / fcmpo
        uint32_t bf = (insn >> 23) & 7u;
        uint32_t c = (std::isnan(fpr[fa]) || std::isnan(fpr[fb])) ? 1u
                   : (fpr[fa] < fpr[fb]) ? 8u
                   : (fpr[fa] > fpr[fb]) ? 4u : 2u;
        uint32_t sh = (7u - bf) * 4u;
        cr = (cr & ~(0xFu << sh)) | (c << sh);
        break;
    }
    case 12: fpr[fd] = double(float(fpr[fb])); break; // frsp
    case 14: case 15: { // fctiw / fctiwz
        const uint32_t i = ToInt32(fpr[fb], xo10 == 15u ? 1u : (fpscr & 3u));
        fpr[fd] = u64ToF64(0xFFF8000000000000ull | i);
        break;
    }
    case 40:  fpr[fd] = -fpr[fb]; break;             // fneg
    case 72:  fpr[fd] = fpr[fb]; break;              // fmr
    case 136: fpr[fd] = -std::fabs(fpr[fb]); break;  // fnabs
    case 264: fpr[fd] = std::fabs(fpr[fb]); break;   // fabs
    case 583: fpr[fd] = u64ToF64(uint64_t(fpscr)); break; // mffs
    case 711: { // mtfsf
        uint32_t fm = (insn >> 17) & 0xFFu;
        uint32_t v = uint32_t(f64ToU64(fpr[fb]));
        uint32_t mask = 0;
        for (int i = 0; i < 8; i++)
            if (fm & (1u << i)) mask |= (0xFu << (i * 4));
        fpscr = (fpscr & ~mask) | (v & mask);
        break;
    }
    case 38: fpscr |= (1u << (31u - fd)); break;  // mtfsb1
    case 70: fpscr &= ~(1u << (31u - fd)); break; // mtfsb0
    case 134: { // mtfsfi
        uint32_t bf = (insn >> 23) & 7u;
        uint32_t imm = (insn >> 12) & 0xFu;
        uint32_t sh = (7u - bf) * 4u;
        fpscr = (fpscr & ~(0xFu << sh)) | (imm << sh);
        break;
    }
    default:
        std::printf("[PPC%u] Unhandled op63 xo=%u at PC=0x%08x\n", coreId_, xo10, pc);
        break;
    }
}

// Paired-single quantized load: GQR[i] selects the element type (0 = float, 4 = u8, 5 = u16, 6 = s8, 7 = s16)
// and a 6-bit signed scale; integers are converted to float and multiplied by 2^-scale.
bool EspressoCore::PsqLoad(uint32_t ea, bool w, uint32_t i, uint32_t fd) {
    uint32_t type = (gqr[i] >> 16) & 7u;
    int32_t scale = int32_t((gqr[i] >> 24) & 0x3Fu);
    if (scale & 0x20) scale -= 64;
    uint32_t size = (type == 4u || type == 6u) ? 1u : (type == 5u || type == 7u) ? 2u : 4u;
    double v[2] = {0.0, 1.0};
    for (uint32_t n = 0; n < (w ? 1u : 2u); n++) {
        uint32_t a = ea + n * size;
        switch (type) {
        case 4: { uint8_t  b; if (!Read8(a, b))  return false; v[n] = std::ldexp(double(b), -scale); break; }
        case 6: { uint8_t  b; if (!Read8(a, b))  return false; v[n] = std::ldexp(double(int8_t(b)), -scale); break; }
        case 5: { uint16_t h; if (!Read16(a, h)) return false; v[n] = std::ldexp(double(h), -scale); break; }
        case 7: { uint16_t h; if (!Read16(a, h)) return false; v[n] = std::ldexp(double(int16_t(h)), -scale); break; }
        default: { uint32_t u; if (!Read32(a, u)) return false; v[n] = double(u32ToF32(u)); break; }
        }
    }
    fpr[fd] = v[0];
    ps1[fd] = v[1];
    return true;
}

// Paired-single quantized store: floats are multiplied by 2^scale, truncated and saturated to the element type.
bool EspressoCore::PsqStore(uint32_t ea, bool w, uint32_t i, uint32_t fs) {
    uint32_t type = gqr[i] & 7u;
    int32_t scale = int32_t((gqr[i] >> 8) & 0x3Fu);
    if (scale & 0x20) scale -= 64;
    uint32_t size = (type == 4u || type == 6u) ? 1u : (type == 5u || type == 7u) ? 2u : 4u;
    const double src[2] = {fpr[fs], ps1[fs]};
    for (uint32_t n = 0; n < (w ? 1u : 2u); n++) {
        uint32_t a = ea + n * size;
        if (size == 4u) { if (!Write32(a, f32ToU32(float(src[n])))) return false; continue; }
        double q = std::ldexp(src[n], scale);
        double lo = (type == 4u || type == 5u) ? 0.0 : (type == 6u ? -128.0 : -32768.0);
        double hi = (type == 4u) ? 255.0 : (type == 5u) ? 65535.0 : (type == 6u) ? 127.0 : 32767.0;
        if (!(q >= lo)) q = lo; // also catches NaN
        if (q > hi) q = hi;
        int32_t iv = int32_t(q);
        if (size == 1u) { if (!Write8(a, uint8_t(iv))) return false; }
        else            { if (!Write16(a, uint16_t(iv))) return false; }
    }
    return true;
}

void EspressoCore::ExecOp4(uint32_t insn) {
    uint32_t xo10 = (insn >> 1) & 1023u;
    {   // psq_lx (6) / psq_stx (7) / psq_lux (38) / psq_stux (39): 6-bit extended opcode, W at bit 10, I at bits 7..9
        uint32_t xo6 = (insn >> 1) & 63u;
        if (xo6 == 6u || xo6 == 7u || xo6 == 38u || xo6 == 39u) {
            if (!(msr & MSR_FP)) { RaiseException(EXC_FPU); return; }
            uint32_t rd = (insn >> 21) & 31u, ra = (insn >> 16) & 31u, rb = (insn >> 11) & 31u;
            uint32_t ea = ((ra ? gpr[ra] : 0u)) + gpr[rb];
            bool w = (insn >> 10) & 1u;
            uint32_t i = (insn >> 7) & 7u;
            bool ok = (xo6 & 1u) ? PsqStore(ea, w, i, rd) : PsqLoad(ea, w, i, rd);
            if (ok && (xo6 & 32u)) gpr[ra] = ea;
            return;
        }
    }
    if (xo10 == 1014) { // dcbz_l
        uint32_t ra = (insn >> 16) & 31u, rb = (insn >> 11) & 31u;
        uint32_t ea = ((ra ? gpr[ra] : 0u) + gpr[rb]) & ~31u;
        for (uint32_t i = 0; i < 32; i += 4) if (!Write32(ea + i, 0)) break;
        return;
    }
    if (!(msr & MSR_FP)) { RaiseException(EXC_FPU); return; }
    uint32_t xo5 = (insn >> 1) & 31u;
    uint32_t fd = (insn >> 21) & 31u;
    uint32_t fa = (insn >> 16) & 31u;
    uint32_t fb = (insn >> 11) & 31u;
    uint32_t fc = (insn >> 6)  & 31u;

    switch (xo5) {
    case 10: { double a = fpr[fa] + ps1[fb], b = ps1[fc]; fpr[fd] = double(float(a)); ps1[fd] = double(float(b)); return; } // ps_sum0
    case 11: { double a = fpr[fc], b = fpr[fa] + ps1[fb]; fpr[fd] = double(float(a)); ps1[fd] = double(float(b)); return; } // ps_sum1
    case 12: { double s = fpr[fc]; fpr[fd] = double(float(fpr[fa]*s)); ps1[fd] = double(float(ps1[fa]*s)); return; } // ps_muls0
    case 13: { double s = ps1[fc]; fpr[fd] = double(float(fpr[fa]*s)); ps1[fd] = double(float(ps1[fa]*s)); return; } // ps_muls1
    case 14: { double s = fpr[fc]; fpr[fd] = double(float(Fma(fpr[fa], s, fpr[fb]))); ps1[fd] = double(float(Fma(ps1[fa], s, ps1[fb]))); return; } // ps_madds0
    case 15: { double s = ps1[fc]; fpr[fd] = double(float(Fma(fpr[fa], s, fpr[fb]))); ps1[fd] = double(float(Fma(ps1[fa], s, ps1[fb]))); return; } // ps_madds1
    case 18: fpr[fd] = double(float(fpr[fa] / fpr[fb])); ps1[fd] = double(float(ps1[fa] / ps1[fb])); return;
    case 20: fpr[fd] = double(float(fpr[fa] - fpr[fb])); ps1[fd] = double(float(ps1[fa] - ps1[fb])); return;
    case 21: fpr[fd] = double(float(fpr[fa] + fpr[fb])); ps1[fd] = double(float(ps1[fa] + ps1[fb])); return;
    case 23: fpr[fd] = (fpr[fa] >= 0.0) ? fpr[fc] : fpr[fb]; ps1[fd] = (ps1[fa] >= 0.0) ? ps1[fc] : ps1[fb]; return;
    case 24: fpr[fd] = double(float(1.0 / fpr[fb])); ps1[fd] = double(float(1.0 / ps1[fb])); return; // ps_res
    case 25: fpr[fd] = double(float(fpr[fa] * fpr[fc])); ps1[fd] = double(float(ps1[fa] * ps1[fc])); return;
    case 26: fpr[fd] = double(float(1.0 / std::sqrt(fpr[fb]))); ps1[fd] = double(float(1.0 / std::sqrt(ps1[fb]))); return; // ps_rsqrte
    case 28: fpr[fd] = double(float(Fma(fpr[fa], fpr[fc], -fpr[fb]))); ps1[fd] = double(float(Fma(ps1[fa], ps1[fc], -ps1[fb]))); return;
    case 29: fpr[fd] = double(float(Fma(fpr[fa], fpr[fc], fpr[fb]))); ps1[fd] = double(float(Fma(ps1[fa], ps1[fc], ps1[fb]))); return;
    case 30: fpr[fd] = double(float(negFma(fpr[fa], fpr[fc], -fpr[fb]))); ps1[fd] = double(float(negFma(ps1[fa], ps1[fc], -ps1[fb]))); return;
    case 31: fpr[fd] = double(float(negFma(fpr[fa], fpr[fc], fpr[fb]))); ps1[fd] = double(float(negFma(ps1[fa], ps1[fc], ps1[fb]))); return;
    default: break;
    }

    switch (xo10) {
    case 0: case 32: { // ps_cmpu0 / ps_cmpo0
        uint32_t bf = (insn >> 23) & 7u;
        uint32_t c = (std::isnan(fpr[fa]) || std::isnan(fpr[fb])) ? 1u
                   : (fpr[fa] < fpr[fb]) ? 8u : (fpr[fa] > fpr[fb]) ? 4u : 2u;
        uint32_t sh = (7u - bf) * 4u;
        cr = (cr & ~(0xFu << sh)) | (c << sh);
        break;
    }
    case 64: case 96: { // ps_cmpu1 / ps_cmpo1
        uint32_t bf = (insn >> 23) & 7u;
        uint32_t c = (std::isnan(ps1[fa]) || std::isnan(ps1[fb])) ? 1u
                   : (ps1[fa] < ps1[fb]) ? 8u : (ps1[fa] > ps1[fb]) ? 4u : 2u;
        uint32_t sh = (7u - bf) * 4u;
        cr = (cr & ~(0xFu << sh)) | (c << sh);
        break;
    }
    case 40:  fpr[fd] = -fpr[fb]; ps1[fd] = -ps1[fb]; break; // ps_neg
    case 72:  fpr[fd] = fpr[fb];  ps1[fd] = ps1[fb];  break; // ps_mr
    case 136: fpr[fd] = -std::fabs(fpr[fb]); ps1[fd] = -std::fabs(ps1[fb]); break;
    case 264: fpr[fd] = std::fabs(fpr[fb]);  ps1[fd] = std::fabs(ps1[fb]);  break;
    case 528: { double a = fpr[fa], b = fpr[fb]; fpr[fd] = a; ps1[fd] = b; break; } // ps_merge00
    case 560: { double a = fpr[fa], b = ps1[fb]; fpr[fd] = a; ps1[fd] = b; break; } // ps_merge01
    case 592: { double a = ps1[fa], b = fpr[fb]; fpr[fd] = a; ps1[fd] = b; break; } // ps_merge10
    case 624: { double a = ps1[fa], b = ps1[fb]; fpr[fd] = a; ps1[fd] = b; break; } // ps_merge11
    default:
        std::printf("[PPC%u] Unhandled op4 xo=%u at PC=0x%08x\n", coreId_, xo10, pc);
        break;
    }
}

} // namespace espresso
