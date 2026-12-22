#pragma once
// The block compiler: one extended basic block of guest code to arm64. Members are defined in
// compiler_integer.cpp, compiler_branch.cpp and compiler_float.cpp.
#include "cpu/aarch64/powerpc/jit/state.h"

namespace espresso {
namespace jit {
namespace detail {

// ---------------------------------------------------------------------------------------------
// Block compiler
// ---------------------------------------------------------------------------------------------
struct Compiler {
    State& s;
    Emitter e;
    uint32_t pc0;
    uint32_t n;
    const uint32_t* insns;
    bool fpOn;

    uint32_t idx = 0;
    uint32_t curPc = 0;

    // Guest register cache
    int8_t   hostOf[G_NUM];
    int8_t   guestOf[32];
    uint32_t dirty = 0;
    uint32_t locked = 0;
    uint32_t age[32]{};
    uint32_t tick = 0;

    // Host NZCV still holds the compare that produced this CR field (-1: none)
    int  flagsField = -1, prevFlagsField = -1;
    bool flagsUns = false, prevFlagsUns = false;

    struct Slow {
        uint32_t* sites[3]; int nSites;
        uint32_t* back;
        int thunk; uint32_t pc; uint32_t idx; int valReg;
        uint32_t dirty; int8_t guest[32];
        int dst;             // a read's result goes from w0 to this host register (0: stays)
        uint8_t stack;       // 1: read, 2: write through the stack page (x4/x5); stackSite misses it
        uint8_t size;
        uint32_t* stackSite; uint32_t* stackGo;
        uint32_t interpInsn; // nonzero: run this instruction in the interpreter, then reload the cache
        bool failOnly;       // sites branch straight to the exception exit
    };
    struct Link { uint32_t* site; uint32_t target; };
    struct FbExit { uint32_t* site; uint32_t idx; };
    // The compiler runs serially and never recurses. Reuse its three
    // variable-length work lists across blocks on the compiling thread.
    static inline thread_local std::vector<Slow> slows;
    static inline thread_local std::vector<Link> links;
    uint32_t* exitStub = nullptr;
    static inline thread_local std::vector<FbExit> fbExits;

    Compiler(State& st, uint32_t pc, uint32_t count, const uint32_t* words, bool fp)
        : s(st), pc0(pc), n(count), insns(words), fpOn(fp) {
        slows.clear(); links.clear(); fbExits.clear();
        e.p = st.cur;
        std::memset(hostOf, -1, sizeof(hostOf));
        std::memset(guestOf, -1, sizeof(guestOf));
    }

    // ---- register cache ----
    int Alloc() {
        for (int h : kPool) if (guestOf[h] < 0 && !((locked >> h) & 1u)) return h;
        int best = -1;
        for (int h : kPool) {
            if ((locked >> h) & 1u) continue;
            if (best < 0 || age[h] < age[best]) best = h;
        }
        int g = guestOf[best];
        if ((dirty >> best) & 1u) { e.str(best, 19, GuestOff(g)); dirty &= ~(1u << best); }
        hostOf[g] = -1;
        guestOf[best] = -1;
        return best;
    }
    int Touch(int h) { locked |= 1u << h; age[h] = ++tick; return h; }
    // Host register holding guest register g (loaded if needed).
    int R(int g) {
        int h = hostOf[g];
        if (h < 0) {
            h = Alloc();
            e.ldr(h, 19, GuestOff(g));
            hostOf[g] = int8_t(h);
            guestOf[h] = int8_t(g);
        }
        return Touch(h);
    }
    // Host register that will receive a new value for g. Not marked dirty until Dirty(g): on paths
    // that leave before the value is written, the (unloaded) register must not be stored.
    int WNoDirty(int g) {
        int h = hostOf[g];
        if (h < 0) {
            h = Alloc();
            hostOf[g] = int8_t(h);
            guestOf[h] = int8_t(g);
        }
        return Touch(h);
    }
    void Dirty(int g) { dirty |= 1u << hostOf[g]; }
    int W(int g) { int h = WNoDirty(g); Dirty(g); return h; }
    void FlushEmit(uint32_t mask, const int8_t* gmap) {
        for (int h : kPool) if ((mask >> h) & 1u) e.str(h, 19, GuestOff(gmap[h]));
    }
    void FlushAll() { FlushEmit(dirty, guestOf); dirty = 0; }
    void Forget() {
        std::memset(hostOf, -1, sizeof(hostOf));
        std::memset(guestOf, -1, sizeof(guestOf));
        dirty = 0;
    }
    // Copies guest register g into scratch register `tmp` without changing the cache state.
    void ReadGuestTo(int tmp, int g) {
        if (hostOf[g] >= 0) e.mov(tmp, hostOf[g]);
        else e.ldr(tmp, 19, GuestOff(g));
    }

