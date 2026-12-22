// The compile pipeline: which instructions make a block, room in the code cache, and what a new block
// changes in the tables (links waiting for it, the code lines it was made from).
#include "host/perf_map.h"
#include "debug/switches.h"
#include "cpu/powerpc/jit/state.h"

namespace espresso {
namespace jit {
namespace detail {

static bool IsBatMappedCode(EspressoCore& c, uint32_t ea) {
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

static bool EndsBlock(uint32_t insn) {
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

uint64_t g_compileNanos = 0, g_compileCount = 0;
static uint8_t* CompileInner(EspressoCore& c);

uint8_t* Compile(EspressoCore& c) {
    const uint64_t t0 = host::Ticks();
    uint8_t* r = CompileInner(c);
    g_compileNanos += host::Ticks() - t0;
    g_compileCount++;
    return r;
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
    if (S->cur >= S->limit || stressNow) {
        S->flushWhy = stressNow ? "jit.stress" : "code cache full";
        if (S->parallel) { S->flushPending.store(true); S->barrierWork.store(true); return false; }
        DoFlush();
    }
    return true;
}

// Translates the block at the core's pc as guest memory holds it now, with the lock held.
static uint8_t* CompileInner(EspressoCore& c) {
    if (!CompileGate()) return nullptr;
    const uint32_t pc = c.pc;
    uint32_t pa = 0;
    c.probeOnly = true;
    bool ok = c.Translate(pc, true, false, pa);
    c.probeOnly = false;
    if (!ok) return nullptr;
    const uint8_t* page = c.GetBus().GetPpcPhysPtr(pa & ~0xFFFu, 0x1000u);
    if (!page) return nullptr;
    const uint32_t key = c.jitSegKey[pc >> 28];
    const bool bat = IsBatMappedCode(c, pc);

    const bool compat = c.GetBus().CompatWindow();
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

    uint8_t* exitStub = nullptr;
    uint8_t* end = nullptr;
    uint8_t* entry = CompileBlock(pc, n, insns, (c.msr & MSR_FP) != 0, key, exitStub, end);
    if (!entry) return nullptr;
    S->cur = end;
    host::PerfMapBlock(entry, size_t(end - entry), "ppc", pc);
    S->blocks[Key64(pc, key)] = entry;
    // Jumps in older blocks that were waiting for this one (each a single field replaced, which a core
    // may execute while it changes).
    auto range = S->pending.equal_range(Key64(pc, key));
    for (auto it = range.first; it != range.second; ++it) PatchRel32(it->second, entry);
    S->pending.erase(range.first, range.second);

    // Blocks stop at page boundaries but may span several cache lines.
    {
        const uint32_t bit = uint32_t((reinterpret_cast<uintptr_t>(page) >> 12) & (State::kCodePageBits - 1u));
        const uint64_t mask = 1ull << (bit & 63u);
        const uint64_t prev = S->codePageBits[bit >> 6].fetch_or(mask, std::memory_order_release);
        if (!compat && (prev & mask) == 0) {
            if (S->parallel) {
                S->dropWriteTlbs = true;
                S->barrierWork.store(true);
                if (c.jitTlb && c.jitGen == S->gen) {
                    auto* t = static_cast<TlbEntry*>(c.jitTlb);
                    for (uint32_t i = 0; i < kTlbSize; i++) t[i].wtag = kNoPage;
                }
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
        line.users.push_back({Key64(pc, key), entry, exitStub});
        unsigned j = ((pa >> 2) + i) & 7;
        for (; j < 8 && i < n; ++j, ++i) {
            // Overlapping translations may have observed different versions
            // before icbi. Never let the newer one hide a stale direct link.
            if ((line.valid & (1u << j)) && line.words[j] != insns[i]) line.mixed = true;
            line.words[j] = insns[i];
            line.valid |= 1u << j;
        }
    }
    if (!bat) SetBit(S->htabEaBits, pc >> 12);
    S->nBlocks++;
    S->nInsns += n;
    return entry;
}

} // namespace detail
} // namespace jit
} // namespace espresso
