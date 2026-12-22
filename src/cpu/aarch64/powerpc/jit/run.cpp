#include "console/memory.h"
#include "debug/switches.h"
#include "cpu/aarch64/powerpc/jit/state.h"

namespace espresso {
namespace jit {

using namespace detail;

// ---------------------------------------------------------------------------------------------
// Public interface
// ---------------------------------------------------------------------------------------------
bool Enabled() {
    static const bool s_ok = Init();
    return s_ok;
}

void SetWarmRuns(uint32_t runs) {
    if (!Enabled()) return;
    if (const char* e = debug::Value("jit.warm")) runs = uint32_t(std::strtoul(e, nullptr, 0));
    if (runs && !S->warm[0]) {
        for (auto& w : S->warm) {
            w = static_cast<State::WarmSlotT*>(std::malloc(sizeof(State::WarmSlotT) << kWarmBits));
            std::memset(w, 0xFF, sizeof(State::WarmSlotT) << kWarmBits);
        }
    }
    S->warmRuns = runs;
}

static uint32_t RunInner(EspressoCore& c, uint32_t budget);

uint32_t Run(EspressoCore& c, uint32_t budget) {
    if (__builtin_expect(!S->stats, 1)) return RunInner(c, budget);
    uint64_t t0 = mach_absolute_time();
    uint32_t n = RunInner(c, budget);
    S->runTicks += mach_absolute_time() - t0;
    S->runInsns += n;
    return n;
}

static uint32_t RunInner(EspressoCore& c, uint32_t budget) {
    if (c.halted) return 0;
    int32_t remaining = int32_t(budget);
    auto& hw = c.GetBus().HW();
    const uint32_t coreId = c.CoreId();
    bool first = true;
    while (remaining > 0 && !c.halted) {
        if (EspressoCore::IsHookPc(c.pc)) break;
        if (!first && (c.msr & MSR_EE) != 0 && (c.decPending || c.iciPending || hw.HasPpcPendingIRQ(coreId))) break;
        first = false;
        if (__builtin_expect(S->parallel, 0)) {
            // Work that has to wait until no core is running: this core's slice ends here.
            if (S->barrierWork.load(std::memory_order_relaxed) || S->flushPending.load(std::memory_order_relaxed)) { S->barrierWork.store(true); break; }
        } else if (__builtin_expect(S->flushPending.load(std::memory_order_relaxed), 0)) DoFlush();
        if (c.jitSeenEpoch != c.mmuEpoch || c.jitSeenMsr != c.msr || c.jitGen != S->gen) Refresh(c);
        FastEntry& fe = S->fast[coreId % 3u][(c.pc >> 2) & ((1u << kFastBits) - 1u)];
        void* fn;
        const uint32_t key = c.jitSegKey[c.pc >> 28];
        if (fe.pc == c.pc && fe.key == key) {
            fn = fe.fn;
        } else {
            uint32_t* blk = nullptr;
            const bool async = S->async && S->warmRuns && !c.GetBus().CompatWindow();
            bool interpret = false;
            if (async) {
                // The translation thread may hold the lock for a whole block: never wait for it here.
                // Without the lock (or without a translation yet) the block is interpreted once more.
                State::WarmSlotT& w = S->warm[coreId % 3u][(uint32_t(c.pc >> 2) * 0x9E3779B1u ^ key * 0x85EBCA6Bu) >> (32u - kWarmBits)];
                if (os_unfair_lock_trylock(&S->lock)) {
                    const uint64_t k64 = Key64(c.pc, key);
                    auto it = S->blocks.find(k64);
                    if (it != S->blocks.end()) blk = it->second;
                    else if (w.pc == c.pc && w.key == key && w.n >= S->warmRuns && !S->flushPending.load(std::memory_order_relaxed) &&
                             !S->queued.count(k64)) RequestCompile(c, k64);
                    os_unfair_lock_unlock(&S->lock);
                }
                if (!blk) {
                    if (w.pc != c.pc || w.key != key) { w.pc = c.pc; w.key = key; w.n = 0; }
                    if (w.n < S->warmRuns) w.n++;
                    interpret = true;
                }
            } else {
                Locked g;
                auto it = S->blocks.find(Key64(c.pc, key));
                if (it != S->blocks.end()) blk = it->second;
            }
            // Keep instruction-line ownership in the JIT throughout a Wii
            // launch, even on the first execution of a cold branch target.
            if (!blk && S->warmRuns && !c.GetBus().CompatWindow()) {
                // Not translated yet. A third of all blocks run once and half run four times or fewer
                // (measured over a launch of the eShop), and translating one costs about as much as
                // interpreting it ten times: interpret it the first few times it comes up.
                State::WarmSlotT& w = S->warm[coreId % 3u][(uint32_t(c.pc >> 2) * 0x9E3779B1u ^ key * 0x85EBCA6Bu) >> (32u - kWarmBits)];
                if (!async && (w.pc != c.pc || w.key != key)) { w.pc = c.pc; w.key = key; w.n = 0; }
                if (interpret || w.n < S->warmRuns) {
                    if (!async) w.n++;
                    const uint32_t msr0 = c.msr, ep0 = c.mmuEpoch;
                    int32_t ran = 0;
                    for (;;) {
                        const uint32_t at = c.pc;
                        c.Step(); // advances guest time and the step count itself
                        ran++;
                        if (c.pc != at + 4u || (c.pc & 0xFFFu) == 0 || ran >= int32_t(kMaxBlock) || ran >= remaining) break;
                        if (c.msr != msr0 || c.mmuEpoch != ep0 || c.halted || S->flushPending || EspressoCore::IsHookPc(c.pc)) break;
                    }
                    S->nWarmInsns += uint64_t(ran);
                    remaining -= ran;
                    continue;
                }
            }
            if (!blk) {
                Locked g;
                auto it = S->blocks.find(Key64(c.pc, key)); // another core may have translated it meanwhile
                blk = (it != S->blocks.end()) ? it->second : Compile(c);
            }
            if (!blk) {
                // Instruction fetch faults (or code outside RAM): let the interpreter take it.
                S->nCompileFail++;
                c.Step();
                remaining--;
                continue;
            }
            // Compile() may have flushed and re-interned; the entry slot is still the right one.
            fe.pc = c.pc; fe.key = key; fe.fn = blk;
            fn = blk;
        }
        c.jitMark = remaining;
        const uint32_t pcIn = c.pc;
        int32_t r = S->enter(c.gpr, fn, remaining - 1) + 1;
        int32_t ran = c.jitMark - r;
        if (__builtin_expect(S->stats, 0) && ran > 0) {
            auto& h = S->pcHist[(uint64_t(coreId) << 32) | pcIn];
            h.first += uint32_t(ran); h.second++;
            static const uint32_t s_dumpPc = debug::Value("jit.dump.pc") ? uint32_t(std::strtoul(debug::Value("jit.dump.pc"), nullptr, 16)) : 0u;
            static int s_dumps = 0;
            if (s_dumpPc && pcIn == s_dumpPc && h.second >= 100000u && s_dumps < 1 && (c.msr & MSR_PR)) {
                s_dumps++;
                std::printf("[JIT-DUMP] core %u pc %08x lr %08x r1 %08x r3 %08x r4 %08x r13 %08x msr %08x\n", coreId, pcIn, c.lr, c.gpr[1], c.gpr[3], c.gpr[4], c.gpr[13], c.msr);
                static const uint32_t s_dumpAt = debug::Value("jit.dump.at") ? uint32_t(std::strtoul(debug::Value("jit.dump.at"), nullptr, 16)) : pcIn;
                for (uint32_t a2 = s_dumpAt - 0x100u; a2 < s_dumpAt + 0x100u; a2 += 4u) {
                    uint32_t pa = 0;
                    c.probeOnly = true;
                    bool ok2 = c.Translate(a2, true, false, pa);
                    c.probeOnly = false;
                    std::printf("[JIT-DUMP] %08x: %08x\n", a2, ok2 ? c.GetBus().PpcRead32(pa) : 0xDEADDEADu);
                }
            }
        }
        if (ran > 0) { c.AdvanceTime(uint32_t(ran)); c.steps += uint32_t(ran); }
        remaining = r;
    }
    return uint32_t(int32_t(budget) - remaining);
}

bool SetParallel(bool on) {
    if (!S || !S->ok) return false;
    if (on && (S->stats || S->countRuns)) return false; // the statistics are not kept per thread
    S->parallel = on;
    // Off unless jit.async=1: over three launches of the eShop each way it made no difference
    // that could be told from the spread between runs (the translation time it takes off the cores
    // comes back as more interpreting while they wait).
    static const bool s_async = debug::Value("jit.async") && debug::Value("jit.async")[0] == '1';
    S->async = on && s_async;
    return true;
}
bool BarrierPending() { return S && S->ok && (S->barrierWork.load(std::memory_order_relaxed) || (S->parallel && S->flushPending.load(std::memory_order_relaxed))); }
void Barrier() {
    if (!S || !S->ok) return;
    Locked g; // (the translation thread)
    S->barrierWork.store(false);
    for (const uint8_t* bytes : S->retireLines) {
        auto it = S->codeLines.find(bytes);
        if (it != S->codeLines.end()) RetireLine(it);
    }
    S->retireLines.clear();
    if (S->dropWriteTlbs) {
        S->dropWriteTlbs = false;
        for (auto& m : S->ctx) {
            for (auto& kv : m) {
                for (uint32_t i = 0; i < kTlbSize; i++) kv.second[i].wtag = kNoPage;
            }
        }
    }
    if (S->resetSpaces) {
        S->resetSpaces = false;
        S->spaces.clear();
        S->spaceByHash.clear();
        for (auto& m : S->ctx) {
            for (auto& kv : m) FreeTlb(kv.second);
            m.clear();
        }
        std::memset(S->ctxCacheKey, 0xFF, sizeof(S->ctxCacheKey));
        S->queue.clear(); S->queued.clear(); S->nQueued.store(0); // their keys name spaces of the old table
        S->gen++;
        S->nSpaceResets++;
    }
    if (S->flushPending.load()) DoFlush();
}

uint64_t CompileNanos() {
    mach_timebase_info_data_t tbi;
    mach_timebase_info(&tbi);
    return g_compileTicks * tbi.numer / tbi.denom;
}
uint64_t CompileCount() { return g_compileCount; }

void PrintStats() {
    if (S && S->countRuns) {
        // Blocks translated over the whole run, by how many times each was entered.
        static const uint32_t kEdge[] = { 0, 1, 2, 4, 8, 16, 64, 256, 4096, 0xFFFFFFFFu };
        uint64_t n[10] = {}, runs[10] = {};
        for (uint32_t c : S->runCounts) {
            int b = 0;
            while (c > kEdge[b]) b++;
            n[b]++; runs[b] += c;
        }
        std::printf("[JIT] blocks by times entered (%zu blocks):", S->runCounts.size());
        for (int b = 0; b < 10; b++) std::printf(" <=%u: %llu blocks, %llu entries;", kEdge[b], (unsigned long long)n[b], (unsigned long long)runs[b]);
        std::printf("\n");
    }
    if (!S || !S->ok) return;
    size_t used = size_t(reinterpret_cast<uint8_t*>(S->cur) - reinterpret_cast<uint8_t*>(S->base));
    {   // How many address spaces differ in each part of the key (guides what blocks really depend on).
        auto distinct = [&](uint32_t lo, uint32_t hi, uint32_t lo2 = 0, uint32_t hi2 = 0) {
            std::unordered_map<uint64_t, int> seen;
            for (auto& k : S->spaces) {
                uint64_t h = 0xCBF29CE484222325ull;
                for (uint32_t i = lo; i < hi; i++) h = (h ^ k[i]) * 0x100000001B3ull;
                for (uint32_t i = lo2; i < hi2; i++) h = (h ^ k[i]) * 0x100000001B3ull;
                seen[h] = 1;
            }
            return seen.size();
        };
        std::printf("[JIT] distinct values per segment register:");
        for (uint32_t i = 0; i < 16; i++) std::printf(" %zu", distinct(i, i + 1));
        std::printf(" | ibat pairs:");
        for (uint32_t i = 0; i < 8; i++) std::printf(" %zu", distinct(16 + i, 17 + i, 24 + i, 25 + i));
        std::printf("\n");
        std::printf("[JIT] icbi translated=%llu changed=%llu\n", (unsigned long long)S->icbiHits, (unsigned long long)S->icbiChanges);
        std::printf("[JIT] distinct address-space parts: sr=%zu ibat=%zu dbat=%zu hid4+sdr1=%zu | sr+ibat+sdr1=%zu\n",
                    distinct(0, 16), distinct(16, 32), distinct(32, 48), distinct(48, 50), distinct(0, 32, 48, 50));
    }
    std::printf("[JIT] interpreted before translation: %llu instructions (blocks are translated at entry %u)\n", (unsigned long long)S->nWarmInsns, S->warmRuns + 1u);
    std::printf("[JIT] blocks=%llu (avg %.1f insns) code=%.1f MiB flushes=%llu spaces=%zu (resets %llu, segment mappings=%zu) refresh=%llu interp-steps=%llu\n",
                (unsigned long long)S->nBlocks, S->nBlocks ? double(S->nInsns) / double(S->nBlocks) : 0.0,
                double(used) / 1048576.0, (unsigned long long)S->nFlushes, S->spaces.size(), (unsigned long long)S->nSpaceResets, S->segs.size(),
                (unsigned long long)S->nRefresh, (unsigned long long)S->nCompileFail);
    if (!S->stats) return;
    {
        mach_timebase_info_data_t tbi;
        mach_timebase_info(&tbi);
        double secs = double(S->runTicks) * double(tbi.numer) / double(tbi.denom) / 1e9;
        std::printf("[JIT] in compiled code + helpers: %.2fs for %.0fM instructions = %.0f MIPS\n",
                    secs, double(S->runInsns) / 1e6, secs > 0 ? double(S->runInsns) / 1e6 / secs : 0.0);
        S->runTicks = 0; S->runInsns = 0;
    }
    {
        std::vector<std::pair<uint64_t, uint64_t>> v;
        uint64_t tot = 0;
        for (auto& kv : S->pcHist) { v.push_back({kv.second.first, kv.first}); tot += kv.second.first; }
        std::sort(v.rbegin(), v.rend());
        std::printf("[JIT] hottest entries (of %lluM insns):", (unsigned long long)(tot / 1000000u));
        for (size_t i = 0; i < v.size() && i < 14; i++) {
            std::printf(" c%u:%08x=%.1f%%/%lluk", uint32_t(v[i].second >> 32), uint32_t(v[i].second),
                        100.0 * double(v[i].first) / double(tot ? tot : 1), (unsigned long long)(S->pcHist[v[i].second].second / 1000u));
        }
        std::printf("\n");
        S->pcHist.clear();
    }
    std::vector<std::pair<uint64_t, uint32_t>> top;
    uint64_t total = 0;
    for (uint32_t i = 0; i < S->fbHist.size(); i++) {
        if (S->fbHist[i]) { top.push_back({S->fbHist[i], i}); total += S->fbHist[i]; }
    }
    std::sort(top.rbegin(), top.rend());
    std::printf("[JIT] interpreter fallbacks: %llu total;", (unsigned long long)total);
    for (size_t i = 0; i < top.size() && i < 14; i++) {
        std::printf(" %u/%u=%llu", top[i].second >> 10, top[i].second & 1023u, (unsigned long long)top[i].first);
    }
    std::printf("\n");
}

} // namespace jit
} // namespace espresso
