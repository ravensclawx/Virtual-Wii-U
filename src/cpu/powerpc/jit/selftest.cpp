#include "cpu/powerpc/jit/state.h"

namespace espresso {
namespace jit {

using namespace detail;

// ---------------------------------------------------------------------------------------------
// Differential self test: random instructions through the interpreter and the translator must agree.
// ---------------------------------------------------------------------------------------------
namespace {

struct Rng {
    uint64_t s = 0x9E3779B97F4A7C15ull;
    uint32_t next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return uint32_t(s >> 16); }
    uint32_t below(uint32_t n) { return next() % n; }
};

uint32_t RandGpr(Rng& r) {
    switch (r.below(8)) {
    case 0: return 0;
    case 1: return 0xFFFFFFFFu;
    case 2: return 0x80000000u;
    case 3: return 0x7FFFFFFFu;
    case 4: return r.below(64);
    case 5: return 0u - r.below(64);
    default: return r.next();
    }
}

double RandFpr(Rng& r) {
    static const double k[] = {0.0, -0.0, 1.0, -1.0, 0.5, 2.0, 3.14159265358979, -1234.5678, 1e-30, 1e30, 16777217.0, 0.1};
    switch (r.below(4)) {
    case 0: return k[r.below(12)];
    case 1: return double(int32_t(r.next())) / 65536.0;
    case 2: return double(float(int32_t(r.next())) * 1.0e-3f);
    default: return std::ldexp(double(int32_t(r.next())), int(r.below(80)) - 40);
    }
}

inline uint32_t DForm(uint32_t op, uint32_t rd, uint32_t ra, uint32_t imm) { return op << 26 | rd << 21 | ra << 16 | (imm & 0xFFFFu); }
inline uint32_t XForm(uint32_t op, uint32_t rd, uint32_t ra, uint32_t rb, uint32_t xo, uint32_t rc) { return op << 26 | rd << 21 | ra << 16 | rb << 11 | xo << 1 | rc; }

// Produces one random instruction of a kind the JIT compiles inline. Memory forms use r1 as base
// and r3 as index; branches target `endPc`.
uint32_t RandInsn(Rng& r, uint32_t pc, uint32_t endPc, bool& usesCtrLr) {
    usesCtrLr = false;
    auto reg = [&] { return r.below(32); };
    auto regNot1 = [&] { uint32_t x; do { x = r.below(32); } while (x == 1); return x; };
    uint32_t imm = (r.below(4) == 0) ? r.below(65536) : (uint32_t(int32_t(r.below(256)) - 128) & 0xFFFFu);
    switch (r.below(16)) {
    case 0: { static const uint32_t ops[] = {7, 8, 12, 13, 14, 15}; return DForm(ops[r.below(6)], reg(), reg(), imm); }
    case 1: return DForm(r.below(2) ? 10 : 11, r.below(8) << 2, reg(), imm);
    case 2: return DForm(24 + r.below(6), reg(), reg(), imm);
    case 3: { uint32_t op = r.below(3); op = op == 0 ? 20 : op == 1 ? 21 : 23;
              return op << 26 | reg() << 21 | reg() << 16 | reg() << 11 | r.below(32) << 6 | r.below(32) << 1 | r.below(2); }
    case 4: case 5: {
        static const uint32_t xos[] = {8, 10, 40, 104, 136, 138, 200, 202, 232, 234, 235, 266, 459, 491, 11, 75,
                                       24, 536, 792, 824, 26, 922, 954, 28, 60, 124, 284, 316, 412, 444, 476};
        return XForm(31, reg(), reg(), reg(), xos[r.below(31)], r.below(2));
    }
    case 6: return XForm(31, r.below(8) << 2, reg(), reg(), r.below(2) ? 0 : 32, 0);
    case 7: {
        switch (r.below(6)) {
        case 0: return XForm(31, reg(), 0, 0, 19, 0);                                        // mfcr
        case 1: return 31u << 26 | reg() << 21 | r.below(256) << 12 | 144u << 1;             // mtcrf
        case 2: { static const uint32_t sp[] = {1, 8, 9}; uint32_t s = sp[r.below(3)];
                  return 31u << 26 | reg() << 21 | (s & 31u) << 16 | (s >> 5) << 11 | 339u << 1; }
        case 3: { static const uint32_t sp[] = {1, 8, 9}; uint32_t s = sp[r.below(3)];
                  return 31u << 26 | reg() << 21 | (s & 31u) << 16 | (s >> 5) << 11 | 467u << 1; }
        case 4: { static const uint32_t xo[] = {33, 129, 193, 225, 257, 289, 417, 449};
                  return XForm(19, reg(), reg(), reg(), xo[r.below(8)], 0); }
        default: return 19u << 26 | r.below(8) << 23 | r.below(8) << 18;                     // mcrf
        }
    }
    case 8: { // D-form load/store
        if (r.below(6) == 0) return DForm(r.below(2) ? 46 : 47, 4 + r.below(28), 1, uint32_t(int32_t(r.below(96)) - 48)); // lmw / stmw
        if (r.below(8) == 0) return XForm(31, 0, 1, 3, 1014, 0); // dcbz
        if (r.below(6) == 0) return XForm(31, r.below(32), 1, r.below(32), r.below(2) ? 597 : 725, 0); // lswi / stswi
        if (r.below(5) == 0) { // psq_l / psq_lu / psq_st / psq_stu
            static const uint32_t ops[] = {56, 57, 60, 61};
            return ops[r.below(4)] << 26 | r.below(32) << 21 | 1u << 16 | r.below(2) << 15 | r.below(8) << 12 |
                   (uint32_t(int32_t(r.below(96)) - 48) & 0xFFFu);
        }
        static const uint32_t ops[] = {32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45};
        return DForm(ops[r.below(14)], regNot1(), 1, uint32_t(int32_t(r.below(96)) - 48));
    }
    case 9: { // X-form load/store
        static const uint32_t xos[] = {23, 55, 87, 119, 279, 311, 343, 375, 151, 183, 215, 247, 407, 439, 534, 790, 662, 918};
        uint32_t rd; do { rd = r.below(32); } while (rd == 1 || rd == 3);
        return XForm(31, rd, 1, 3, xos[r.below(18)], 0);
    }
    case 10: { // FP load/store
        if (r.below(2)) { static const uint32_t ops[] = {48, 49, 50, 51, 52, 53, 54, 55};
                          return DForm(ops[r.below(8)], reg(), 1, uint32_t(int32_t(r.below(96)) - 48)); }
        static const uint32_t xos[] = {535, 567, 599, 631, 663, 695, 727, 759, 983};
        return XForm(31, reg(), 1, 3, xos[r.below(9)], 0);
    }
    case 11: { // double / single arithmetic
        static const uint32_t xo5[] = {18, 20, 21, 25, 28, 29, 30, 31};
        uint32_t op = r.below(2) ? 63 : 59;
        uint32_t x = xo5[r.below(8)];
        if (op == 59 && r.below(8) == 0) x = 24;
        if (op == 63 && r.below(8) == 0) x = r.below(2) ? 23 : 26;
        return op << 26 | reg() << 21 | reg() << 16 | reg() << 11 | reg() << 6 | x << 1;
    }
    case 12: { // op63 extended
        static const uint32_t xos[] = {0, 32, 12, 14, 15, 40, 72, 136, 264};
        uint32_t x = xos[r.below(9)];
        uint32_t rd = (x == 0 || x == 32) ? (r.below(8) << 2) : reg();
        return XForm(63, rd, reg(), reg(), x, 0);
    }
    case 13: { // paired singles
        if (r.below(2)) {
            static const uint32_t xo5[] = {10, 11, 12, 13, 14, 15, 18, 20, 21, 25, 28, 29, 30, 31};
            return 4u << 26 | reg() << 21 | reg() << 16 | reg() << 11 | reg() << 6 | xo5[r.below(14)] << 1;
        }
        static const uint32_t xos[] = {40, 72, 136, 264, 528, 560, 592, 624};
        return XForm(4, reg(), reg(), reg(), xos[r.below(8)], 0);
    }
    case 14: { // bc to endPc
        uint32_t bo = r.below(32), bi = r.below(32);
        return 16u << 26 | bo << 21 | bi << 16 | ((endPc - pc) & 0xFFFCu) | r.below(2);
    }
    default: { // bclr / bcctr
        usesCtrLr = true;
        uint32_t bo = r.below(32), bi = r.below(32);
        return XForm(19, bo, bi, 0, r.below(2) ? 16 : 528, r.below(2));
    }
    }
}

// Whether `insn` may stand anywhere in a longer program: it leaves the base (r1) and index (r3) of
// the memory forms usable (r1 only moves by an update form's displacement) and it touches a known set
// of registers.
bool FitsLongProgram(uint32_t insn) {
    const RegUse u = Uses(insn);
    if (!u.known || (u.gw & (1u << 3))) return false;
    if (!(u.gw & (1u << 1))) return true;
    const uint32_t op = insn >> 26, xo = (insn >> 1) & 1023u;
    if (op >= 32 && op <= 61 && op != 46) return true; // update forms (lmw starts at r4 or above)
    switch (op == 31 ? xo : 0u) {
    case 55: case 119: case 311: case 375: case 183: case 247: case 439: case 567: case 631: case 695: case 759: return true;
    default: return false;
    }
}

// The same bits, or both NaN. Which NaN comes out of a fused multiply-add differs between the
// interpreter (std::fma, with frB negated before it for the subtracting forms) and the host's FMA3,
// and neither follows the chip's rules for NaN signs (ARCHITECTURE.md, known gaps); the longer
// programs below make NaNs (fctiw results, infinity minus infinity) and feed them to those.
bool SameFpr(double a, double b) { return std::memcmp(&a, &b, 8) == 0 || (std::isnan(a) && std::isnan(b)); }
bool SameFprs(const double* a, const double* b) {
    for (int i = 0; i < 32; i++) if (!SameFpr(a[i], b[i])) return false;
    return true;
}

} // namespace

bool SelfTest(uint32_t trials) {
    if (!Enabled()) { std::printf("[TEST-JIT] JIT is disabled\n"); return false; }
    static console::Bus bus;
    static EspressoCore ref(bus, 1), dut(bus, 2);
    const uint32_t codeBase = 0x10100000u, codeSize = 0x00400000u;
    const uint32_t dataBase = 0x10800000u, dataSize = 0x3000u;
    uint8_t* data = bus.GetPpcPhysPtr(dataBase, dataSize);
    uint8_t* code = bus.GetPpcPhysPtr(codeBase, codeSize);
    if (!data || !code) { std::printf("[TEST-JIT] no RAM at the test addresses\n"); return false; }
    Rng rng;
    std::vector<uint8_t> memInit(dataSize), memJit(dataSize);
    uint32_t pc = codeBase;
    uint32_t fails = 0;
    auto put = [&](uint32_t addr, uint32_t insn) { uint32_t be = __builtin_bswap32(insn); std::memcpy(code + (addr - codeBase), &be, 4); };
    // Disabled BAT contents should not split a translation context. Once
    // enabled, the same pair must select a different context.
    dut.Reset(codeBase);
    dut.ibatU[0] = 0;
    const auto inactive = InternSpace(dut);
    dut.ibatL[0] ^= 0x20000;
    if (InternSpace(dut) != inactive) return false;
    dut.ibatU[0] = 2;
    if (InternSpace(dut) == inactive) return false;
    // Fall through into the next page and warm its direct link. Invalidate
    // from a different core using an address inside the same cache line.
    const uint32_t target = codeBase + 4096;
    put(target - 4, 0x60000000);
    put(target, 0x38600001); // li r3,1
    put(target + 4, 0x48000000);
    ref.Reset(target);
    ref.msr = 0;
    dut.Reset(target - 4);
    dut.msr = 0;
    dut.halted = false;
    Run(dut, 2);
    put(target + 8, 0x60000000);
    NotifyIcbi(&ref, target + 31);
    if (S->blocks.size() != 2 || dut.gpr[3] != 1) return false;
    put(target, 0x38600002);
    NotifyIcbi(&ref, target + 32);
    if (S->blocks.size() != 2) return false;
    NotifyIcbi(&ref, target + 31);
    if (S->flushPending || S->blocks.size() != 1) return false;
    dut.pc = target - 4;
    Run(dut, 2);
    if (dut.gpr[3] != 2) return false;
    DoFlush();
    // Low MEM0 and its high window share the same bytes. Compile a block
    // spanning two lines, then compile an overlapping entry after a write.
    constexpr uint32_t low = console::Bus::MEM0_BASE + 28;
    constexpr uint32_t high = 0xFFE00000u + 28;
    bus.PpcWrite32(low, 0x60000000);
    bus.PpcWrite32(low + 4, 0x38600003);
    bus.PpcWrite32(low + 8, 0x48000000);
    dut.pc = high;
    Run(dut, 2);
    if (dut.gpr[3] != 3) return false;
    bus.PpcWrite32(low + 4, 0x38600004);
    dut.pc = low + 4;
    Run(dut, 1);
    if (dut.gpr[3] != 4) return false;
    NotifyIcbi(&ref, low + 4);
    if (!S->blocks.empty()) return false;
    dut.pc = high;
    Run(dut, 2);
    if (dut.gpr[3] != 4) return false;
    DoFlush();
    std::printf("[TEST-JIT] cross-core, linked and aliased icbi passed\n");
    // Cafe-mode writes to translated code pages (including real-mode stores without icbi,
    // and writes to pages that had a cached wtag before first translation) must retire the
    // affected code line; IBAT-only icbi must invalidate too; Wii mode keeps cached lines until icbi.
    {
        const uint32_t t1 = codeBase + 0x4000u;
        const uint32_t t2 = codeBase + 0x5000u;
        const uint32_t writer = codeBase + 0x6000u;
        put(t1, 0x3860000au);     // li r3, 10
        put(t1 + 4, 0x48000000u); // b .
        put(writer, 0x90850000u); // stw r4, 0(r5)
        put(writer + 4, 0x48000000u);
        dut.Reset(t1); dut.msr = 0; dut.halted = false;
        Run(dut, 1);
        if (dut.gpr[3] != 10) return false;
        ref.Reset(writer); ref.msr = 0; ref.halted = false;
        ref.gpr[4] = 0x3860000bu; // li r3, 11
        ref.gpr[5] = t1;
        Run(ref, 1);
        dut.pc = t1;
        Run(dut, 1);
        if (dut.gpr[3] != 11) { std::printf("[TEST-JIT] Cafe code-write without icbi failed: r3=%u\n", dut.gpr[3]); return false; }
        ref.pc = writer;
        ref.gpr[4] = 0x3860000cu; // li r3, 12
        ref.gpr[5] = t2;
        Run(ref, 1);
        put(t2 + 4, 0x48000000u);
        dut.pc = t2;
        Run(dut, 1);
        if (dut.gpr[3] != 12) return false;
        ref.pc = writer;
        ref.gpr[4] = 0x3860000du; // li r3, 13
        ref.gpr[5] = t2;
        Run(ref, 1);
        dut.pc = t2;
        Run(dut, 1);
        if (dut.gpr[3] != 13) { std::printf("[TEST-JIT] Cafe write after wtag-cached compile failed: r3=%u\n", dut.gpr[3]); return false; }
        const uint32_t ibatVa = 0x20000000u;
        dut.Reset(ibatVa);
        dut.msr = MSR_IR | MSR_DR;
        dut.ibatU[0] = (ibatVa & 0xFFFE0000u) | 0x0002u;
        dut.ibatL[0] = (t2 & 0xFFFE0000u) | 0x0012u;
        dut.dbatU[0] = 0; dut.dbatL[0] = 0;
        dut.MmuChanged();
        dut.halted = false;
        dut.pc = ibatVa + (t2 & 0x1FFFFu);
        Run(dut, 1);
        if (dut.gpr[3] != 13) return false;
        put(t2, 0x3860000eu); // li r3, 14
        NotifyIcbi(&dut, ibatVa + (t2 & 0x1FFFFu));
        dut.pc = ibatVa + (t2 & 0x1FFFFu);
        Run(dut, 1);
        if (dut.gpr[3] != 14) { std::printf("[TEST-JIT] IBAT-only icbi failed: r3=%u\n", dut.gpr[3]); return false; }
        DoFlush();
        bus.SetCompatWindow(true);
        put(t1, 0x3860000eu); // li r3, 14
        dut.Reset(t1); dut.msr = 0; dut.halted = false;
        Run(dut, 1);
        if (dut.gpr[3] != 14) { bus.SetCompatWindow(false); return false; }
        ref.Reset(writer); ref.msr = 0; ref.halted = false;
        ref.gpr[4] = 0x3860000fu; // li r3, 15
        ref.gpr[5] = t1;
        Run(ref, 1);
        dut.pc = t1;
        Run(dut, 1);
        if (dut.gpr[3] != 14) { bus.SetCompatWindow(false); std::printf("[TEST-JIT] Wii mode store retired code early: r3=%u\n", dut.gpr[3]); return false; }
        NotifyIcbi(&ref, t1);
        dut.pc = t1;
        Run(dut, 1);
        bus.SetCompatWindow(false);
        if (dut.gpr[3] != 15) { std::printf("[TEST-JIT] Wii mode icbi did not retire code: r3=%u\n", dut.gpr[3]); return false; }
        DoFlush();
    }
    std::printf("[TEST-JIT] Cafe code-write, IBAT-only icbi and Wii-mode retention passed\n");
    // lwzux with the index register as the target: the base is updated with the old index. (The
    // random programs below keep r3 as their index and never write it with a load.)
    {
        const uint32_t at = codeBase + 0x2000u;
        put(at, 31u << 26 | 3u << 21 | 1u << 16 | 3u << 11 | 55u << 1); // lwzux r3,r1,r3
        put(at + 4, 0x48000000);
        bus.PpcWrite32(dataBase + 0x120u, 0xDEADBEEFu);
        dut.Reset(at);
        dut.msr = 0;
        dut.halted = false;
        dut.gpr[1] = dataBase + 0x100u;
        dut.gpr[3] = 0x20u;
        Run(dut, 1);
        if (dut.gpr[3] != 0xDEADBEEFu || dut.gpr[1] != dataBase + 0x120u) {
            std::printf("[TEST-JIT] lwzux r3,r1,r3: r3=%08x r1=%08x\n", dut.gpr[3], dut.gpr[1]);
            return false;
        }
        // The same through r1 with a displacement, twice (the second access finds the stack page held).
        put(at, 0x80610020u);     // lwz r3,0x20(r1)
        put(at + 4, 0x90610024u); // stw r3,0x24(r1)
        put(at + 8, 0x80810024u); // lwz r4,0x24(r1)
        put(at + 12, 0x48000000);
        NotifyIcbi(&dut, at);
        dut.Reset(at);
        dut.msr = 0;
        dut.halted = false;
        dut.gpr[1] = dataBase + 0x100u;
        Run(dut, 3);
        if (dut.gpr[3] != 0xDEADBEEFu || dut.gpr[4] != 0xDEADBEEFu || bus.PpcRead32(dataBase + 0x124u) != 0xDEADBEEFu) {
            std::printf("[TEST-JIT] stack accesses: r3=%08x r4=%08x\n", dut.gpr[3], dut.gpr[4]);
            return false;
        }
        // And across a page boundary: 0xFFE(r1) is not within one page for a word.
        bus.PpcWrite32(dataBase + 0xFFCu, 0x11223344u);
        bus.PpcWrite32(dataBase + 0x1000u, 0x55667788u);
        put(at, 0x80610000u);     // lwz r3,0(r1)
        put(at + 4, 0x80810002u); // lwz r4,2(r1)
        put(at + 8, 0x48000000);
        NotifyIcbi(&dut, at);
        dut.Reset(at);
        dut.msr = 0;
        dut.halted = false;
        dut.gpr[1] = dataBase + 0xFFCu;
        Run(dut, 2);
        if (dut.gpr[3] != 0x11223344u || dut.gpr[4] != 0x33445566u) {
            std::printf("[TEST-JIT] stack access across pages: r3=%08x r4=%08x\n", dut.gpr[3], dut.gpr[4]);
            return false;
        }
        DoFlush();
    }
    std::printf("[TEST-JIT] update load into its index, stack-page accesses passed\n");
    for (uint32_t t = 0; t < trials && fails < 20; t++) {
        if (pc + 64u > codeBase + codeSize) { pc = codeBase; DoFlush(); }
        // Program: [cmp?] insn ; b .   or, every other time, 3 to 12 instructions ; b .  The longer
        // ones keep guest registers in host registers across instructions and branch forward within
        // the block or out of it; one in four of them ends in bdnz back to its start (a loop of up to
        // six rounds, the translator's in-block loop), run for a random budget that may end it in the
        // middle: the interpreter then runs as many instructions as the translator says it ran.
        uint32_t prog[12];
        uint32_t count = 0;
        const bool longer = rng.below(2) == 0;
        const bool loop = longer && rng.below(4) == 0;
        const uint32_t len = longer ? 3u + rng.below(10) : 0u;
        bool pair = !longer && rng.below(3) == 0;
        uint32_t endPc = pc + (longer ? len * 4u : pair ? 8u : 4u);
        bool ctrLr = false, tmp = false;
        if (longer) {
            while (count < len) {
                const uint32_t at = pc + count * 4u;
                if (loop && count == len - 1u) { prog[count++] = 16u << 26 | 16u << 21 | ((pc - at) & 0xFFFCu); break; } // bdnz
                const uint32_t to = at + 4u * (1u + rng.below(len - count)); // forward, as far as the b . at endPc
                const uint32_t insn = rng.below(4) == 0 ? (16u << 26 | rng.below(32) << 21 | rng.below(32) << 16 | ((to - at) & 0xFFFCu) | rng.below(2))
                                                         : RandInsn(rng, at, endPc, tmp);
                if (tmp || !FitsLongProgram(insn)) continue;
                if (loop && (Uses(insn).gw & (1ull << kWordCtr))) continue;
                prog[count++] = insn;
            }
        } else if (pair) {
            // A compare (or a record form) directly before a branch exercises flag reuse.
            uint32_t first;
            switch (rng.below(4)) {
            case 0: first = DForm(11, rng.below(8) << 2, rng.below(32), rng.below(65536)); break;
            case 1: first = DForm(10, rng.below(8) << 2, rng.below(32), rng.below(65536)); break;
            case 2: first = XForm(31, rng.below(32), rng.below(32), rng.below(32), 266, 1); break;
            default: first = RandInsn(rng, pc, endPc, tmp); if (tmp || (first >> 26) == 16) first = 0x60000000u; break;
            }
            prog[count++] = first;
            uint32_t second;
            if (rng.below(2)) {
                uint32_t bo = rng.below(32), bi = rng.below(32);
                second = 16u << 26 | bo << 21 | bi << 16 | ((endPc - (pc + 4u)) & 0xFFFCu);
            } else {
                second = RandInsn(rng, pc + 4u, endPc, ctrLr);
            }
            prog[count++] = second;
        } else {
            prog[count++] = RandInsn(rng, pc, endPc, ctrLr);
        }
        for (uint32_t i = 0; i < count; i++) put(pc + i * 4u, prog[i]);
        put(endPc, 0x48000000u);

        // Initial state
        ref.Reset(pc);
        ref.halted = false;
        ref.msr = MSR_FP;
        for (auto& g : ref.gpr) g = RandGpr(rng);
        uint32_t base = dataBase + 0x1000u + rng.below(0x1000u);
        if (rng.below(4) == 0) base = dataBase + 0x2000u - rng.below(4);
        ref.gpr[1] = base;
        ref.gpr[3] = uint32_t(int32_t(rng.below(64)) - 32);
        for (int i = 0; i < 32; i++) { ref.fpr[i] = RandFpr(rng); ref.ps1[i] = RandFpr(rng); }
        // Mostly plain-float quantisation registers, sometimes scaled integer types.
        for (auto& q : ref.gqr) q = rng.below(4) ? 0u : (rng.next() & 0x3F073F07u);
        ref.cr = rng.next();
        ref.xer = rng.next() & 0xE000007Fu;
        ref.lr = ctrLr ? endPc : rng.next();
        ref.ctr = ctrLr ? endPc : loop ? 1u + rng.below(6) : RandGpr(rng);
        for (uint32_t i = 0; i < dataSize; i++) memInit[i] = uint8_t(rng.next());
        std::memcpy(data, memInit.data(), dataSize);

        dut.Reset(pc);
        dut.halted = false;
        dut.msr = ref.msr;
        std::memcpy(dut.gpr, ref.gpr, sizeof(ref.gpr));
        std::memcpy(dut.fpr, ref.fpr, sizeof(ref.fpr));
        std::memcpy(dut.ps1, ref.ps1, sizeof(ref.ps1));
        std::memcpy(dut.gqr, ref.gqr, sizeof(ref.gqr));
        dut.cr = ref.cr; dut.xer = ref.xer; dut.lr = ref.lr; dut.ctr = ref.ctr;

        // Device under test: compiled code
        const uint32_t ran = Run(dut, loop ? 1u + rng.below(100) : count);
        std::memcpy(memJit.data(), data, dataSize);
        std::memcpy(data, memInit.data(), dataSize);

        // Reference: interpreter
        if (loop) {
            for (uint32_t i = 0; i < ran; i++) {
                if (ref.pc == endPc) ref.ExecInsn(0x48000000u);
                else if (ref.pc >= pc && ref.pc < endPc) ref.ExecInsn(prog[(ref.pc - pc) / 4u]);
                else break;
            }
        } else if (longer) {
            for (uint32_t i = 0; i < 64 && ref.pc >= pc && ref.pc < endPc; i++) ref.ExecInsn(prog[(ref.pc - pc) / 4u]);
        } else {
            for (uint32_t i = 0; i < count && ref.pc == pc + i * 4u; i++) ref.ExecInsn(prog[i]);
        }

        bool same = std::memcmp(dut.gpr, ref.gpr, sizeof(ref.gpr)) == 0 &&
                    SameFprs(dut.fpr, ref.fpr) && SameFprs(dut.ps1, ref.ps1) &&
                    dut.cr == ref.cr && dut.xer == ref.xer && dut.lr == ref.lr && dut.ctr == ref.ctr &&
                    dut.pc == ref.pc && std::memcmp(data, memJit.data(), dataSize) == 0;
        if (!same) {
            fails++;
            std::printf("[TEST-JIT] MISMATCH trial %u: insns", t);
            for (uint32_t i = 0; i < count; i++) std::printf(" %08x", prog[i]);
            std::printf(" at pc=%08x\n", pc);
            for (int i = 0; i < 32; i++) {
                if (dut.gpr[i] != ref.gpr[i]) std::printf("    r%d: jit=%08x interp=%08x\n", i, dut.gpr[i], ref.gpr[i]);
                if (!SameFpr(dut.fpr[i], ref.fpr[i])) std::printf("    f%d: jit=%.17g interp=%.17g\n", i, dut.fpr[i], ref.fpr[i]);
                if (!SameFpr(dut.ps1[i], ref.ps1[i])) std::printf("    ps1[%d]: jit=%.17g interp=%.17g\n", i, dut.ps1[i], ref.ps1[i]);
            }
            if (dut.cr != ref.cr)   std::printf("    cr: jit=%08x interp=%08x\n", dut.cr, ref.cr);
            if (dut.xer != ref.xer) std::printf("    xer: jit=%08x interp=%08x\n", dut.xer, ref.xer);
            if (dut.lr != ref.lr)   std::printf("    lr: jit=%08x interp=%08x\n", dut.lr, ref.lr);
            if (dut.ctr != ref.ctr) std::printf("    ctr: jit=%08x interp=%08x\n", dut.ctr, ref.ctr);
            if (dut.pc != ref.pc)   std::printf("    pc: jit=%08x interp=%08x\n", dut.pc, ref.pc);
            if (std::memcmp(data, memJit.data(), dataSize)) std::printf("    memory differs\n");
        }
        pc = endPc + 4u;
    }
    std::printf("[TEST-JIT] %u random programs, %u mismatches -> %s\n", trials, fails, fails ? "FAIL" : "PASS");
    return fails == 0;
}

} // namespace jit
} // namespace espresso
