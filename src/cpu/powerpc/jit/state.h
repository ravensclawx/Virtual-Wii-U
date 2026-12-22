// Espresso (PowerPC) -> x86-64 dynamic recompiler: shared state.
//
// Design (carried over from the arm64 translator at the tag macos-final; the code it emits is new)
//  - Guest code is compiled one extended basic block at a time (straight-line code up to an
//    unconditional branch, the end of the 4 KiB page, or kMaxBlock instructions).
//  - Blocks are keyed by (pc, segment mapping id, MSR IR/PR/FP). The id interns what decides the
//    instruction mapping of the block's own 256 MiB segment: its segment register, the BATs that
//    lie in it, HID4's BAT-count bit and SDR1. Two processes that map different code at the same
//    effective address never share a block, while address spaces that differ only in other
//    segments do. Direct jumps are linked only within a segment; a jump into another segment
//    looks its target up under that segment's key.
//  - Guest registers live in the EspressoCore structure (rbx points at gpr[0]). Within a block, the
//    GPRs, CR, XER, LR and CTR it uses most are kept in six host registers and its FPRs in ten xmm
//    registers (both lanes of a paired single in one), loaded before first use and written back on
//    every way out and around every call (compiler.cpp, "register cache"); the rest are memory
//    operands.
//  - A conditional branch forward within the block jumps there; one back to the block's start loops
//    inside the block while the budget lasts.
//  - Loads and stores go through an inline direct-mapped TLB that yields a host pointer; misses,
//    MMIO, page crossings and faults take an out-of-line call into the interpreter's accessors.
//  - Block exits to constant targets are patched to jump straight to the target block.
//  - Instructions without an inline implementation call the interpreter for that one instruction.
//
// Host registers in generated code
//    rbx  &core->gpr[0]           rbp (ebp)  remaining instruction budget - 1     (callee-saved:
//    r12  current data TLB        r13  pc -> block lookup table of this core       they survive
//    r14  &reservation mask       r15  effective address of a load or store        calls into C++)
//    rsi rdi r8-r11: the register cache's words   xmm6-xmm15: its FPRs
//    rax rcx rdx, xmm0-5: scratch
// The cache's registers are written back before a call and loaded again after it, so the C
// convention need not keep them. rsi, rdi and xmm6-xmm15 are callee-saved on Windows: the entry
// trampoline saves them for its caller.
#pragma once
#include "cpu/powerpc/jit.h"
#include "cpu/powerpc/cpu.h"
#include "console/memory.h"
#include "console/latte/latte.h"
#include "host/platform.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace espresso {
namespace jit {
namespace detail {

#define GOFF(f) (int32_t(offsetof(EspressoCore, f)) - int32_t(offsetof(EspressoCore, gpr)))

constexpr size_t   kCodeSize   = size_t(512) << 20;
constexpr size_t   kBlockRoom  = size_t(256) << 10; // the most one block may need
constexpr uint32_t kFastBits   = 16;
constexpr uint32_t kTlbSize    = 1024;
constexpr uint32_t kMaxBlock   = 64;
constexpr uint32_t kMaxSpaces  = 4000;
constexpr uint32_t kWarmBits   = 17;

struct FastEntry { uint32_t pc; uint32_t key; void* fn; };
// rtag/wtag: the page number (address >> 12) the entry answers for reads/writes, or kNoPage.
constexpr uint32_t kNoPage = 0xFFFFFFFFu;
struct TlbEntry  { uint32_t rtag; uint32_t wtag; uint64_t radd; uint64_t wadd; uint64_t pad; };
static_assert(sizeof(FastEntry) == 16 && sizeof(TlbEntry) == 32);
inline void FreeTlb(TlbEntry* t) { std::free(t - 1); } // (allocated with a header entry in front, see TlbSeen)

struct State {
    uint8_t* base = nullptr;
    uint8_t* codeStart = nullptr; // first block (after the trampolines)
    uint8_t* cur = nullptr;       // where the next block goes
    uint8_t* limit = nullptr;
    int32_t (*enter)(void* gprBase, void* fn, int32_t budgetMinus1) = nullptr;
    uint8_t* exit = nullptr;        // return to C++; core->pc is already valid
    uint8_t* exitStorePc = nullptr; // eax = pc
    uint8_t* dispatch = nullptr;    // eax = pc: jump to its block if it is compiled
    bool fma = false;               // the host has FMA3 (the multiply-adds are inline)
    bool regCache = true;           // guest registers in host registers within a block (off: jit.nocache)
    FastEntry* fast[3]{};           // one lookup table per core: generated code reads its own without a lock
    // The cores may run on separate host threads (jit::SetParallel). Everything below that is shared
    // (the block and line tables, the code cache, the address-space tables) is then only touched
    // with `lock` held, and whatever would change or free something another core may be using right
    // now (retiring translations, flushing the cache, dropping the data TLBs) is left for
    // jit::Barrier(), which the main loop calls between rounds when no core is running.
    host::UnfairLock lock;
    bool parallel = false;
    std::atomic<bool> barrierWork{false};
    std::vector<const uint8_t*> retireLines; // code lines whose translations Barrier() retires
    bool resetSpaces = false;
    bool dropWriteTlbs = false;
    std::unordered_map<uint64_t, uint8_t*> blocks;
    std::unordered_multimap<uint64_t, uint8_t*> pending; // unresolved exit jumps (their rel32 fields) by target
    // Physical lines are shared by all cores and instruction mappings.
    struct Translation {
        uint64_t key;
        uint8_t* entry;
        uint8_t* exitStub;
    };
    struct CodeLine {
        std::vector<Translation> users;
        uint32_t words[8]{};
        unsigned valid = 0;
        bool mixed = false;
    };
    std::unordered_map<const uint8_t*, CodeLine> codeLines;
    // Lock-free bloom bitmap of host 4 KB pages that contain at least one translated block,
    // so icbi on non-code pages returns without taking the lock.
    static constexpr uint32_t kCodePageBits = 1u << 19;
    std::array<std::atomic<uint64_t>, kCodePageBits / 64u> codePageBits{};
    std::future<void> retiring;
    uint64_t icbiHits = 0, icbiChanges = 0;
    std::vector<uint64_t> htabEaBits;  // effective pages whose code mapping came from the page table
    std::vector<std::array<uint32_t, 50>> spaces;
    std::unordered_multimap<uint64_t, uint32_t> spaceByHash;
    // Instruction mappings of single segments: segment register, HID4 SBE, SDR1, and the (upper,
    // lower) pairs of the eight instruction BATs that lie in the segment (zero when elsewhere).
    std::vector<std::array<uint32_t, 19>> segs;
    std::unordered_multimap<uint64_t, uint32_t> segByHash;
    std::unordered_map<uint32_t, TlbEntry*> ctx[3];
    uint32_t   ctxCacheKey[3][16];
    // tlbie reaches every data TLB of the core. There can be thousands (one or two per address
    // space seen), so only the one in use is changed at once; the others catch up from this log
    // when they are next selected (TlbSeen: how far a table has got).
    std::vector<uint32_t> tlbieLog[3];
    uint64_t tlbieBase[3]{};
    TlbEntry*  ctxCachePtr[3][16]{};
    uint32_t   tbDiv = 1;
    uint32_t gen = 1;
    std::atomic<bool> flushPending{false};
    bool ok = false;
    bool stats = false;
    // Blocks seen but not translated yet: how many times each was interpreted (direct-mapped; a
    // collision only restarts a count).
    struct WarmSlotT { uint32_t pc, key, n; };
    WarmSlotT* warm[3]{};
    uint32_t warmRuns = 0;   // 0: translate at first sight
    uint64_t nWarmInsns = 0;
    const char* flushWhy = "address-space table full";
    uint64_t nBlocks = 0, nFlushes = 0, nInsns = 0, nRefresh = 0, nCompileFail = 0, nSpaceResets = 0;
    uint64_t runNanos = 0, runInsns = 0;
    std::vector<uint64_t> fbHist;
};
extern State* S;

struct Locked {
    Locked() {
        if (S->lock.try_lock()) return;
        for (int i = 0; i < 3000; i++) {
            host::CpuRelax();
            if (S->lock.try_lock()) return;
        }
        S->lock.lock();
    }
    ~Locked() { S->lock.unlock(); }
};

inline uint64_t Key64(uint32_t pc, uint32_t key) { return (uint64_t(key) << 32) | pc; }
inline bool TestBit(const std::vector<uint64_t>& v, uint32_t i) { return (v[i >> 6] >> (i & 63u)) & 1u; }
inline void SetBit(std::vector<uint64_t>& v, uint32_t i) { v[i >> 6] |= 1ull << (i & 63u); }

inline uint32_t PpcMask(uint32_t mb, uint32_t me) {
    uint32_t m1 = 0xFFFFFFFFu >> mb;
    uint32_t m2 = 0xFFFFFFFFu << (31u - me);
    return (mb <= me) ? (m1 & m2) : (m1 | m2);
}

// A jmp rel32 whose field is at `field`: point it at `target`. Fields are 4-byte aligned, so the store
// is atomic and a core running the jump sees the old target or the new one.
inline void PatchRel32(uint8_t* field, const uint8_t* target) {
    const int32_t rel = int32_t(target - (field + 4));
    __atomic_store_n(reinterpret_cast<int32_t*>(field), rel, __ATOMIC_RELEASE);
}

// Runtime helpers called from generated code (helpers.cpp). They return the value read (when there
// is one) and set core->jitFail when the access raised an exception (core->pc is then the vector).
template <int N> uint64_t SlowRead(EspressoCore* c, uint32_t ea, uint32_t pc);
template <int N> uint64_t SlowWrite(EspressoCore* c, uint32_t ea, uint32_t pc, uint64_t val);
uint32_t Fallback(EspressoCore* c, uint32_t insn, uint32_t pc);
uint32_t FallbackTimed(EspressoCore* c, uint32_t insn, uint32_t pc, int32_t remaining);
uint32_t FallbackMsr(EspressoCore* c, uint32_t insn, uint32_t pc);
uint64_t Lwarx(EspressoCore* c, uint32_t ea, uint32_t pc);
uint64_t PsqSlow(EspressoCore* c, uint32_t ea, uint32_t pc, uint64_t insn);
uint64_t Stwcx(EspressoCore* c, uint32_t ea, uint32_t pc, uint64_t val);
uint64_t Dcbz(EspressoCore* c, uint32_t ea, uint32_t pc);
uint32_t SprOffset(uint32_t spr, bool write);

// The guest registers one instruction reads and writes (compiler.cpp): words read and written (bits
// 0-31 the GPRs, then CR, XER, LR, CTR), FPRs read, FPRs whose ps0 alone is written, FPRs whose two
// lanes are written. `known` is false for instructions the table does not cover (they may touch any
// register).
constexpr uint32_t kWordCr = 32, kWordXer = 33, kWordLr = 34, kWordCtr = 35, kWords = 36;
struct RegUse { uint64_t gr = 0, gw = 0; uint32_t fr = 0, fp = 0, ff = 0; bool known = true; };
RegUse Uses(uint32_t insn);

// Code cache, address spaces, invalidation (cache.cpp)
bool Init();
void DoFlush();
uint32_t InternSpace(EspressoCore& c);
void Refresh(EspressoCore& c);
void RetireLine(std::unordered_map<const uint8_t*, State::CodeLine>::iterator it);

// Compile pipeline (translator.cpp); the block compiler (compiler.cpp)
extern uint64_t g_compileNanos, g_compileCount;
uint8_t* Compile(EspressoCore& c);
// Emits the block of `n` instructions at pc into S->cur; returns its entry and, through exitStub,
// the stub a retired block's entry is pointed at.
uint8_t* CompileBlock(uint32_t pc, uint32_t n, const uint32_t* insns, bool fpOn, uint32_t key, uint8_t*& exitStub, uint8_t*& end);
// Emits the entry, exit and dispatch trampolines at S->base (cache.cpp calls it once).
void EmitTrampolines();

} // namespace detail
} // namespace jit
} // namespace espresso