    // ---- exits ----
    void Budget() { uint32_t k = n - idx - 1u; if (k) e.addi(20, 20, k); }
    // w0 = guest pc: jump to its block when the lookup table has it, else leave for the run loop.
    // Emitted at every indirect branch so each has its own host branch-prediction history.
    void DispatchInline() {
        e.lsr(17, 0, 28);
        e.ldr_lsl2(3, 6, 17);        // block key of the target's segment
        e.ubfx(17, 0, 2, kFastBits);
        e.addx(16, 8, 17, 4);
        e.ldp(1, 2, 16, 0);          // x1 = pc | key << 32, x2 = code
        e.orrx_lsl(3, 0, 3, 32);
        e.cmpx(1, 3);
        e.bcond(NE, s.chunkMiss - e.p);
        e.br(2);
    }
    void LinkExit(uint32_t target) {
        if ((target ^ pc0) >> 28) { e.movi(0, target); DispatchInline(); return; } // another segment: its own key
        links.push_back({e.p, target});
        e.b(0);
    }

    // ---- condition register ----
    // After a host compare: writes LT/GT/EQ/SO into CR field `field`.
    void SetCRFromFlags(uint32_t field, bool uns) {
        int cr = R(G_CR);
        int x = R(G_XER);
        // LT:GT:EQ:SO = 8, 4 or 2, plus XER.SO.
        e.cset(16, NE);
        e.cinc(16, 16, uns ? LO : LT);  // equal 0, greater 1, less 2
        e.movi(17, 2);
        e.lslv(16, 17, 16);
        e.orr_lsr(16, 16, x, 31);
        e.bfi(cr, 16, (7u - field) * 4u, 4);
        Dirty(G_CR);
        flagsField = int(field);
        flagsUns = uns;
    }
    void CR0(int h) { e.cmpi(h, 0); SetCRFromFlags(0, false); }
    // XER.CA = host carry flag
    void SetCA() {
        int x = R(G_XER);
        e.cset(16, HS);
        e.bfi(x, 16, 29, 1);
        Dirty(G_XER);
    }
    // Host carry flag = XER.CA
    void CarryIn() {
        int x = R(G_XER);
        e.ubfx(16, x, 29, 1);
        e.cmpi(16, 1);
    }

    // ---- interpreter fallback ----
    void Fallback(uint32_t insn, bool timed, bool ends) {
        FlushAll();
        Forget();
        e.movi(1, insn);
        e.movi(2, curPc);
        if (timed) { e.addImm(3, 20, int32_t(n - idx) + 1); e.blto(s.thunk[T_FBT]); }
        else e.blto(s.thunk[T_FB]);
        if (ends) { Budget(); e.bto(s.exit); }
        else { fbExits.push_back({e.p, idx}); e.cbnz(0); }
    }

