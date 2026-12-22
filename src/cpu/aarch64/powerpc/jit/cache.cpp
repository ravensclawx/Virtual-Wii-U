#include "debug/switches.h"
#include "cpu/aarch64/powerpc/jit/state.h"

namespace espresso {
namespace jit {
namespace detail {

State* S = nullptr;

// ---------------------------------------------------------------------------------------------
// Code cache management
// ---------------------------------------------------------------------------------------------
// Emits the trampolines at the start of arena `arena` and points the state at them: blocks translated
// from here on use this copy.
void EmitTrampolines(uint32_t arena) {
    Emitter e;
    e.p = S->base + size_t(arena) * kArenaWords;
    S->arena = arena;
    S->arenaEnd = (arena + 1u < kArenas) ? e.p + kArenaWords : S->limit;
    // int32_t enter(void* gprBase, void* fn, int32_t budgetMinus1)
    S->enter = reinterpret_cast<int32_t (*)(void*, void*, int32_t)>(e.p);
    e.stp_pre(29, 30, SP, -96);
    e.addix(29, SP, 0);
    e.stp(19, 20, SP, 16);
    e.stp(21, 22, SP, 32);
    e.stp(23, 24, SP, 48);
    e.stp(25, 26, SP, 64);
    e.stp(27, 28, SP, 80);
    e.movx(19, 0);
    e.mov(20, 2);
    e.ldrx(21, 19, GOFF(jitTlb));
    e.addix(6, 19, GOFF(jitSegKey));
    e.ldrx(7, 19, GOFF(reserveMaskPtr));
    e.ldrx(8, 19, GOFF(jitFastMap));
    e.w(kMovNoStackPage);
    e.br(1);
    S->exit = e.p;
    e.mov(0, 20);
    e.ldp(19, 20, SP, 16);
    e.ldp(21, 22, SP, 32);
    e.ldp(23, 24, SP, 48);
    e.ldp(25, 26, SP, 64);
    e.ldp(27, 28, SP, 80);
    e.ldp_post(29, 30, SP, 96);
    e.ret();
    S->exitStorePc = e.p;
    e.str(0, 19, GOFF(pc));
    e.bto(S->exit);
    // dispatch: w0 = guest pc
    S->dispatch = e.p;
    e.str(0, 19, GOFF(pc));
    e.lsr(17, 0, 28);
    e.addix(16, 19, GOFF(jitSegKey));
    e.ldr_lsl2(3, 16, 17);
    e.ldrx(16, 19, GOFF(jitFastMap));
    e.ubfx(17, 0, 2, kFastBits);
    e.addx(16, 16, 17, 4);
    e.ldpw(1, 2, 16, 0);
    e.cmp(1, 0);
    e.ccmp(2, 3, 0, EQ);
    e.bcond(NE, S->exit - e.p);
    e.ldrx(16, 16, 8);
    e.br(16);
    // C++ call thunks: preserve the caller-saved half of the register cache, pass the core pointer
    void* fns[T_NUM] = {
        reinterpret_cast<void*>(&SlowRead<1>), reinterpret_cast<void*>(&SlowRead<2>),
        reinterpret_cast<void*>(&SlowRead<4>), reinterpret_cast<void*>(&SlowRead<8>),
        reinterpret_cast<void*>(&SlowWrite<1>), reinterpret_cast<void*>(&SlowWrite<2>),
        reinterpret_cast<void*>(&SlowWrite<4>), reinterpret_cast<void*>(&SlowWrite<8>),
        reinterpret_cast<void*>(&Fallback), reinterpret_cast<void*>(&FallbackTimed),
        reinterpret_cast<void*>(&FallbackMsr), reinterpret_cast<void*>(&Lwarx),
        reinterpret_cast<void*>(&Stwcx), reinterpret_cast<void*>(&Dcbz),
        reinterpret_cast<void*>(&PsqSlow),
    };
    const uint32_t goff = uint32_t(offsetof(EspressoCore, gpr));
    for (int i = 0; i < T_NUM; i++) {
        S->thunk[i] = e.p;
        e.stp_pre(29, 30, SP, -80);
        e.stp(9, 10, SP, 16);
        e.stp(11, 12, SP, 32);
        e.stp(13, 14, SP, 48);
        e.strx(15, SP, 64);
        e.subix(0, 19, goff >> 12, 1);
        if (goff & 0xFFFu) e.subix(0, 0, goff & 0xFFFu);
        e.movi64(16, uint64_t(reinterpret_cast<uintptr_t>(fns[i])));
        e.blr(16);
        e.ldp(9, 10, SP, 16);
        e.ldp(11, 12, SP, 32);
        e.ldp(13, 14, SP, 48);
        e.ldrx(15, SP, 64);
        e.addix(6, 19, GOFF(jitSegKey)); // x6-x8 are caller-saved
        e.ldrx(7, 19, GOFF(reserveMaskPtr));
        e.ldrx(8, 19, GOFF(jitFastMap));
        e.w(kMovNoStackPage);
        e.ldp_post(29, 30, SP, 80);
        e.ret();
    }
    S->codeStart = e.p;
    S->cur = e.p;
}

bool Init() {
    static State st;
    S = &st;
    if (debug::Value("jit.off")) return false;
    static_assert((offsetof(EspressoCore, gpr) & 7u) == 0);
    static_assert((offsetof(EspressoCore, jitTlb) & 7u) == 0 && (offsetof(EspressoCore, jitFastMap) & 7u) == 0);
    static_assert((offsetof(EspressoCore, reserveMaskPtr) & 7u) == 0);
    static_assert(GOFF(jitSegKey) < 4096u);
    static_assert((offsetof(EspressoCore, fpr) & 7u) == 0 && (offsetof(EspressoCore, ps1) & 7u) == 0);
    void* mem = mmap(nullptr, kCodeSize, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (mem == MAP_FAILED) {
        std::printf("[JIT] could not map executable memory; using the interpreter\n");
        return false;
    }
    st.base = static_cast<uint32_t*>(mem);
    st.limit = st.base + (kCodeSize - kCodeGuard) / 4u;
    for (auto& f : st.fast) {
        f = static_cast<FastEntry*>(std::malloc(sizeof(FastEntry) << kFastBits));
        std::memset(f, 0xFF, sizeof(FastEntry) << kFastBits);
    }
    st.htabEaBits.assign((1u << 20) / 64u, 0);
    st.tbDiv = EspressoCore::TbDivider();
    std::memset(st.ctxCacheKey, 0xFF, sizeof(st.ctxCacheKey));
    static_assert((offsetof(EspressoCore, tb) & 7u) == 0);
    static_assert((offsetof(EspressoCore, sharedTb) & 7u) == 0);
    st.stats = debug::Value("jit.stats") != nullptr;
    if (st.stats) st.fbHist.assign(64u << 10, 0);
    st.countRuns = debug::Value("jit.counts") != nullptr;
    pthread_jit_write_protect_np(0);
    EmitTrampolines(0);
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(st.base, size_t(reinterpret_cast<uint8_t*>(st.cur) - reinterpret_cast<uint8_t*>(st.base)));
    st.ok = true;
    std::printf("[JIT] Espresso arm64 recompiler ready (%zu MiB code cache)\n", kCodeSize >> 20);
    return true;
}

void DoFlush() {
    {
        static const bool s_hitch = debug::Value("hitch") != nullptr;
        if (s_hitch) std::printf("[HITCH] JIT cache flush: %s (%llu blocks dropped)\n", S->flushWhy, (unsigned long long)S->blocks.size());
        S->flushWhy = "address-space table full";
    }
    if (S->blocks.size() + S->codeLines.size() >= 16384) {
        if (S->retiring.valid()) S->retiring.wait();
        // Invalidate synchronously. Only the detached maps are freed on
        // the worker. Their pointer values are never dereferenced.
        S->retiring = std::async(std::launch::async, [blocks = std::exchange(S->blocks, {}),
                                  pending = std::exchange(S->pending, {}),
                                  lines = std::exchange(S->codeLines, {})]() mutable {
            blocks.clear();
            pending.clear();
            lines.clear();
        });
        S->blocks.reserve(262144);
        S->pending.reserve(32768);
        S->codeLines.reserve(131072);
    } else {
        S->blocks.clear();
        S->pending.clear();
        S->codeLines.clear();
    }
    S->queue.clear(); S->queued.clear(); S->nQueued.store(0);
    for (auto* f : S->fast) std::memset(f, 0xFF, sizeof(FastEntry) << kFastBits);
    for (auto* w : S->warm) if (w) std::memset(w, 0xFF, sizeof(State::WarmSlotT) << kWarmBits);
    for (auto& w : S->codePageBits) w.store(0, std::memory_order_relaxed);
    std::fill(S->htabEaBits.begin(), S->htabEaBits.end(), 0);
    if (S->arena != 0) { // back to the first arena and its trampolines (never called while code memory is writable)
        pthread_jit_write_protect_np(0);
        EmitTrampolines(0);
        pthread_jit_write_protect_np(1);
        sys_icache_invalidate(S->base, size_t(reinterpret_cast<uint8_t*>(S->codeStart) - reinterpret_cast<uint8_t*>(S->base)));
    }
    S->cur = S->codeStart;
    S->hotEnd = S->cold = S->coldEnd = S->chunkMiss = nullptr;
    S->dropWriteTlbs = false;
    S->flushPending = false;
    S->nFlushes++;
}

// Data-side address space (segment registers, all BATs, HID4, SDR1): selects the data TLB.
uint32_t InternSpace(EspressoCore& c) {
    std::array<uint32_t, 50> k;
    std::memcpy(&k[0], c.sr, 64);
    std::memcpy(&k[16], c.ibatU, 32);
    std::memcpy(&k[24], c.ibatL, 32);
    std::memcpy(&k[32], c.dbatU, 32);
    std::memcpy(&k[40], c.dbatL, 32);
    // Disabled BATs cannot participate in either instruction or data
    // translation. Ignore their dormant register values when interning.
    for (unsigned base : {16u, 32u}) {
        for (unsigned i = 0; i < 8; ++i) {
            if (!(k[base + i] & 3u) || (i >= 4 && !(c.hid4 & (1u << 25))))
                k[base + i] = k[base + 8 + i] = 0;
        }
    }
    k[48] = c.hid4;
    k[49] = c.sdr1;
    uint64_t h = 0xCBF29CE484222325ull;
    for (uint32_t w : k) h = (h ^ w) * 0x100000001B3ull;
    auto range = S->spaceByHash.equal_range(h);
    for (auto it = range.first; it != range.second; ++it) {
        if (S->spaces[it->second - 1u] == k) return it->second;
    }
    if (S->spaces.size() >= kMaxSpaces && S->parallel) {
        // The other cores are using their data TLBs right now: carry on over the limit and have
        // Barrier() do the reset.
        S->resetSpaces = true;
        S->barrierWork.store(true);
    } else if (S->spaces.size() >= kMaxSpaces) {
        // Too many address spaces seen: forget them and their data TLBs. Translated code is keyed
        // by segment mapping, not by address space, and stays. Every core re-selects its TLB (gen).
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
    S->spaces.push_back(k);
    S->spaceByHash.emplace(h, uint32_t(S->spaces.size()));
    return uint32_t(S->spaces.size());
}

// Instruction mapping of segment `seg` -> id (1-based).
uint32_t InternSeg(EspressoCore& c, uint32_t seg) {
    std::array<uint32_t, 19> k{};
    k[0] = c.sr[seg];
    k[1] = c.hid4 & (1u << 25);
    k[2] = c.sdr1;
    const uint32_t numBats = (c.hid4 & (1u << 25)) ? 8u : 4u;
    for (uint32_t i = 0; i < numBats; i++) {
        if ((c.ibatU[i] & 3u) && (c.ibatU[i] >> 28) == seg) { k[3 + 2 * i] = c.ibatU[i]; k[4 + 2 * i] = c.ibatL[i]; }
    }
    uint64_t h = 0xCBF29CE484222325ull;
    for (uint32_t w : k) h = (h ^ w) * 0x100000001B3ull;
    auto range = S->segByHash.equal_range(h);
    for (auto it = range.first; it != range.second; ++it) {
        if (S->segs[it->second - 1u] == k) return it->second;
    }
    if (S->segs.size() >= (1u << 24)) { // ids must fit the key
        std::fprintf(stderr, "[JIT] segment mapping table full\n");
        std::abort();
    }
    S->segs.push_back(k);
    S->segByHash.emplace(h, uint32_t(S->segs.size()));
    return uint32_t(S->segs.size());
}

// A table is allocated with one entry in front of it that holds its place in the tlbie log.
inline uint64_t& TlbSeen(TlbEntry* t) { return t[-1].radd; }
inline void DropRange(TlbEntry* t, uint32_t first) { // the 128 KiB a tlbie covers, see NotifyTlbie
    for (uint32_t i = 0; i < 32; i++) {
        TlbEntry& e = t[(first + i) & (kTlbSize - 1u)];
        e.rtag = kNoPage;
        e.wtag = kNoPage;
    }
}
inline void CatchUp(uint32_t coreId, TlbEntry* t) {
    const uint64_t seq = S->tlbieBase[coreId] + S->tlbieLog[coreId].size();
    const uint64_t seen = TlbSeen(t);
    if (seen == seq) return;
    if (seen < S->tlbieBase[coreId] || seq - seen > 24u) {
        for (uint32_t i = 0; i < kTlbSize; i++) { t[i].rtag = kNoPage; t[i].wtag = kNoPage; }
    } else {
        for (uint64_t i = seen - S->tlbieBase[coreId]; i < S->tlbieLog[coreId].size(); i++) DropRange(t, S->tlbieLog[coreId][i]);
    }
    TlbSeen(t) = seq;
}

TlbEntry* GetCtx(uint32_t coreId, uint32_t ctxKey) {
    coreId %= 3u;
    uint32_t slot = (ctxKey ^ (ctxKey >> 4)) & 15u;
    if (S->ctxCacheKey[coreId][slot] == ctxKey) { CatchUp(coreId, S->ctxCachePtr[coreId][slot]); return S->ctxCachePtr[coreId][slot]; }
    auto& m = S->ctx[coreId];
    auto it = m.find(ctxKey);
    TlbEntry* t;
    if (it != m.end()) { t = it->second; CatchUp(coreId, t); }
    else {
        t = static_cast<TlbEntry*>(std::malloc(sizeof(TlbEntry) * (kTlbSize + 1u))) + 1;
        for (uint32_t i = 0; i < kTlbSize; i++) t[i] = TlbEntry{kNoPage, kNoPage, 0, 0, 0};
        TlbSeen(t) = S->tlbieBase[coreId] + S->tlbieLog[coreId].size();
        m.emplace(ctxKey, t);
    }
    S->ctxCacheKey[coreId][slot] = ctxKey;
    S->ctxCachePtr[coreId][slot] = t;
    return t;
}

// Recomputes the block key and data TLB for the core's current MSR and address mapping.
void Refresh(EspressoCore& c) {
    // Most calls come from an MSR write that changes nothing the translator keys on (interrupt
    // enable, recoverable): nothing to recompute. Of the rest, most only switch mode (exception
    // entry and return) with the mapping unchanged: that touches this core's own tables only. The
    // shared tables, and with them the lock, are needed when the mapping itself changed.
    const bool sameMap = c.jitSeenEpoch == c.mmuEpoch && c.jitGen == S->gen;
    if (sameMap && ((c.msr ^ c.jitSeenMsr) & (MSR_IR | MSR_DR | MSR_PR | MSR_FP)) == 0) { c.jitSeenMsr = c.msr; return; }
    struct MaybeLocked {
        const bool on;
        std::optional<Locked> l;
        explicit MaybeLocked(bool o) : on(o) { if (on) l.emplace(); }
    } g(!sameMap ||   // (the two conditions under which the shared tables are consulted below)
        ((c.msr & MSR_DR) && (c.jitSpaceEpoch != c.mmuEpoch || c.jitSpace == 0)) ||
        ((c.msr & MSR_IR) && (c.jitCodeEpoch != c.mmuEpoch || c.jitSegId[0] == 0)));
    if (__builtin_expect(S->stats, 0)) S->nRefresh++;
    uint32_t msr = c.msr;
    bool ir = (msr & MSR_IR) != 0, dr = (msr & MSR_DR) != 0, pr = (msr & MSR_PR) != 0, fp = (msr & MSR_FP) != 0;
    // The space id is only needed (and only meaningful) while translation is on; segment registers
    // are usually rewritten one by one in real mode and those intermediate states are skipped.
    // The address-space table was reset: this core's id is from the old table, also if translation
    // happens to be off right now (every exception enters with it off) and the id is not used yet.
    if (c.jitGen != S->gen) c.jitSpace = 0;
    if (dr && (c.jitSpaceEpoch != c.mmuEpoch || c.jitGen != S->gen || c.jitSpace == 0)) {
        c.jitSpace = InternSpace(c);
        c.jitSpaceEpoch = c.mmuEpoch;
    }
    if (ir && (c.jitCodeEpoch != c.mmuEpoch || c.jitSegId[0] == 0)) {
        // Only segments whose own register changed need a new id, unless a BAT, HID4 or SDR1 moved.
        uint64_t sig = 0xCBF29CE484222325ull;
        for (uint32_t i = 0; i < 8; i++) { sig = (sig ^ c.ibatU[i]) * 0x100000001B3ull; sig = (sig ^ c.ibatL[i]) * 0x100000001B3ull; }
        sig = (sig ^ c.hid4) * 0x100000001B3ull;
        sig = (sig ^ c.sdr1) * 0x100000001B3ull;
        const bool all = sig != c.jitBatSig || c.jitSegId[0] == 0;
        for (uint32_t seg = 0; seg < 16; seg++) {
            if (!all && c.jitSegSr[seg] == c.sr[seg]) continue;
            c.jitSegId[seg] = InternSeg(c, seg);
            c.jitSegSr[seg] = c.sr[seg];
        }
        c.jitBatSig = sig;
        c.jitCodeEpoch = c.mmuEpoch;
    }
    c.jitSeenEpoch = c.mmuEpoch;
    c.jitGen = S->gen;
    const uint32_t mode = (ir ? 1u : 0u) | (pr ? 2u : 0u) | (fp ? 4u : 0u);
    for (uint32_t seg = 0; seg < 16; seg++) c.jitSegKey[seg] = ((ir ? c.jitSegId[seg] : 0u) << 4) | mode;
    uint32_t ctxKey = dr ? ((c.jitSpace << 2) | 1u | (pr ? 2u : 0u)) : 0u;
    c.jitTlb = GetCtx(c.CoreId(), ctxKey);
    c.jitFastMap = S->fast[c.CoreId() % 3u];
    c.jitSeenMsr = msr;
}

// Redirects every incoming link of the translations made from this line, including links already
// patched into generated code, to the block's budget exit, which stores the block's PC and returns
// without charging instructions. No core is running translated code. Code is never recycled until
// DoFlush clears all reverse references.
void RetireLine(std::unordered_map<const uint8_t*, State::CodeLine>::iterator it) {
    const auto& line = it->second;
    pthread_jit_write_protect_np(0);
    for (const auto& user : line.users) {
        auto block = S->blocks.find(user.key);
        // Other lines may still reference an older generation of this block.
        if (block == S->blocks.end() || block->second != user.entry) continue;
        S->blocks.erase(block);
        for (auto* f : S->fast) {
            auto& fast = f[(uint32_t(user.key) >> 2) & ((1u << kFastBits) - 1u)];
            if (fast.fn == user.entry) fast = {~0u, ~0u, nullptr};
        }
        Emitter redirect;
        redirect.p = user.entry;
        redirect.bto(user.exitStub);
        sys_icache_invalidate(user.entry, 4);
    }
    pthread_jit_write_protect_np(1);
    S->codeLines.erase(it);
}

} // namespace detail
} // namespace jit
} // namespace espresso

namespace espresso {
namespace jit {

using namespace detail;

static void InvalidateCodeLine(const uint8_t* bytes, bool isIcbi) {
    if (!S || !S->ok || !bytes) return;
    const uint32_t bit = uint32_t((reinterpret_cast<uintptr_t>(bytes) >> 12) & (State::kCodePageBits - 1u));
    if ((S->codePageBits[bit >> 6].load(std::memory_order_acquire) & (1ull << (bit & 63u))) == 0) return;
    Locked g;
    auto it = S->codeLines.find(bytes);
    if (it == S->codeLines.end()) return;
    if (isIcbi) ++S->icbiHits;
    const auto& line = it->second;
    if (!line.mixed) {
        unsigned mask = line.valid;
        while (mask) {
            unsigned j = __builtin_ctz(mask);
            uint32_t raw;
            std::memcpy(&raw, bytes + j * 4, 4);
            if (__builtin_bswap32(raw) != line.words[j]) break;
            mask &= mask - 1;
        }
        if (!mask) return;
    }
    ++S->icbiChanges;
    if (S->parallel) {
        // Other cores may be inside these translations. This core leaves translated code now (the
        // fallback that brought it here sees icbiChanges move, and the run loop ends the slice);
        // the others finish their slices, which is no later than a real core's own instruction
        // cache would notice another core's icbi. Barrier() then retires the line.
        S->retireLines.push_back(bytes);
        S->barrierWork.store(true);
        return;
    }
    RetireLine(it);
}

void NotifyCodeWrite(const uint8_t* lineBytes) {
    InvalidateCodeLine(lineBytes, false);
}

void NotifyIcbi(EspressoCore* core, uint32_t ea) {
    if (!S || !S->ok) return;
    uint32_t paInstr = 0, paData = 0;
    core->probeOnly = true;
    bool okInstr = core->Translate(ea, true, false, paInstr);
    bool okData = core->Translate(ea, false, false, paData);
    core->probeOnly = false;
    auto invalidatePa = [&](uint32_t pa) {
        InvalidateCodeLine(core->GetBus().GetPpcPhysPtr(pa & ~31u, 32), true);
    };
    if (okInstr) invalidatePa(paInstr);
    if (okData && (!okInstr || (paData & ~31u) != (paInstr & ~31u))) invalidatePa(paData);
}

void NotifyTlbie(EspressoCore* core, uint32_t ea) {
    if (!S || !S->ok) return;
    Locked g;
    // Drop the 128 KiB around the address (covers both 4 KiB and Espresso large pages).
    uint32_t first = (ea & ~0x1FFFFu) >> 12;
    {
        const uint32_t id = core->CoreId() % 3u;
        auto& log = S->tlbieLog[id];
        TlbEntry* cur = static_cast<TlbEntry*>(core->jitTlb);
        const bool curLive = cur && core->jitGen == S->gen; // (not a table freed by a reset the core has yet to notice)
        if (curLive) CatchUp(id, cur);
        log.push_back(first);
        if (log.size() > 4096u) { // tables that far behind are cleared whole anyway
            log.erase(log.begin(), log.begin() + 2048);
            S->tlbieBase[id] += 2048u;
        }
        if (curLive) { DropRange(cur, first); TlbSeen(cur) = S->tlbieBase[id] + log.size(); }
    }
    // A request for a page in the range was made under the old mapping.
    for (auto it = S->queue.begin(); it != S->queue.end();) {
        if (uint32_t((it->pc >> 12) - first) < 32u) {
            S->queued.erase(Key64(it->pc, it->key));
            S->nQueued.fetch_sub(1);
            it = S->queue.erase(it);
        } else ++it;
    }
    for (uint32_t i = 0; i < 32; i++) {
        if (TestBit(S->htabEaBits, first + i)) { S->flushPending.store(true); S->flushWhy = "tlbie on a translated page"; break; }
    }
}

void NotifyFlushAll() {
    if (S && S->ok) { S->flushWhy = "instruction cache invalidate / reset"; S->flushPending.store(true, std::memory_order_release); }
}

} // namespace jit
} // namespace espresso
