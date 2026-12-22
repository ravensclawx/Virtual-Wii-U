// --bench-jit [millions]: the speed of translated PowerPC code on a few loops shaped like what titles
// run (integer work on memory, calls with stack frames, paired singles, compares and branches). Each
// loop is also run in the interpreter for as many instructions as the translator ran, and the two
// must end in the same state.
#ifdef __aarch64__
#include "cpu/aarch64/powerpc/jit/state.h"
#else
#include "cpu/powerpc/jit/state.h"
#endif

namespace espresso {
namespace jit {

using namespace detail;

namespace {

constexpr uint32_t kCode = 0x10100000u, kData = 0x10800000u, kDataSize = 0x4000u;

inline uint32_t D(uint32_t op, uint32_t rt, uint32_t ra, uint32_t imm) { return op << 26 | rt << 21 | ra << 16 | (imm & 0xFFFFu); }
inline uint32_t X(uint32_t op, uint32_t rt, uint32_t ra, uint32_t rb, uint32_t xo, uint32_t rc = 0) { return op << 26 | rt << 21 | ra << 16 | rb << 11 | xo << 1 | rc; }
inline uint32_t Rlwinm(uint32_t ra, uint32_t rs, uint32_t sh, uint32_t mb, uint32_t me) { return 21u << 26 | rs << 21 | ra << 16 | sh << 11 | mb << 6 | me << 1; }
inline uint32_t Bc(uint32_t bo, uint32_t bi, uint32_t from, uint32_t to) { return 16u << 26 | bo << 21 | bi << 16 | ((to - from) & 0xFFFCu); }
inline uint32_t B(uint32_t from, uint32_t to, bool link = false) { return 18u << 26 | ((to - from) & 0x03FFFFFCu) | (link ? 1u : 0u); }
inline uint32_t Ps(uint32_t fd, uint32_t fa, uint32_t fb, uint32_t fc, uint32_t xo) { return 4u << 26 | fd << 21 | fa << 16 | fb << 11 | fc << 6 | xo << 1; }
inline uint32_t Psq(uint32_t op, uint32_t fr, uint32_t ra, int32_t d) { return op << 26 | fr << 21 | ra << 16 | (uint32_t(d) & 0xFFFu); }
constexpr uint32_t kBlr = 0x4E800020u, kMflr0 = 0x7C0802A6u, kMtlr0 = 0x7C0803A6u;
inline uint32_t Mtctr(uint32_t rs) { return 31u << 26 | rs << 21 | 9u << 16 | 467u << 1; }
constexpr uint32_t kBdnz = 16u, kTrue = 12u, kFalse = 4u; // BO
constexpr uint32_t kLt = 0u, kEq = 2u;                     // BI in cr0

struct Asm {
    std::vector<uint32_t> w;
    uint32_t Pc() const { return kCode + uint32_t(w.size()) * 4u; }
    void operator()(uint32_t insn) { w.push_back(insn); }
};

// Integer work on memory: two loads, arithmetic, rotates, a store, pointer steps, a counted loop.
void Integer(Asm& a) {
    const uint32_t outer = a.Pc();
    a(D(15, 3, 0, kData >> 16));         // lis r3,data
    a(D(14, 4, 3, 0x2000));              // addi r4,r3,0x2000
    a(D(14, 5, 0, 256));                 // li r5,256
    a(Mtctr(5));
    const uint32_t loop = a.Pc();
    a(D(32, 5, 3, 0));                   // lwz r5,0(r3)
    a(D(32, 6, 3, 4));                   // lwz r6,4(r3)
    a(X(31, 7, 7, 5, 266));              // add r7,r7,r5
    a(X(31, 6, 8, 8, 316));              // xor r8,r6,r8 (rS, rA, rB: r8 = r6 ^ r8)
    a(Rlwinm(9, 7, 5, 0, 31));           // rotlwi r9,r7,5
    a(X(31, 8, 8, 9, 266));              // add r8,r8,r9
    a(X(31, 10, 9, 8, 40));              // subf r10,r9,r8
    a(Rlwinm(11, 10, 3, 16, 28));        // rlwinm r11,r10,3,16,28
    a(X(31, 7, 11, 11, 444));            // or r11,r7,r11 (r11 = r7 | r11)
    a(D(36, 11, 4, 0));                  // stw r11,0(r4)
    a(D(14, 3, 3, 8));                   // addi r3,r3,8
    a(D(14, 4, 4, 4));                   // addi r4,r4,4
    a(Bc(kBdnz, 0, a.Pc(), loop));
    a(B(a.Pc(), outer));
}

// Calls: a leaf-like function with a stack frame, a saved register and the link register.
void Calls(Asm& a) {
    const uint32_t start = a.Pc();
    a(D(14, 30, 0, 0));                  // li r30,0
    a(D(14, 29, 0, 1000));               // li r29,1000
    const uint32_t loop = a.Pc();
    const uint32_t callAt = a.Pc();
    a(0);                                // bl func (patched below)
    a(X(31, 3, 31, 3, 444));             // mr r31,r3
    a(D(14, 30, 30, 1));                 // addi r30,r30,1
    a(X(31, 0, 30, 29, 0));              // cmpw r30,r29
    a(Bc(kTrue, kLt, a.Pc(), loop));     // blt loop
    a(B(a.Pc(), start));
    const uint32_t func = a.Pc();
    a.w[(callAt - kCode) / 4u] = B(callAt, func, true);
    a(D(37, 1, 1, uint32_t(-32)));       // stwu r1,-32(r1)
    a(kMflr0);
    a(D(36, 0, 1, 36));                  // stw r0,36(r1)
    a(D(36, 31, 1, 28));                 // stw r31,28(r1)
    a(D(36, 30, 1, 24));                 // stw r30,24(r1)
    a(X(31, 3, 31, 3, 444));             // mr r31,r3
    a(D(14, 3, 31, 1));                  // addi r3,r31,1
    a(Rlwinm(4, 3, 2, 0, 29));           // slwi r4,r3,2
    a(X(31, 3, 3, 4, 266));              // add r3,r3,r4
    a(X(31, 3, 30, 30, 316));            // xor r30,r3,r30 (restored below)
    a(D(32, 30, 1, 24));                 // lwz r30,24(r1)
    a(D(32, 31, 1, 28));                 // lwz r31,28(r1)
    a(D(32, 0, 1, 36));                  // lwz r0,36(r1)
    a(kMtlr0);
    a(D(14, 1, 1, 32));                  // addi r1,r1,32
    a(kBlr);
}

// Paired singles: quantised loads, multiply-adds, stores.
void Paired(Asm& a) {
    const uint32_t outer = a.Pc();
    a(D(15, 3, 0, kData >> 16));         // lis r3,data
    a(D(14, 4, 3, 0x2000));              // addi r4,r3,0x2000
    a(D(14, 5, 0, 256));
    a(Mtctr(5));
    const uint32_t loop = a.Pc();
    a(Psq(56, 1, 3, 0));                 // psq_l f1,0(r3),0,0
    a(Psq(56, 2, 3, 8));                 // psq_l f2,8(r3),0,0
    a(Ps(3, 1, 3, 2, 29));               // ps_madd f3,f1,f2,f3
    a(Ps(4, 1, 0, 1, 25));               // ps_mul f4,f1,f1
    a(Ps(5, 4, 3, 0, 21));               // ps_add f5,f4,f3
    a(Ps(6, 5, 2, 0, 20));               // ps_sub f6,f5,f2
    a(Ps(7, 6, 5, 4, 28));               // ps_msub f7,f6,f4,f5
    a(Psq(60, 7, 4, 0));                 // psq_st f7,0(r4),0,0
    a(D(14, 3, 3, 16));                  // addi r3,r3,16
    a(D(14, 4, 4, 8));                   // addi r4,r4,8
    a(Bc(kBdnz, 0, a.Pc(), loop));
    a(B(a.Pc(), outer));
}

// Compares and branches: short blocks, conditional exits, CR logic.
void Branchy(Asm& a) {
    const uint32_t start = a.Pc();
    a(D(15, 3, 0, kData >> 16));
    a(D(14, 6, 0, 512));
    a(Mtctr(6));
    const uint32_t loop = a.Pc();
    a(D(32, 5, 3, 0));                   // lwz r5,0(r3)
    a(D(11, 0, 5, 0));                   // cmpwi r5,0
    const uint32_t skip1 = a.Pc();
    a(0);                                // bge skip (patched)
    a(X(31, 5, 5, 0, 104));              // neg r5,r5
    const uint32_t l1 = a.Pc();
    a.w[(skip1 - kCode) / 4u] = Bc(kFalse, kLt, skip1, l1);
    a(X(31, 7, 7, 5, 266));              // add r7,r7,r5
    a(D(28, 5, 8, 0xFF));                // andi. r8,r5,0xff
    const uint32_t skip2 = a.Pc();
    a(0);                                // beq skip2
    a(D(14, 9, 9, 1));                   // addi r9,r9,1
    const uint32_t l2 = a.Pc();
    a.w[(skip2 - kCode) / 4u] = Bc(kTrue, kEq, skip2, l2);
    a(X(31, 7, 0, 9, 32));               // cmplw r7,r9
    a(D(14, 3, 3, 4));                   // addi r3,r3,4
    a(Bc(kBdnz, 0, a.Pc(), loop));
    a(B(a.Pc(), start));
}

// A byte copy shaped like the inner loop of the LZ decompressor a title's loads spend their time in
// (New Super Mario Bros. U): a forward branch over a dcbz inside the loop, bdnz back to its start.
void Bytes(Asm& a) {
    const uint32_t outer = a.Pc();
    a(D(15, 8, 0, kData >> 16));         // lis r8,data
    a(D(14, 3, 8, 0x2000 - 1));          // addi r3,r8,0x1fff (stbu pre-increments)
    a(D(14, 11, 0, 0));                  // li r11,0
    a(D(14, 5, 0, 4096));
    a(Mtctr(5));
    a(D(14, 8, 8, 1));                   // addi r8,r8,1
    const uint32_t loop = a.Pc();
    a(D(28, 8, 9, 0x1F));                // andi. r9,r8,0x1f
    a(D(34, 9, 8, uint32_t(-1)));        // lbz r9,-1(r8)
    a(D(14, 8, 8, 1));                   // addi r8,r8,1
    const uint32_t skip = a.Pc();
    a(0);                                // bne +8
    a(X(31, 0, 11, 3, 1014));            // dcbz r11,r3
    a.w[(skip - kCode) / 4u] = Bc(kFalse, kEq, skip, a.Pc());
    a(D(39, 9, 3, 1));                   // stbu r9,1(r3)
    a(Bc(kBdnz, 0, a.Pc(), loop));
    a(B(a.Pc(), outer));
}

struct Kernel { const char* name; void (*build)(Asm&); };
const Kernel kKernels[] = {{"integer", Integer}, {"calls", Calls}, {"paired singles", Paired}, {"branches", Branchy}, {"byte copy", Bytes}};

} // namespace

bool Bench(uint32_t millions) {
    if (!Enabled()) { std::printf("[BENCH-JIT] JIT is disabled\n"); return false; }
    static console::Bus bus;
    static EspressoCore jc(bus, 1), ic(bus, 2);
    uint8_t* data = bus.GetPpcPhysPtr(kData, kDataSize);
    uint8_t* code = bus.GetPpcPhysPtr(kCode, 0x10000u);
    if (!data || !code) { std::printf("[BENCH-JIT] no RAM at the test addresses\n"); return false; }
    const uint64_t total = uint64_t(millions ? millions : 200u) * 1000000ull;
    std::vector<uint8_t> init(kDataSize), after(kDataSize);
    uint64_t s = 0x243F6A8885A308D3ull;
    for (uint32_t i = 0; i < kDataSize; i += 4) { // small floats and integers, both readable as either
        s = s * 6364136223846793005ull + 1442695040888963407ull;
        const float f = float(int32_t(s >> 40) % 1000) / 256.0f;
        uint32_t u; std::memcpy(&u, &f, 4);
        u = __builtin_bswap32(u);
        std::memcpy(&init[i], &u, 4);
    }
    bool ok = true;
    double sumMips = 0;
    for (const Kernel& k : kKernels) {
        Asm a;
        k.build(a);
        for (size_t i = 0; i < a.w.size(); i++) { const uint32_t be = __builtin_bswap32(a.w[i]); std::memcpy(code + i * 4u, &be, 4); }
        DoFlush();
        auto setup = [&](EspressoCore& c) {
            c.Reset(kCode);
            c.halted = false;
            c.msr = MSR_FP;
            for (int i = 0; i < 32; i++) { c.gpr[i] = 0x1000u * uint32_t(i); c.fpr[i] = 1.0 + i; c.ps1[i] = 0.5 * i; }
            c.gpr[1] = kData + 0x3F00u;
            for (auto& q : c.gqr) q = 0;
            std::memcpy(data, init.data(), kDataSize);
        };
        // Best of three timed runs.
        double best = 0;
        uint64_t ran = 0;
        for (int rep = 0; rep < 3; rep++) {
            setup(jc);
            ran = 0;
            const uint64_t t0 = host::Ticks();
            while (ran < total) ran += Run(jc, 50000000u);
            const double secs = double(host::Ticks() - t0) / 1e9;
            best = std::max(best, double(ran) / 1e6 / secs);
        }
        sumMips += best;
        // The same state as the interpreter after the same number of instructions (a shorter run).
        setup(jc);
        uint64_t n = 0;
        while (n < 3000000u) n += Run(jc, 1000000u);
        std::memcpy(after.data(), data, kDataSize);
        setup(ic);
        for (uint64_t i = 0; i < n; i++) ic.Step();
        const bool same = std::memcmp(jc.gpr, ic.gpr, sizeof(jc.gpr)) == 0 && std::memcmp(jc.fpr, ic.fpr, sizeof(jc.fpr)) == 0 &&
                          std::memcmp(jc.ps1, ic.ps1, sizeof(jc.ps1)) == 0 && jc.cr == ic.cr && jc.xer == ic.xer &&
                          jc.lr == ic.lr && jc.ctr == ic.ctr && jc.pc == ic.pc && std::memcmp(after.data(), data, kDataSize) == 0;
        if (!same) ok = false;
        std::printf("[BENCH-JIT] %-15s %8.0f MIPS  (%s the interpreter after %llu instructions)\n", k.name, best,
                    same ? "same as" : "DIFFERS from", (unsigned long long)n);
    }
    std::printf("[BENCH-JIT] mean %.0f MIPS -> %s\n", sumMips / double(std::size(kKernels)), ok ? "PASS" : "FAIL");
    return ok;
}

} // namespace jit
} // namespace espresso
