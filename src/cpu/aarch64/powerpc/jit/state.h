// Espresso (PowerPC) -> AArch64 dynamic recompiler.
//
// Design
//  - Guest code is compiled one extended basic block at a time (straight-line code up to an
//    unconditional branch, the end of the 4 KiB page, or kMaxBlock instructions).
//  - Blocks are keyed by (pc, segment mapping id, MSR IR/PR/FP). The id interns what decides the
//    instruction mapping of the block's own 256 MiB segment: its segment register, the BATs that
//    lie in it, HID4's BAT-count bit and SDR1. Two processes that map different code at the same
//    effective address never share a block, while address spaces that differ only in other
//    segments do. Direct jumps are linked only within a segment; a jump into another segment
//    looks its target up under that segment's key.
//  - Guest GPRs, LR, CTR, CR and XER are cached in host registers inside a block and written back
//    at every exit. Everything else lives in the EspressoCore structure (x19 points at gpr[0]).
//  - Loads and stores go through an inline direct-mapped TLB that yields a host pointer; misses,
//    MMIO, page crossings and faults take an out-of-line call into the interpreter's accessors.
//  - Block exits to constant targets are patched to jump straight to the target block.
//  - Instructions without an inline implementation call the interpreter for that one instruction.
//
// Host register use inside generated code
//    x19  &core->gpr[0]        x20  remaining instruction budget - 1
//    x21  current data TLB     x22-x28, x9-x15  guest register cache
//    x6   &block keys by segment   x7  &reservation mask   x8  pc -> block lookup table
//    x4, x5  the stack page: x5 = guest address of the writable page last reached through r1 (or
//            kNoStackPage), x4 = what to add to a guest address in it to get the host address
//    x0-x3, x16, x17, d0-d5   scratch
//
// Code layout
//    The cache is a row of chunks, each a hot half followed by a cold half. Straight-line block
//    bodies fill the hot half; everything that rarely runs (TLB-miss calls, exception exits,
//    unresolved-link stubs) goes to the cold half, within conditional-branch reach of its block.
//    Executed code therefore stays dense in the host's instruction cache and TLB.
#pragma once
#include "cpu/powerpc/jit.h"
#include "cpu/powerpc/cpu.h"
#include "cpu/aarch64/a64_emit.h"
#include "console/memory.h"
#include "console/latte/latte.h"
#include <mach/mach_time.h>
#include <sys/mman.h>
#include <pthread.h>
#include <libkern/OSCacheControl.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <string>
#include <unordered_map>
#include <optional>
#include <os/lock.h>
#include <dispatch/dispatch.h>
#include <unordered_set>
#include <atomic>
#include <thread>
#include <utility>
#include <deque>
#include <vector>

