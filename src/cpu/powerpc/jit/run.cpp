#include "console/memory.h"
// The run loop and the public interface of the Espresso translator (cpu/powerpc/jit.h).
#include "debug/switches.h"
#include "cpu/powerpc/jit/state.h"

namespace espresso {
namespace jit {

using namespace detail;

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
    const uint64_t t0 = host::Ticks();
    uint32_t n = RunInner(c, budget);
    S->runNanos += host::Ticks() - t0;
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
            uint8_t* blk = nullptr;
            {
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
                if (w.pc != c.pc || w.key != key) { w.pc = c.pc; w.key = key; w.n = 0; }
                if (w.n < S->warmRuns) {
                    w.n++;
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
                // Instruction fetch faults (or code outside RAM), or a flush that waits for the barrier:
                // let the interpreter take it.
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
        int32_t r = S->enter(c.gpr, fn, remaining - 1) + 1;
        int32_t ran = c.jitMark - r;
        if (ran > 0) { c.AdvanceTime(uint32_t(ran)); c.steps += uint32_t(ran); }
        remaining = r;
    }
    return uint32_t(int32_t(budget) - remaining);
}

bool SetParallel(bool on) {
    if (!S || !S->ok) return false;
    if (on && S->stats) return false; // the statistics are not kept per thread
    S->parallel = on;
    return true;
}
bool BarrierPending() { return S && S->ok && (S->barrierWork.load(std::memory_order_relaxed) || (S->parallel && S->flushPending.load(std::memory_order_relaxed))); }
void Barrier() {
    if (!S || !S->ok) return;
    Locked g;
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
        S->gen++;
        S->nSpaceResets++;
    }
    if (S->flushPending.load()) DoFlush();
}

uint64_t CompileNanos() { return g_compileNanos; }
uint64_t CompileCount() { return g_compileCount; }

void PrintStats() {
    if (!S || !S->ok) return;
    const size_t used = size_t(S->cur - S->base);
    std::printf("[JIT] interpreted before translation: %llu instructions (blocks are translated at entry %u)\n", (unsigned long long)S->nWarmInsns, S->warmRuns + 1u);
    std::printf("[JIT] blocks=%llu (avg %.1f insns) code=%.1f MiB flushes=%llu spaces=%zu (resets %llu, segment mappings=%zu) refresh=%llu interp-steps=%llu\n",
                (unsigned long long)S->nBlocks, S->nBlocks ? double(S->nInsns) / double(S->nBlocks) : 0.0,
                double(used) / 1048576.0, (unsigned long long)S->nFlushes, S->spaces.size(), (unsigned long long)S->nSpaceResets, S->segs.size(),
                (unsigned long long)S->nRefresh, (unsigned long long)S->nCompileFail);
    if (!S->stats) return;
    {
        const double secs = double(S->runNanos) / 1e9;
        std::printf("[JIT] in compiled code + helpers: %.2fs for %.0fM instructions = %.0f MIPS\n",
                    secs, double(S->runInsns) / 1e6, secs > 0 ? double(S->runInsns) / 1e6 / secs : 0.0);
        S->runNanos = 0; S->runInsns = 0;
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