    // ---- memory ----
    void SnapSlow(Slow& sl, int thunk, int valReg);
    // EA in w1 -> value in w0/x0 (zero extended, host byte order), or in host register `dst` when given
    // (32 bits and less; the slow path moves its result there).
    void EmitRead(uint32_t size, int dst = 0, bool viaStack = false);
    // EA in w1, value in host register `v` (never w0/w1/w16/w17).
    void EmitWrite(uint32_t size, int v, bool viaStack = false);
    // Out-of-line exception exit for an inline helper call: taken when x1 != 0 after the call.
    void FailExit();
    // lmw / stmw: one TLB check for the whole range, then straight-line word moves. Anything else
    // (page crossing, miss, fault) runs the instruction in the interpreter.
    void MultiWord(uint32_t insn, uint32_t rd, uint32_t ra, int32_t simm, bool load);
    // psq_l / psq_lu / psq_st / psq_stu. The quantisation type lives in a GQR and is checked at run
    // time: plain floats (nearly every use) are moved inline, scaled integers go to the interpreter.
    bool Psq(uint32_t insn, bool load, bool update);
    // lswi / stswi: nb bytes to/from consecutive registers (wrapping r31 -> r0), big-endian, last
    // word zero-padded. One TLB check for the whole range; anything else goes to the interpreter.
    void StringWords(uint32_t insn, uint32_t rd, uint32_t ra, uint32_t nb, bool load);
    // dcbz / dcbz_l
    void Dcbz(uint32_t ra, uint32_t rb);
    // Guest timebase as of this instruction -> x16
    void TimeBase();
    // sc / rfi / mtmsr
    void MsrChange(uint32_t insn);
    void EaD(uint32_t ra, int32_t simm);
    void EaX(uint32_t ra, uint32_t rb);
    // After a successful access: gpr[ra] = EA for the update forms.
    void Update(uint32_t ra, bool indexed, uint32_t rb, int32_t simm);
    // Returns false when the form must go through the interpreter.
    bool Load(uint32_t rd, uint32_t ra, bool indexed, uint32_t rb, int32_t simm, uint32_t size, bool sext, bool update);
    bool Store(uint32_t rs, uint32_t ra, bool indexed, uint32_t rb, int32_t simm, uint32_t size, bool update);
    // FP load/store. kind: 0 = single, 1 = double, 2 = stfiwx
    bool FpLoad(uint32_t fd, uint32_t ra, bool indexed, uint32_t rb, int32_t simm, bool dbl, bool update);
    bool FpStore(uint32_t fs, uint32_t ra, bool indexed, uint32_t rb, int32_t simm, int kind, bool update);

    // ---- branches ----
    // kind: 0 = constant target, 1 = LR, 2 = CTR. Returns true when the block ends here.
    bool Branch(uint32_t bo, uint32_t bi, bool lk, int kind, uint32_t target);

    // ---- floating point ----
    uint32_t F0(uint32_t r) { return GOFF(fpr) + r * 8u; }
    uint32_t F1(uint32_t r) { return GOFF(ps1) + r * 8u; }
    void RoundSingle(int d) { e.fcvt_ds(d, d); e.fcvt_sd(d, d); }
    // xo5 arithmetic shared by opcodes 59/63 (one lane): inputs a=d0, b=d1, c=d2 -> d0
    bool FpArith(uint32_t xo5);
    static bool UsesB(uint32_t xo5) { return xo5 != 25; }
    static bool UsesC(uint32_t xo5) { return xo5 == 25 || xo5 >= 28; }

    bool Op59(uint32_t insn);

    bool Op63(uint32_t insn);

    // Paired singles: lane 0 in fpr[], lane 1 in ps1[].
    bool Op4(uint32_t insn);

    // ---- opcode 31 ----
    // Returns false when the instruction has no inline implementation.
    bool Op31(uint32_t insn);

    static bool IsTimed(uint32_t insn);

    // Emits one guest instruction. Returns true when the block ends with it.
    bool Insn(uint32_t insn);

    uint32_t* Run(uint32_t key);
};

} // namespace detail
} // namespace jit
} // namespace espresso