namespace espresso {
namespace jit {

using namespace a64;

namespace detail {

#define GOFF(f) (uint32_t(offsetof(EspressoCore, f)) - uint32_t(offsetof(EspressoCore, gpr)))

// The code cache is a row of arenas. Calls and jumps from a block to the trampolines reach +-128 MiB,
// so every arena starts with its own copy of them; a jump between blocks further apart than that goes
// through the lookup table instead of being patched in.
constexpr size_t   kArenaWords = (120u << 20) / 4u;
constexpr uint32_t kArenas     = 4;
constexpr size_t   kCodeSize   = kArenas * kArenaWords * 4u;
constexpr size_t   kCodeGuard = 256u << 10;
constexpr uint32_t kFastBits  = 16;
constexpr uint32_t kTlbSize   = 1024;
constexpr uint32_t kMaxBlock  = 64;
constexpr uint32_t kMaxSpaces = 4000;
constexpr size_t   kChunkHalf = (448u << 10) / 4u; // words per half: hot + cold stay inside b.cond range (1 MiB)
constexpr size_t   kChunkFree = (48u << 10) / 4u;  // room one block may need in either half

struct FastEntry { uint32_t pc; uint32_t key; void* fn; };
constexpr uint32_t kWarmBits = 17;
inline bool BranchReaches(const uint32_t* site, const uint32_t* target) {
    const ptrdiff_t d = target - site;
    return d >= -(ptrdiff_t(1) << 25) && d < (ptrdiff_t(1) << 25);
}
// rtag/wtag: the page number (address >> 12) the entry answers for reads/writes, or kNoPage.
constexpr uint32_t kNoPage = 0xFFFFFFFFu;
// x5 when no stack page is held: no 32-bit address is within a page of it. Every return from C++
// leaves this (the thunks set it), because that is where a mapping can change.
constexpr uint32_t kMovNoStackPage = 0xD2C00025u; // movz x5, #1, lsl #32
struct TlbEntry  { uint32_t rtag; uint32_t wtag; uint64_t radd; uint64_t wadd; uint64_t pad; };
static_assert(sizeof(FastEntry) == 16 && sizeof(TlbEntry) == 32);
inline void FreeTlb(TlbEntry* t) { std::free(t - 1); } // (allocated with a header entry in front, see TlbSeen)

enum { G_LR = 32, G_CTR, G_CR, G_XER, G_NUM };
enum { T_R8, T_R16, T_R32, T_R64, T_W8, T_W16, T_W32, T_W64, T_FB, T_FBT, T_FBM, T_LWARX, T_STWCX, T_DCBZ, T_PSQ, T_NUM };

inline uint32_t GuestOff(int g) {
    if (g < 32) return uint32_t(g) * 4u;
    switch (g) {
    case G_LR:  return GOFF(lr);
    case G_CTR: return GOFF(ctr);
    case G_CR:  return GOFF(cr);
    default:    return GOFF(xer);
    }
}

const int kPool[] = {22, 23, 24, 25, 26, 27, 28, 9, 10, 11, 12, 13, 14, 15};

struct State {
    uint32_t* base = nullptr;
    uint32_t* codeStart = nullptr; // first block (after the trampolines)
    uint32_t* cur = nullptr;       // next hot word
    uint32_t* hotEnd = nullptr;    // end of the current chunk's hot half (null: no chunk yet)
    uint32_t* chunkStart = nullptr;
    uint32_t arena = 0;            // arena the current chunk is in
    uint32_t* arenaEnd = nullptr;
    uint64_t hotWords = 0, coldWords = 0; // used in all closed chunks so far (kept across flushes)
    uint32_t* cold = nullptr;      // next cold word
    uint32_t* coldEnd = nullptr;
    uint32_t* chunkMiss = nullptr; // this chunk's copy of exitStorePc (reachable by b.cond)
    uint32_t* limit = nullptr;
    int32_t (*enter)(void* gprBase, void* fn, int32_t budgetMinus1) = nullptr;
    uint32_t* exit = nullptr;        // return to C++; core->pc is already valid
    uint32_t* exitStorePc = nullptr; // w0 = pc
    uint32_t* dispatch = nullptr;    // w0 = pc: jump to its block if it is compiled
    uint32_t* thunk[T_NUM]{};
    FastEntry* fast[3]{};            // one lookup table per core: generated code reads its own without a lock
    // The cores may run on separate host threads (jit::SetParallel). Everything below that is shared
    // (the block and line tables, the code arenas, the address-space tables) is then only touched
    // with `lock` held, and whatever would change or free something another core may be using right
    // now (retiring translations, flushing the cache, dropping the data TLBs) is left for
    // jit::Barrier(), which the main loop calls between rounds when no core is running.
    os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    std::atomic<int> lockWaiters{0};      // threads blocked on the lock (the translation thread makes way for them)
    // Translation on its own host thread (parallel mode): a core that meets a warm block asks for it
    // and goes on interpreting it until the translation is there.
    struct Request { uint32_t pc, pa, key, msr; const uint8_t* page; bool bat; bool ahead = false; bool compat = false; };
    uint64_t nAhead = 0;
    bool async = false;
    bool asyncStarted = false;
    std::deque<Request> queue;                 // under lock
    std::unordered_set<uint64_t> queued;       // keys in the queue, under lock
    std::atomic<uint32_t> nQueued{0};
    std::atomic<bool> xlatSleeping{false};
    dispatch_semaphore_t xlatWake = nullptr;
    uint64_t nAsync = 0;
    bool parallel = false;
    std::atomic<bool> barrierWork{false};
    std::vector<const uint8_t*> retireLines; // code lines whose translations Barrier() retires
    bool resetSpaces = false;
    bool dropWriteTlbs = false;
    std::unordered_map<uint64_t, uint32_t*> blocks;
    std::unordered_multimap<uint64_t, uint32_t*> pending; // unresolved exit jumps by target
    // Physical lines are shared by all cores and instruction mappings.
    struct Translation {
        uint64_t key;
        uint32_t* entry;
        uint32_t* exitStub;
    };
    struct CodeLine {
        std::vector<Translation> users;
        uint32_t words[8]{};
        unsigned valid = 0;
        bool mixed = false;
    };
    std::unordered_map<const uint8_t*, CodeLine> codeLines;
    // Lock-free bloom bitmap of host 4 KB pages that contain at least one translated block,
    // so icbi on non-code pages returns without taking S->lock.
    static constexpr uint32_t kCodePageBits = 1u << 19; // 524,288 bits = 64 KiB
    std::array<std::atomic<uint64_t>, kCodePageBits / 64u> codePageBits{};
    // Destruction can touch hundreds of thousands of hash nodes. Keep
    // at most one retired generation, without access to executable memory.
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
    bool countRuns = false;
    // Blocks seen but not translated yet: how many times each was interpreted (direct-mapped; a
    // collision only restarts a count).
    struct WarmSlotT { uint32_t pc, key, n; };
    WarmSlotT* warm[3]{};
    uint32_t warmRuns = 0;   // 0: translate at first sight
    uint64_t nWarmInsns = 0;
    std::deque<uint32_t> runCounts;
    const char* flushWhy = "address-space table full";
    std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> pcHist; // (core, entry pc) -> (instructions, entries)
    uint64_t nBlocks = 0, nFlushes = 0, nInsns = 0, nRefresh = 0, nCompileFail = 0, nSpaceResets = 0;
    uint64_t runTicks = 0, runInsns = 0;
    std::vector<uint64_t> fbHist;
};
extern State* S;

struct Locked {
    Locked() {
        if (os_unfair_lock_trylock(&S->lock)) return;
        S->lockWaiters.fetch_add(1);
        // The holder is usually the translation thread, for a microsecond or two: waiting for it
        // in the kernel would cost several times that.
        for (int i = 0; i < 3000; i++) {
            __asm__ volatile("yield");
            if (os_unfair_lock_trylock(&S->lock)) { S->lockWaiters.fetch_sub(1); return; }
        }
        os_unfair_lock_lock(&S->lock);
        S->lockWaiters.fetch_sub(1);
    }
    ~Locked() { os_unfair_lock_unlock(&S->lock); }
};

inline uint64_t Key64(uint32_t pc, uint32_t key) { return (uint64_t(key) << 32) | pc; }
inline bool TestBit(const std::vector<uint64_t>& v, uint32_t i) { return (v[i >> 6] >> (i & 63u)) & 1u; }
inline void SetBit(std::vector<uint64_t>& v, uint32_t i) { v[i >> 6] |= 1ull << (i & 63u); }

inline uint32_t PpcMask(uint32_t mb, uint32_t me) {
    uint32_t m1 = 0xFFFFFFFFu >> mb;
    uint32_t m2 = 0xFFFFFFFFu << (31u - me);
    return (mb <= me) ? (m1 & m2) : (m1 | m2);
}

// Runtime helpers called from generated code (helpers.cpp)
struct Ret2 { uint64_t v; uint64_t fail; };
template <int N> Ret2 SlowRead(EspressoCore* c, uint32_t ea, uint32_t pc);
template <int N> Ret2 SlowWrite(EspressoCore* c, uint32_t ea, uint32_t pc, uint64_t val);
uint32_t Fallback(EspressoCore* c, uint32_t insn, uint32_t pc);
uint32_t FallbackTimed(EspressoCore* c, uint32_t insn, uint32_t pc, int32_t remaining);
uint32_t FallbackMsr(EspressoCore* c, uint32_t insn, uint32_t pc);
Ret2 Lwarx(EspressoCore* c, uint32_t ea, uint32_t pc);
Ret2 PsqSlow(EspressoCore* c, uint32_t ea, uint32_t pc, uint64_t insn);
Ret2 Stwcx(EspressoCore* c, uint32_t ea, uint32_t pc, uint64_t val);
Ret2 Dcbz(EspressoCore* c, uint32_t ea, uint32_t pc);
uint32_t SprOffset(uint32_t spr, bool write);

// Code cache, address spaces, invalidation (cache.cpp)
void EmitTrampolines(uint32_t arena);
bool Init();
void DoFlush();
uint32_t InternSpace(EspressoCore& c);
void Refresh(EspressoCore& c);
void RetireLine(std::unordered_map<const uint8_t*, State::CodeLine>::iterator it);

// Compile pipeline and translation thread (translator.cpp)
extern uint64_t g_compileTicks, g_compileCount;
uint32_t* Compile(EspressoCore& c);
void RequestCompile(EspressoCore& c, uint64_t k64);

} // namespace detail
} // namespace jit
} // namespace espresso
