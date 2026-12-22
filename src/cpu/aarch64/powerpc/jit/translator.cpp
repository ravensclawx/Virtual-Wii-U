#include "debug/switches.h"
#include "cpu/aarch64/powerpc/jit/compiler.h"

namespace espresso {
namespace jit {
namespace detail {

bool IsBatMappedCode(EspressoCore& c, uint32_t ea) {
    if (!(c.msr & MSR_IR)) return true;
    bool supervisor = (c.msr & MSR_PR) == 0;
    uint32_t numBats = (c.hid4 & (1u << 25)) ? 8u : 4u;
    for (uint32_t i = 0; i < numBats; i++) {
        uint32_t u = c.ibatU[i];
        if (!(supervisor ? (u & 2u) : (u & 1u))) continue;
        uint32_t mask = ~(((u >> 2) & 0x7FFu) << 17) & 0xFFFE0000u;
        if ((ea & mask) == (u & mask)) return true;
    }
    return false;
}

bool EndsBlock(uint32_t insn) {
    uint32_t op = insn >> 26;
    if (op == 18 || op == 17) return true;
    uint32_t bo = (insn >> 21) & 31u;
    if (op == 31) return ((insn >> 1) & 1023u) == 146u;
    if (op == 16) return (bo & 0x14u) == 0x14u;
    if (op == 19) {
        uint32_t xo = (insn >> 1) & 1023u;
        if (xo == 16) return (bo & 0x14u) == 0x14u;
        if (xo == 528) return (bo & 0x10u) != 0;
        if (xo == 50) return true;
    }
    return false;
}

// What sys_icache_invalidate() does (data barrier, "ic ivau" per 64-byte line with a barrier every 20
// lines as the system routine has for some processors, data barrier, instruction barrier), but for
// several ranges with one pair of barriers.
struct ICacheLines {
    bool any = false;
    uint32_t sinceBarrier = 0;
    void Add(const void* p, size_t bytes) {
        if (!bytes) return;
        if (!any) { __asm__ volatile("dsb ish"); any = true; }
        uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~uintptr_t(63);
        const uintptr_t e = reinterpret_cast<uintptr_t>(p) + bytes;
        for (; a < e; a += 64) {
            __asm__ volatile("ic ivau, %0" : : "r"(a));
            if (++sinceBarrier == 20) { __asm__ volatile("dsb ish"); sinceBarrier = 0; }
        }
    }
    void Done() {
        if (!any) return;
        __asm__ volatile("dsb ish");
        __asm__ volatile("isb");
    }
};

static uint32_t* CompileInner(EspressoCore& c);
uint64_t g_compileTicks = 0, g_compileCount = 0;

uint32_t* Compile(EspressoCore& c) {
    uint64_t t0 = mach_absolute_time();
    uint32_t* r = CompileInner(c);
    g_compileTicks += mach_absolute_time() - t0;
    g_compileCount++;
    return r;
}

inline bool NeedChunk() {
    return !S->hotEnd || size_t(S->hotEnd - S->cur) < kChunkFree || size_t(S->coldEnd - S->cold) < kChunkFree;
}

// Opens the next chunk (code memory must be writable).
// False when neither this arena nor a further one has room for another chunk.
inline bool ChunkAvailable() {
    uint32_t* at = S->hotEnd ? S->coldEnd : S->codeStart;
    return at + 2u * kChunkHalf <= S->arenaEnd || S->arena + 1u < kArenas;
}

void StartChunk() {
    uint32_t* at = S->hotEnd ? S->coldEnd : S->codeStart;
    const bool nextArena = at + 2u * kChunkHalf > S->arenaEnd;
    // Divide the chunk the way the code so far has divided: a fixed half and half left the smaller
    // side of every chunk partly empty, and the cache full (everything retranslated) that much sooner.
    if (S->hotEnd) {
        S->hotWords += uint64_t(S->cur - S->chunkStart);
        S->coldWords += uint64_t(S->cold - S->hotEnd);
    }
    size_t hot = kChunkHalf;
    if (S->hotWords + S->coldWords > 4u * kChunkHalf) {
        const double f = std::min(0.8, std::max(0.2, double(S->hotWords) / double(S->hotWords + S->coldWords) + 0.03));
        hot = size_t(f * double(2u * kChunkHalf));
    }
    if (nextArena) {
        EmitTrampolines(S->arena + 1u);
        sys_icache_invalidate(S->base + size_t(S->arena) * kArenaWords,
                              size_t(reinterpret_cast<uint8_t*>(S->codeStart) - reinterpret_cast<uint8_t*>(S->base + size_t(S->arena) * kArenaWords)));
        at = S->codeStart;
    }
    S->chunkStart = at;
    S->cur = at;
    S->hotEnd = at + hot;
    S->coldEnd = at + 2u * kChunkHalf;
    Emitter e;
    e.p = S->hotEnd;
    S->chunkMiss = e.p;
    e.str(0, 19, GOFF(pc));
    e.bto(S->exit);
    S->cold = e.p;
    sys_icache_invalidate(S->chunkMiss, 8);
}

// False: no room (or a forced flush) and the flush has to wait for the barrier.
static bool CompileGate() {
    // jit.stress=N (testing): every N blocks, behave as if the code cache were full, and every
    // 2N as if the address-space table were too; both are rare otherwise.
    static const uint64_t s_stress = debug::Value("jit.stress") ? std::strtoull(debug::Value("jit.stress"), nullptr, 0) : 0;
    static uint64_t s_stressNext = s_stress;
    const bool stressNow = s_stress && S->nBlocks >= s_stressNext;
    if (stressNow) {
        s_stressNext = S->nBlocks + s_stress;
        static const bool s_noSpaces = debug::Value("jit.stress.nospaces") != nullptr;
        if (((S->nBlocks / s_stress) & 1u) && S->parallel && !s_noSpaces) { S->resetSpaces = true; S->barrierWork.store(true); }
    }
    if ((NeedChunk() && !ChunkAvailable()) || stressNow) {
        S->flushWhy = stressNow ? "jit.stress" : "code cache full";
        if (S->parallel) { S->flushPending.store(true); S->barrierWork.store(true); return false; }
        DoFlush();
    }
    return true;
}

// What a translation needs from the core that wants it (false: the fetch faults or is not RAM).
static bool PrepareCompile(EspressoCore& c, State::Request& q) {
    uint32_t pc = c.pc, pa = 0;
    c.probeOnly = true;
    bool ok = c.Translate(pc, true, false, pa);
    c.probeOnly = false;
    if (!ok) return false;
    const uint8_t* page = c.GetBus().GetPpcPhysPtr(pa & ~0xFFFu, 0x1000u);
    if (!page) return false;
    q = {pc, pa, c.jitSegKey[pc >> 28], c.msr, page, IsBatMappedCode(c, pc), false, c.GetBus().CompatWindow()};
    return true;
}

// Translates the block as guest memory holds it now. On any thread, with the lock held.
static uint32_t* CompileBody(const State::Request& q) {
    const uint32_t pc = q.pc, pa = q.pa;
    const uint8_t* const page = q.page;
    const bool compat = q.compat;
    uint32_t insns[kMaxBlock];
    uint32_t n = 0;
    for (uint32_t off = pa & 0xFFFu; off < 0x1000u && n < kMaxBlock; off += 4u) {
        if (n > 0 && EspressoCore::IsHookPc(pc + n * 4u)) break;
        uint32_t raw;
        std::memcpy(&raw, page + off, 4);
        uint32_t word = __builtin_bswap32(raw);
        if (compat) {
            const auto it = S->codeLines.find(page + (off & ~31u));
            if (it != S->codeLines.end() && it->second.valid == 255)
                word = it->second.words[(off >> 2) & 7];
        }
        insns[n++] = word;
        if (EndsBlock(insns[n - 1u])) break;
    }

    const uint32_t key = q.key;
    pthread_jit_write_protect_np(0);
    if (NeedChunk()) StartChunk();
    uint32_t* const coldStart = S->cold;
    Compiler k(*S, pc, n, insns, (q.msr & MSR_FP) != 0);
    uint32_t* entry = k.Run(key);
    uint32_t* end = k.e.p;
    S->cur = end;
    {   // jit.disasm=file (diagnosis): the words of 60 translated blocks starting at block number
        // jit.disasm.from, guest and host, for reading with a disassembler.
        static const char* s_path = debug::Value("jit.disasm");
        if (__builtin_expect(s_path != nullptr, 0)) {
            static const uint64_t s_from = debug::Value("jit.disasm.from") ? std::strtoull(debug::Value("jit.disasm.from"), nullptr, 0) : 200000u;
            static FILE* s_f = nullptr;
            if (S->nBlocks >= s_from && S->nBlocks < s_from + 60u) {
                if (!s_f) s_f = std::fopen(s_path, "w");
                if (s_f) {
                    std::fprintf(s_f, "B %08x %u msr %08x\nG", pc, n, q.msr);
                    for (uint32_t i = 0; i < n; i++) std::fprintf(s_f, " %08x", insns[i]);
                    std::fprintf(s_f, "\nH %p", (void*)entry);
                    for (uint32_t* w = entry; w < end; w++) std::fprintf(s_f, " %08x", *w);
                    std::fprintf(s_f, "\nC %p", (void*)coldStart);
                    for (uint32_t* w = coldStart; w < S->cold; w++) std::fprintf(s_f, " %08x", *w);
                    std::fprintf(s_f, "\n");
                    std::fflush(s_f);
                }
            }
        }
    }
    // The new code is made visible to the instruction caches before anything can lead to it: a core
    // on another host thread may follow a jump patched below the moment it is written, and after a
    // flush these addresses still hold the previous generation's code in the caches.
    {
        ICacheLines fresh;
        fresh.Add(entry, size_t(reinterpret_cast<uint8_t*>(end) - reinterpret_cast<uint8_t*>(entry)));
        fresh.Add(coldStart, size_t(reinterpret_cast<uint8_t*>(S->cold) - reinterpret_cast<uint8_t*>(coldStart)));
        fresh.Done();
    }
    S->blocks[Key64(pc, key)] = entry;
    // Jumps in older blocks that were waiting for this one (each a single branch replaced by another,
    // which a core may execute while it changes).
    auto range = S->pending.equal_range(Key64(pc, key));
    ICacheLines flush;
    for (auto it = range.first; it != range.second; ++it) {
        if (!BranchReaches(it->second, entry)) continue; // stays on its lookup stub
        PatchB(it->second, entry);
        flush.Add(it->second, 4);
    }
    S->pending.erase(range.first, range.second);
    pthread_jit_write_protect_np(1);
    flush.Done();

    // Blocks stop at page boundaries but may span several cache lines.
    {
        const uint32_t bit = uint32_t((reinterpret_cast<uintptr_t>(page) >> 12) & (State::kCodePageBits - 1u));
        const uint64_t mask = 1ull << (bit & 63u);
        const uint64_t prev = S->codePageBits[bit >> 6].fetch_or(mask, std::memory_order_release);
        if (!compat && (prev & mask) == 0) {
            if (S->parallel) {
                S->dropWriteTlbs = true;
                S->barrierWork.store(true);
            } else {
                for (auto& m : S->ctx) {
                    for (auto& kv : m) {
                        for (uint32_t i = 0; i < kTlbSize; i++) kv.second[i].wtag = kNoPage;
                    }
                }
            }
        }
    }
    for (uint32_t i = 0; i < n;) {
        // The same backing RAM can also appear at multiple physical addresses.
        const auto* bytes = page + (((pa & 4095u) + i * 4) & ~31u);
        auto& line = S->codeLines[bytes];
        // In Wii mode a loader can clear the data backing its own
        // instructions. Fetch the entire line, including branch targets
        // beyond this block. icbi and HID0 flash invalidation retire it.
        if (compat && !line.valid) {
            for (unsigned w = 0; w < 8; ++w) {
                uint32_t raw;
                std::memcpy(&raw, bytes + 4*w, 4);
                line.words[w] = __builtin_bswap32(raw);
            }
            line.valid = 255;
        }
        line.users.push_back({Key64(pc, key), entry, k.exitStub});
        unsigned j = ((pa >> 2) + i) & 7;
        for (; j < 8 && i < n; ++j, ++i) {
            // Overlapping translations may have observed different versions
            // before icbi. Never let the newer one hide a stale direct link.
            if ((line.valid & (1u << j)) && line.words[j] != insns[i]) line.mixed = true;
            line.words[j] = insns[i];
            line.valid |= 1u << j;
        }
    }
    if (!q.bat) SetBit(S->htabEaBits, pc >> 12);
    S->nBlocks++;
    S->nInsns += n;
    return entry;
}

static uint32_t* CompileInner(EspressoCore& c) {
    if (!CompileGate()) return nullptr;
    State::Request q;
    if (!PrepareCompile(c, q)) return nullptr;
    uint32_t* entry = CompileBody(q);
    if (S->parallel && S->dropWriteTlbs && c.jitTlb && c.jitGen == S->gen) {
        auto* t = static_cast<TlbEntry*>(c.jitTlb);
        for (uint32_t i = 0; i < kTlbSize; i++) t[i].wtag = kNoPage;
    }
    return entry;
}

static bool Ahead() { static const bool on = !(debug::Value("jit.ahead") && debug::Value("jit.ahead")[0] == '0'); return on; }

// The translation thread: takes requests one at a time, each under the lock like a core would.
static void TranslatorMain() {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    uint32_t spins = 0;
    for (;;) {
        if (S->nQueued.load() == 0) {
            if (++spins < 20000u) { __asm__ volatile("yield"); continue; }
            S->xlatSleeping.store(true);
            if (S->nQueued.load() == 0) dispatch_semaphore_wait(S->xlatWake, DISPATCH_TIME_FOREVER);
            S->xlatSleeping.store(false);
            spins = 0;
            continue;
        }
        spins = 0;
        while (S->lockWaiters.load(std::memory_order_relaxed) > 0) __asm__ volatile("yield"); // cores first
        os_unfair_lock_lock(&S->lock);
        if (!S->queue.empty()) {
            const State::Request q = S->queue.front();
            S->queue.pop_front();
            S->nQueued.fetch_sub(1);
            S->queued.erase(Key64(q.pc, q.key));
            if (!S->flushPending.load() && !S->blocks.count(Key64(q.pc, q.key)) && CompileGate()) {
                const uint64_t t0 = mach_absolute_time();
                CompileBody(q);
                g_compileTicks += mach_absolute_time() - t0;
                g_compileCount++;
                S->nAsync++;
                // A block that was asked for has run several times: where it goes next within its
                // page will very likely run too. Translating those now spares the core interpreting
                // them first. (One step only: blocks translated ahead do not pull in more.)
                if (!q.ahead && Ahead()) {
                    for (const auto& l : Compiler::links) {
                        if ((l.target ^ q.pc) >> 12 || EspressoCore::IsHookPc(l.target)) continue;
                        const uint64_t k64 = Key64(l.target, q.key);
                        if (S->blocks.count(k64) || S->queued.count(k64)) continue;
                        State::Request a = q;
                        a.pc = l.target;
                        a.pa = (q.pa & ~0xFFFu) | (l.target & 0xFFFu);
                        a.ahead = true;
                        S->queue.push_back(a);
                        S->queued.insert(k64);
                        S->nQueued.fetch_add(1);
                        S->nAhead++;
                    }
                }
            }
        }
        os_unfair_lock_unlock(&S->lock);
    }
}

// With the lock held: asks the translation thread for the block at the core's pc.
void RequestCompile(EspressoCore& c, uint64_t k64) {
    State::Request q;
    if (!PrepareCompile(c, q)) return; // the interpreter takes the fault
    if (!S->asyncStarted) {
        S->asyncStarted = true;
        S->xlatWake = dispatch_semaphore_create(0);
        std::thread(TranslatorMain).detach();
    }
    S->queue.push_back(q);
    S->queued.insert(k64);
    S->nQueued.fetch_add(1);
    if (S->xlatSleeping.load()) dispatch_semaphore_signal(S->xlatWake);
}

} // namespace detail
} // namespace jit
} // namespace espresso
